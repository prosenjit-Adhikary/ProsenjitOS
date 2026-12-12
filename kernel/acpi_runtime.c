#include "acpi.h"
#include "paging.h"
#include "abi/boot.h"

#define ACPI_SDT_HEADER_SIZE 36u
#define ACPI_SDT_MAX_SIZE (1024u * 1024u)
#define ACPI_RSDP_SCAN_BASE 0x400u
#define ACPI_RSDP_SCAN_END 0x100000u
#define ACPI_RSDP_SCAN_SIZE (ACPI_RSDP_SCAN_END - ACPI_RSDP_SCAN_BASE)
#define ACPI_RSDP_MAX_SIZE 4096u
#define ACPI_ROOT_MAX_ENTRIES 4096u

static uint32_t acpi_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t acpi_rd64(const uint8_t *p)
{
    return (uint64_t)acpi_rd32(p) |
           ((uint64_t)acpi_rd32(p + 4) << 32);
}

static int acpi_signature_is(const uint8_t *p, const char signature[4])
{
    return p[0] == (uint8_t)signature[0] &&
           p[1] == (uint8_t)signature[1] &&
           p[2] == (uint8_t)signature[2] &&
           p[3] == (uint8_t)signature[3];
}

static int acpi_checksum_valid(const uint8_t *p, uint32_t length)
{
    uint8_t sum = 0u;
    for (uint32_t i = 0u; i < length; ++i)
        sum = (uint8_t)(sum + p[i]);
    return sum == 0u;
}

static int acpi_rsdp_candidate(const uint8_t *scan, uint64_t physical,
                               uint32_t *size_out)
{
    const uint8_t *p;
    uint32_t size;

    if (!scan || !size_out || physical < ACPI_RSDP_SCAN_BASE ||
        physical >= ACPI_RSDP_SCAN_END ||
        ACPI_RSDP_SCAN_END - physical < 20u)
        return 0;

    p = scan + (physical - ACPI_RSDP_SCAN_BASE);
    if (p[0] != 'R' || p[1] != 'S' || p[2] != 'D' || p[3] != ' ' ||
        p[4] != 'P' || p[5] != 'T' || p[6] != 'R' || p[7] != ' ')
        return 0;

    if (p[15] == 0u) {
        size = 20u;
    } else if (p[15] >= 2u) {
        if (ACPI_RSDP_SCAN_END - physical < 36u)
            return 0;
        size = acpi_rd32(p + 20);
        if (size < 36u || size > ACPI_RSDP_MAX_SIZE ||
            size > ACPI_RSDP_SCAN_END - physical)
            return 0;
    } else {
        return 0;
    }

    /*
     * A checksum-valid signature alone is not sufficient: low-memory scans
     * can encounter stale firmware copies. Reject candidates whose root
     * pointer cannot satisfy the table's architectural alignment before
     * allowing the scanner to stop at them.
     */
    if (p[15] == 0u) {
        uint32_t rsdt = acpi_rd32(p + 16);
        if (rsdt == 0u || (rsdt & 3u) != 0u)
            return 0;
    } else {
        uint32_t rsdt = acpi_rd32(p + 16);
        uint64_t xsdt = acpi_rd64(p + 24);
        if ((rsdt != 0u && (rsdt & 3u) != 0u) ||
            (xsdt != 0u && (xsdt & 7u) != 0u) ||
            (rsdt == 0u && xsdt == 0u))
            return 0;
    }

    if (pros_boot_v1_validate_rsdp(p, size) != 0)
        return 0;
    *size_out = size;
    return 1;
}

static int acpi_scan_rsdp_range(const uint8_t *scan, uint64_t start,
                                uint64_t end, uint64_t *physical_out,
                                uint32_t *size_out)
{
    if (!scan || !physical_out || !size_out ||
        start < ACPI_RSDP_SCAN_BASE || end > ACPI_RSDP_SCAN_END ||
        start >= end)
        return 0;

    start = (start + 15u) & ~15ULL;
    for (uint64_t physical = start;
         physical <= end && end - physical >= 20u;
         physical += 16u) {
        uint32_t size = 0u;
        if (acpi_rsdp_candidate(scan, physical, &size)) {
            *physical_out = physical;
            *size_out = size;
            return 1;
        }
    }
    return 0;
}

/* Search the ACPI-defined EBDA window first, then the BIOS ROM window. */
static int acpi_find_root(uint64_t *root_physical_out, int *xsdt_out)
{
    uint64_t scan_virtual = 0u;
    uint64_t rsdp_physical = 0u;
    uint32_t rsdp_size = 0u;
    int found = 0;

    if (!root_physical_out || !xsdt_out ||
        paging_map_mmio_region(ACPI_RSDP_SCAN_BASE,
                              ACPI_RSDP_SCAN_SIZE,
                              &scan_virtual) != 0)
        return -1;

    const uint8_t *scan = (const uint8_t *)(uintptr_t)scan_virtual;
    uint16_t ebda_segment =
        (uint16_t)scan[0x40eu - ACPI_RSDP_SCAN_BASE] |
        (uint16_t)((uint16_t)scan[0x40fu - ACPI_RSDP_SCAN_BASE] << 8);
    uint64_t ebda = (uint64_t)ebda_segment << 4;

    if (ebda >= 0x80000u && ebda < 0xa0000u) {
        uint64_t ebda_end = ebda + 1024u;
        if (ebda_end > 0xa0000u)
            ebda_end = 0xa0000u;
        found = acpi_scan_rsdp_range(scan, ebda, ebda_end,
                                    &rsdp_physical, &rsdp_size);
    }

    if (!found)
        found = acpi_scan_rsdp_range(scan, 0xe0000u, 0x100000u,
                                    &rsdp_physical, &rsdp_size);

    if (found) {
        const uint8_t *rsdp =
            scan + (rsdp_physical - ACPI_RSDP_SCAN_BASE);
        uint64_t root = acpi_rd32(rsdp + 16);
        int use_xsdt = 0;

        if (rsdp_size >= 36u && rsdp[15] >= 2u) {
            uint64_t xsdt = acpi_rd64(rsdp + 24);
            if (xsdt != 0u) {
                root = xsdt;
                use_xsdt = 1;
            }
        }
        if (root != 0u) {
            *root_physical_out = root;
            *xsdt_out = use_xsdt;
        } else {
            found = 0;
        }
    }

    paging_unmap_mmio_region(scan_virtual, ACPI_RSDP_SCAN_SIZE);
    return found ? 0 : -2;
}

static int acpi_read_sdt_header(uint64_t physical, const char *signature,
                                uint32_t *length_out)
{
    uint64_t virtual_address = 0u;
    const uint8_t *header;
    uint32_t length;

    if (!physical || (physical & 3u) != 0u || !length_out)
        return -1;
    if (paging_map_mmio_region(physical, ACPI_SDT_HEADER_SIZE,
                               &virtual_address) != 0)
        return -2;

    header = (const uint8_t *)(uintptr_t)virtual_address;
    length = acpi_rd32(header + 4);
    int signature_valid = !signature ||
                          acpi_signature_is(header, signature);
    paging_unmap_mmio_region(virtual_address, ACPI_SDT_HEADER_SIZE);
    if (!signature_valid)
        return -3;
    if (length < ACPI_SDT_HEADER_SIZE || length > ACPI_SDT_MAX_SIZE)
        return -4;

    *length_out = length;
    return 0;
}

static int acpi_map_checked_sdt(uint64_t physical, const char *signature,
                                uint64_t *virtual_out, uint32_t *length_out)
{
    uint64_t virtual_address = 0u;
    uint32_t length = 0u;

    if (!virtual_out || !length_out)
        return -1;
    int header_rc = acpi_read_sdt_header(physical, signature, &length);
    if (header_rc != 0)
        return -10 + header_rc;
    if (paging_map_mmio_region(physical, length, &virtual_address) != 0)
        return -20;

    const uint8_t *table = (const uint8_t *)(uintptr_t)virtual_address;
    if (!acpi_signature_is(table, signature) ||
        acpi_rd32(table + 4) != length) {
        paging_unmap_mmio_region(virtual_address, length);
        return -21;
    }
    if (!acpi_checksum_valid(table, length)) {
        paging_unmap_mmio_region(virtual_address, length);
        return -22;
    }

    *virtual_out = virtual_address;
    *length_out = length;
    return 0;
}

static int acpi_discover_root(uint64_t root_physical, int use_xsdt,
                              struct pros_acpi_madt *out)
{
    struct pros_acpi_madt parsed = {0};
    uint64_t root_virtual = 0u;
    uint32_t root_length = 0u;
    uint32_t entry_size = use_xsdt ? 8u : 4u;
    uint32_t entry_count;
    const char *root_signature = use_xsdt ? "XSDT" : "RSDT";

    if (!out || !root_physical ||
        (root_physical & (entry_size - 1u)) != 0u)
        return -3;
    int root_map_rc = acpi_map_checked_sdt(root_physical, root_signature,
                                           &root_virtual, &root_length);
    if (root_map_rc != 0)
        return -30 + root_map_rc;

    if ((root_length - ACPI_SDT_HEADER_SIZE) % entry_size != 0u) {
        paging_unmap_mmio_region(root_virtual, root_length);
        return -4;
    }

    entry_count = (root_length - ACPI_SDT_HEADER_SIZE) / entry_size;
    if (entry_count == 0u || entry_count > ACPI_ROOT_MAX_ENTRIES) {
        paging_unmap_mmio_region(root_virtual, root_length);
        return -5;
    }

    const uint8_t *root = (const uint8_t *)(uintptr_t)root_virtual;
    uint32_t madt_count = 0u;
    int result = -6;

    for (uint32_t i = 0u; i < entry_count; ++i) {
        const uint8_t *entry = root + ACPI_SDT_HEADER_SIZE +
                               (uint64_t)i * entry_size;
        uint64_t child_physical = use_xsdt ? acpi_rd64(entry) :
                                            acpi_rd32(entry);
        uint64_t child_header_virtual = 0u;
        uint32_t child_length = 0u;

        /* ACPI SDT targets are 4-byte aligned even when indexed by XSDT. */
        if (!child_physical || (child_physical & 3u) != 0u) {
            result = -7;
            break;
        }

        for (uint32_t j = 0u; j < i; ++j) {
            const uint8_t *previous = root + ACPI_SDT_HEADER_SIZE +
                                      (uint64_t)j * entry_size;
            uint64_t previous_physical = use_xsdt ?
                acpi_rd64(previous) : acpi_rd32(previous);
            if (previous_physical == child_physical) {
                result = -8;
                break;
            }
        }
        if (result == -8)
            break;

        if (paging_map_mmio_region(child_physical,
                ACPI_SDT_HEADER_SIZE, &child_header_virtual) != 0) {
            result = -9;
            break;
        }

        const uint8_t *child_header =
            (const uint8_t *)(uintptr_t)child_header_virtual;
        child_length = acpi_rd32(child_header + 4);
        int is_madt = acpi_signature_is(child_header, "APIC");
        int header_valid = child_length >= ACPI_SDT_HEADER_SIZE &&
                           child_length <= ACPI_SDT_MAX_SIZE;
        paging_unmap_mmio_region(child_header_virtual,
                                 ACPI_SDT_HEADER_SIZE);
        if (!header_valid) {
            result = -10;
            break;
        }
        if (!is_madt)
            continue;

        if (++madt_count != 1u) {
            result = -11;
            break;
        }

        uint64_t madt_virtual = 0u;
        uint32_t madt_length = 0u;
        if (acpi_map_checked_sdt(child_physical, "APIC",
                                 &madt_virtual, &madt_length) != 0) {
            result = -12;
            break;
        }

        int parse_rc = pros_acpi_parse_madt(
            (const void *)(uintptr_t)madt_virtual, madt_length, &parsed);
        paging_unmap_mmio_region(madt_virtual, madt_length);
        if (parse_rc != 0) {
            result = -13;
            break;
        }
        result = 0;
    }

    paging_unmap_mmio_region(root_virtual, root_length);
    if (result == 0)
        *out = parsed;
    return result;
}

int pros_acpi_discover_madt_from_rsdp(const void *rsdp, size_t rsdp_size,
                                     struct pros_acpi_madt *out)
{
    const uint8_t *p = (const uint8_t *)rsdp;
    uint64_t root;
    int use_xsdt = 0;

    if (!p || !out || rsdp_size < 20u || rsdp_size > ACPI_RSDP_MAX_SIZE ||
        pros_boot_v1_validate_rsdp(rsdp, rsdp_size) != 0)
        return -1;

    root = acpi_rd32(p + 16);
    if (rsdp_size >= 36u && p[15] >= 2u) {
        uint64_t xsdt = acpi_rd64(p + 24);
        if (xsdt != 0u) {
            root = xsdt;
            use_xsdt = 1;
        }
    }
    return acpi_discover_root(root, use_xsdt, out);
}

/*
 * Multiboot2 ACPI tags carry a copied RSDP. Prefer this authenticated,
 * length-delimited handoff over scanning legacy firmware windows.
 */

/*
 * Copy the length-delimited RSDP out of the Multiboot2 handoff while the
 * bootstrap identity map is still active. paging_init() intentionally drops
 * reserved bootloader pages from the RAM direct map, so retaining the
 * physical boot-info pointer across that CR3 switch is not safe.
 */
int pros_acpi_extract_rsdp_from_multiboot2(
    const void *information, size_t available,
    void *rsdp_out, size_t capacity, size_t *rsdp_size_out)
{
    const uint8_t *info = (const uint8_t *)information;
    const uint32_t info_max_size = 1024u * 1024u;
    uint32_t total_size;

    if (!info || !rsdp_out || !rsdp_size_out || available < 16u)
        return -1;
    total_size = acpi_rd32(info);
    if (total_size < 16u || total_size > info_max_size ||
        total_size > available)
        return -2;

    for (uint32_t offset = 8u; offset <= total_size - 8u;) {
        const uint8_t *tag = info + offset;
        uint32_t type = acpi_rd32(tag);
        uint32_t tag_size = acpi_rd32(tag + 4u);
        if (tag_size < 8u || tag_size > total_size - offset)
            return -3;
        if (type == 0u)
            return tag_size == 8u ? -5 : -3;
        if (type == 14u || type == 15u) {
            const uint8_t *rsdp = tag + 8u;
            size_t rsdp_size;
            if (type == 14u) {
                rsdp_size = 20u;
            } else {
                if (tag_size < 44u)
                    return -4;
                rsdp_size = acpi_rd32(rsdp + 20u);
                if (rsdp_size < 36u || rsdp_size > ACPI_RSDP_MAX_SIZE ||
                    rsdp_size > tag_size - 8u)
                    return -4;
            }
            if (rsdp_size > capacity ||
                pros_boot_v1_validate_rsdp(rsdp, rsdp_size) != 0)
                return -4;
            for (size_t i = 0u; i < rsdp_size; ++i)
                ((uint8_t *)rsdp_out)[i] = rsdp[i];
            *rsdp_size_out = rsdp_size;
            return 0;
        }
        uint64_t next = ((uint64_t)offset + tag_size + 7u) & ~7ULL;
        if (next <= offset || next > total_size)
            return -3;
        offset = (uint32_t)next;
    }
    return -5;
}

int pros_acpi_discover_madt_from_multiboot2(
    uint64_t info_physical, struct pros_acpi_madt *out)
{
    const uint64_t early_identity_limit = 0x40000000ULL;
    const uint32_t info_max_size = 1024u * 1024u;
    const uint8_t *info;
    uint32_t total_size;

    if (!out || !info_physical ||
        info_physical > early_identity_limit - 8u)
        return -1;

    info = (const uint8_t *)(uintptr_t)info_physical;
    total_size = acpi_rd32(info);
    if (total_size < 16u || total_size > info_max_size ||
        total_size > early_identity_limit - info_physical)
        return -2;

    for (uint32_t offset = 8u; offset <= total_size - 8u;) {
        const uint8_t *tag = info + offset;
        uint32_t type = acpi_rd32(tag);
        uint32_t tag_size = acpi_rd32(tag + 4);
        if (tag_size < 8u || tag_size > total_size - offset)
            return -3;
        if (type == 0u)
            return tag_size == 8u ? -4 : -3;
        if (type == 14u || type == 15u) {
            const uint8_t *rsdp = tag + 8u;
            size_t rsdp_size = type == 14u ? 20u :
                               (tag_size >= 44u ? acpi_rd32(rsdp + 20u) : 0u);
            if (rsdp_size != 0u && rsdp_size <= tag_size - 8u)
                return pros_acpi_discover_madt_from_rsdp(
                    rsdp, rsdp_size, out);
        }
        uint64_t next = ((uint64_t)offset + tag_size + 7u) & ~7ULL;
        if (next <= offset || next > total_size)
            return -3;
        offset = (uint32_t)next;
    }
    return -5;
}

int pros_acpi_discover_madt(struct pros_acpi_madt *out,
                            uint64_t *root_physical_out)
{
    uint64_t root_physical = 0u;
    int use_xsdt = 0;

    if (root_physical_out)
        *root_physical_out = 0u;
    if (!out)
        return -1;
    if (acpi_find_root(&root_physical, &use_xsdt) != 0)
        return -2;
    if (root_physical_out)
        *root_physical_out = root_physical;
    return acpi_discover_root(root_physical, use_xsdt, out);
}
