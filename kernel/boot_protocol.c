#include "abi/boot.h"

#include <stdint.h>

struct boot_region {
    uint32_t offset;
    uint32_t size;
};

#define BOOT_EARLY_PHYS_LIMIT 0x40000000ULL

static int add_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (b > UINT64_MAX - a) return 0;
    *out = a + b;
    return 1;
}

static int phys_ranges_overlap(uint64_t a, uint64_t a_len,
                               uint64_t b, uint64_t b_len)
{
    uint64_t a_end, b_end;
    if (!a_len || !b_len ||
        !add_u64(a, a_len, &a_end) ||
        !add_u64(b, b_len, &b_end))
        return 0;
    return a < b_end && b < a_end;
}

static int region_valid(struct boot_region r, uint32_t total)
{
    return r.offset >= PROSENJIT_BOOT_V1_HEADER_SIZE &&
           r.size != 0u && r.offset <= total && r.size <= total - r.offset;
}

static int regions_overlap(struct boot_region a, struct boot_region b)
{
    uint64_t a_end = (uint64_t)a.offset + a.size;
    uint64_t b_end = (uint64_t)b.offset + b.size;
    return (uint64_t)a.offset < b_end && (uint64_t)b.offset < a_end;
}

static int range_reserved_by_map(
    const struct pros_boot_v1_mmap_entry *entries, uint32_t count,
    uint64_t base, uint64_t length)
{
    uint64_t end, cursor;
    if (!length || !add_u64(base, length, &end)) return 0;
    cursor = base;
    for (uint32_t i = 0; i < count && cursor < end; ++i) {
        uint64_t entry_end;
        if (!add_u64(entries[i].base, entries[i].length, &entry_end))
            return 0;
        if (entry_end <= cursor) continue;
        if (entries[i].base > cursor ||
            entries[i].type == PROSENJIT_BOOT_MEMORY_USABLE)
            return 0;
        cursor = entry_end < end ? entry_end : end;
    }
    return cursor == end;
}

static int all_zero(const uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i)
        if (p[i] != 0u) return 0;
    return 1;
}

static int fixed_ascii_eq(const uint8_t *field, uint32_t width,
                          const char *value)
{
    uint32_t i = 0u;
    while (value[i] != '\0') {
        if (i >= width || field[i] != (uint8_t)value[i]) return 0;
        ++i;
    }
    if (i >= width) return 0;
    /* EDD3 fixed-width ASCII fields may be NUL-padded or space-padded.
     * Require one consistent padding form; mixed/trailing data is rejected. */
    if (field[i] == 0u)
        return all_zero(field + i + 1u, width - i - 1u);
    if (field[i] != (uint8_t)' ')
        return 0;
    for (++i; i < width; ++i)
        if (field[i] != (uint8_t)' ') return 0;
    return 1;
}

int pros_boot_v1_parse_with_limit(const void *allocation, size_t available_bytes,
                                  uint64_t expected_phys, uint64_t physical_limit,
                                  struct pros_boot_v1_view *out)
{
    const uint8_t *bytes = (const uint8_t *)allocation;
    const struct pros_boot_v1_header *h;
    struct boot_region header_region = {0u, PROSENJIT_BOOT_V1_HEADER_SIZE};
    struct boot_region mmap_region, module_region, device_region;
    uint64_t allocation_end;
    uint64_t mmap_bytes;
    uint64_t module_bytes;
    int has_usable = 0;

    if (!bytes || !out || available_bytes < PROSENJIT_BOOT_V1_HEADER_SIZE)
        return -1;
    if (physical_limit < BOOT_EARLY_PHYS_LIMIT || physical_limit > (1ULL << 52) ||
        (physical_limit & (physical_limit - 1u)) != 0u)
        return -2;
    if ((expected_phys & 7u) != 0u) return -2;

    h = (const struct pros_boot_v1_header *)bytes;
    if (h->magic != PROSENJIT_BOOT_V1_MAGIC ||
        h->version != PROSENJIT_BOOT_V1_VERSION ||
        h->header_size != PROSENJIT_BOOT_V1_HEADER_SIZE ||
        h->flags != 0u || h->self_phys != expected_phys)
        return -3;
    if (h->total_size < PROSENJIT_BOOT_V1_HEADER_SIZE ||
        h->total_size > PROSENJIT_BOOT_V1_MAX_SIZE ||
        (h->total_size & 7u) != 0u ||
        h->total_size > available_bytes)
        return -4;
    /* The handoff allocation itself is dereferenced through the bootstrap
     * identity map, so it remains inside the early mapping window. */
    if (!add_u64(expected_phys, h->total_size, &allocation_end) ||
        expected_phys >= BOOT_EARLY_PHYS_LIMIT ||
        allocation_end > BOOT_EARLY_PHYS_LIMIT ||
        allocation_end > physical_limit)
        return -5;
    if (!all_zero(h->reserved, sizeof(h->reserved))) return -6;

    if (h->mmap_count == 0u ||
        h->mmap_count > PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES ||
        h->mmap_entry_size != sizeof(struct pros_boot_v1_mmap_entry) ||
        h->mmap_offset == 0u || (h->mmap_offset & 7u) != 0u)
        return -7;
    mmap_bytes = (uint64_t)h->mmap_count * h->mmap_entry_size;
    if (mmap_bytes > UINT32_MAX) return -8;
    mmap_region.offset = h->mmap_offset;
    mmap_region.size = (uint32_t)mmap_bytes;
    if (!region_valid(mmap_region, h->total_size)) return -9;

    module_region.offset = h->modules_offset;
    module_region.size = 0u;
    if (h->modules_count == 0u) {
        if (h->modules_offset != 0u || h->module_entry_size != 0u)
            return -10;
    } else {
        if (h->modules_count > PROSENJIT_BOOT_V1_MAX_MODULES ||
            h->modules_offset == 0u || (h->modules_offset & 7u) != 0u ||
            h->module_entry_size != sizeof(struct pros_boot_v1_module_entry))
            return -10;
        module_bytes = (uint64_t)h->modules_count * h->module_entry_size;
        if (module_bytes > UINT32_MAX) return -11;
        module_region.size = (uint32_t)module_bytes;
        if (!region_valid(module_region, h->total_size)) return -12;
        if (regions_overlap(header_region, module_region) ||
            regions_overlap(mmap_region, module_region))
            return -13;
    }

    device_region.offset = h->boot_device_offset;
    device_region.size = h->boot_device_size;
    if (h->boot_device_size == 0u) {
        if (h->boot_device_offset != 0u ||
            h->boot_device_kind != PROSENJIT_BOOT_DEVICE_NONE)
            return -14;
    } else {
        if (h->boot_device_offset == 0u ||
            (h->boot_device_kind != PROSENJIT_BOOT_DEVICE_OPAQUE_V1 &&
             h->boot_device_kind != PROSENJIT_BOOT_DEVICE_BIOS_EDD_V1 &&
             h->boot_device_kind != PROSENJIT_BOOT_DEVICE_BIOS_EDD_PATH_V1 &&
             h->boot_device_kind != PROSENJIT_BOOT_DEVICE_UEFI_PATH_V1) ||
            !region_valid(device_region, h->total_size))
            return -14;
        if ((h->boot_device_kind == PROSENJIT_BOOT_DEVICE_BIOS_EDD_V1 &&
             h->boot_device_size != sizeof(struct pros_boot_v1_bios_edd_locator)) ||
            (h->boot_device_kind == PROSENJIT_BOOT_DEVICE_BIOS_EDD_PATH_V1 &&
             h->boot_device_size != sizeof(struct pros_boot_v1_bios_edd_path_locator)) ||
            (h->boot_device_kind == PROSENJIT_BOOT_DEVICE_UEFI_PATH_V1 &&
             (h->boot_device_size < sizeof(struct pros_boot_v1_uefi_path_locator) + 4u ||
              h->boot_device_size > sizeof(struct pros_boot_v1_uefi_path_locator) + PROSENJIT_BOOT_UEFI_PATH_MAX)))
            return -14;
        if (regions_overlap(header_region, device_region) ||
            regions_overlap(mmap_region, device_region) ||
            (module_region.size && regions_overlap(module_region, device_region)))
            return -15;
    }

    if (h->boot_device_kind == PROSENJIT_BOOT_DEVICE_UEFI_PATH_V1) {
        const struct pros_boot_v1_uefi_path_locator *uefi_path;
        if (pros_boot_v1_decode_uefi_path_locator(
                bytes + device_region.offset, device_region.size,
                &uefi_path) != 0)
            return -29;
    }

    if (regions_overlap(header_region, mmap_region)) return -16;

    if (h->framebuffer_format == PROSENJIT_BOOT_FRAMEBUFFER_NONE) {
        if (h->framebuffer_phys || h->framebuffer_size ||
            h->framebuffer_width || h->framebuffer_height ||
            h->framebuffer_pitch)
            return -17;
    } else {
        uint64_t min_pitch, required_size, fb_end;
        if ((h->framebuffer_format != PROSENJIT_BOOT_FRAMEBUFFER_RGBX8888 &&
             h->framebuffer_format != PROSENJIT_BOOT_FRAMEBUFFER_BGRX8888) ||
            !h->framebuffer_phys || !h->framebuffer_size ||
            !h->framebuffer_width || !h->framebuffer_height)
            return -17;
        min_pitch = (uint64_t)h->framebuffer_width * 4u;
        required_size = (uint64_t)h->framebuffer_pitch * h->framebuffer_height;
        if (h->framebuffer_pitch < min_pitch ||
            required_size > h->framebuffer_size ||
            !add_u64(h->framebuffer_phys, h->framebuffer_size, &fb_end) ||
            h->framebuffer_phys >= physical_limit ||
            fb_end > physical_limit ||
            phys_ranges_overlap(h->framebuffer_phys, h->framebuffer_size,
                                expected_phys, h->total_size))
            return -18;
        (void)fb_end;
    }

    if (h->acpi_rsdp_phys == 0u) {
        if (h->acpi_rsdp_size != 0u) return -19;
    } else {
        uint64_t rsdp_end;
        if (h->acpi_rsdp_size < 20u ||
            !add_u64(h->acpi_rsdp_phys, h->acpi_rsdp_size, &rsdp_end) ||
            h->acpi_rsdp_phys >= physical_limit ||
            rsdp_end > physical_limit ||
            phys_ranges_overlap(h->acpi_rsdp_phys, h->acpi_rsdp_size,
                                expected_phys, h->total_size) ||
            (h->framebuffer_size &&
             phys_ranges_overlap(h->acpi_rsdp_phys, h->acpi_rsdp_size,
                                 h->framebuffer_phys, h->framebuffer_size)))
            return -19;
        (void)rsdp_end;
    }

    if (h->modules_count) {
        const struct pros_boot_v1_module_entry *m =
            (const struct pros_boot_v1_module_entry *)(bytes + module_region.offset);
        for (uint32_t i = 0; i < h->modules_count; ++i) {
            uint64_t end;
            if (!m[i].start || !m[i].length ||
                !add_u64(m[i].start, m[i].length, &end) ||
                m[i].start >= physical_limit ||
                end > physical_limit ||
                phys_ranges_overlap(m[i].start, m[i].length,
                                    expected_phys, h->total_size) ||
                (m[i].flags & ~PROSENJIT_BOOT_MODULE_OPTIONAL) != 0u)
                return -20;
            if ((h->framebuffer_size &&
                 phys_ranges_overlap(m[i].start, m[i].length,
                                     h->framebuffer_phys, h->framebuffer_size)) ||
                (h->acpi_rsdp_size &&
                 phys_ranges_overlap(m[i].start, m[i].length,
                                     h->acpi_rsdp_phys, h->acpi_rsdp_size)))
                return -20;
            for (uint32_t j = 0; j < i; ++j) {
                if (phys_ranges_overlap(m[i].start, m[i].length,
                                        m[j].start, m[j].length))
                    return -20;
            }
            if (m[i].type != PROSENJIT_BOOT_MODULE_INITRAMFS &&
                m[i].type != PROSENJIT_BOOT_MODULE_DRIVER_BUNDLE &&
                !(m[i].flags & PROSENJIT_BOOT_MODULE_OPTIONAL))
                return -21;
            (void)end;
        }
    }

    {
        const struct pros_boot_v1_mmap_entry *entries =
            (const struct pros_boot_v1_mmap_entry *)(bytes + mmap_region.offset);
        uint64_t previous_end = 0u;
        for (uint32_t i = 0; i < h->mmap_count; ++i) {
            uint64_t end;
            if (!entries[i].length || entries[i].attributes != 0u ||
                !add_u64(entries[i].base, entries[i].length, &end) ||
                entries[i].base >= physical_limit || end > physical_limit)
                return -22;
            if (i && entries[i].base < previous_end) return -23;
            if (entries[i].type == PROSENJIT_BOOT_MEMORY_USABLE)
                has_usable = 1;
            previous_end = end;
        }
    }
    if (!has_usable) return -24;

    /* Framebuffer MMIO is not required to be in the RAM map, but it must
     * never overlap a range advertised as allocator-usable memory. */
    if (h->framebuffer_size) {
        const struct pros_boot_v1_mmap_entry *entries =
            (const struct pros_boot_v1_mmap_entry *)(bytes + mmap_region.offset);
        for (uint32_t i = 0; i < h->mmap_count; ++i) {
            if (entries[i].type == PROSENJIT_BOOT_MEMORY_USABLE &&
                phys_ranges_overlap(h->framebuffer_phys, h->framebuffer_size,
                                    entries[i].base, entries[i].length))
                return -28;
        }
    }

    {
        const struct pros_boot_v1_mmap_entry *entries =
            (const struct pros_boot_v1_mmap_entry *)(bytes + mmap_region.offset);
        if (!range_reserved_by_map(entries, h->mmap_count,
                                   expected_phys, h->total_size))
            return -25;
        if (h->acpi_rsdp_size &&
            !range_reserved_by_map(entries, h->mmap_count,
                                   h->acpi_rsdp_phys, h->acpi_rsdp_size))
            return -26;
        if (h->modules_count) {
            const struct pros_boot_v1_module_entry *modules =
                (const struct pros_boot_v1_module_entry *)(bytes + module_region.offset);
            for (uint32_t i = 0; i < h->modules_count; ++i) {
                if (!range_reserved_by_map(entries, h->mmap_count,
                                           modules[i].start, modules[i].length))
                    return -27;
            }
        }
    }

    out->header = h;
    out->mmap = (const struct pros_boot_v1_mmap_entry *)(bytes + mmap_region.offset);
    out->modules = h->modules_count
        ? (const struct pros_boot_v1_module_entry *)(bytes + module_region.offset)
        : (const struct pros_boot_v1_module_entry *)0;
    out->boot_device = h->boot_device_size ? bytes + device_region.offset : (const uint8_t *)0;
    return 0;
}

/* Compatibility wrapper for callers that only have the legacy 1-GiB
 * bootstrap physical window. New boot producers must pass decoded MAXPHYADDR. */
int pros_boot_v1_parse(const void *allocation, size_t available_bytes,
                       uint64_t expected_phys, struct pros_boot_v1_view *out)
{
    return pros_boot_v1_parse_with_limit(allocation, available_bytes,
                                         expected_phys, BOOT_EARLY_PHYS_LIMIT,
                                         out);
}


/* Validate a copied ACPI Root System Description Pointer without
 * dereferencing its physical address. The caller must first map/copy the
 * complete range using the platform's validated physical-access policy. */
int pros_boot_v1_validate_rsdp(const void *rsdp, size_t available_bytes)
{
    static const uint8_t signature[8] = {
        'R', 'S', 'D', ' ', 'P', 'T', 'R', ' '
    };
    const uint8_t *bytes = (const uint8_t *)rsdp;
    uint32_t declared_length;
    uint8_t sum = 0u;

    if (!bytes || available_bytes < 20u) return -1;
    for (size_t i = 0u; i < sizeof(signature); ++i)
        if (bytes[i] != signature[i]) return -2;

    /* ACPI revision 0 is the original 20-byte RSDP. Revision 1 is
     * reserved/unsupported; revision 2 and later use the extended form. */
    if (bytes[15] == 0u) {
        if (available_bytes != 20u) return -3;
        for (size_t i = 0u; i < 20u; ++i) sum = (uint8_t)(sum + bytes[i]);
        return sum == 0u ? 0 : -4;
    }
    if (bytes[15] == 1u || available_bytes < 36u) return -3;

    declared_length = (uint32_t)bytes[20] |
                      ((uint32_t)bytes[21] << 8) |
                      ((uint32_t)bytes[22] << 16) |
                      ((uint32_t)bytes[23] << 24);
    if (declared_length < 36u || declared_length != available_bytes)
        return -5;

    /* ACPI reserves bytes 33..35 in the revision-2+ RSDP; require zero. */
    if (bytes[33] != 0u || bytes[34] != 0u || bytes[35] != 0u)
        return -7;

    sum = 0u;
    for (size_t i = 0u; i < 20u; ++i) sum = (uint8_t)(sum + bytes[i]);
    if (sum != 0u) return -4;

    sum = 0u;
    for (size_t i = 0u; i < available_bytes; ++i)
        sum = (uint8_t)(sum + bytes[i]);
    return sum == 0u ? 0 : -6;
}


/* Pure decoder: the caller captures CPUID on the boot CPU before parsing
 * firmware-supplied physical ranges. Do not silently substitute 52 bits. */
int pros_boot_v1_decode_maxphyaddr(uint32_t max_extended_leaf,
                                   uint32_t extended_leaf_8_eax,
                                   uint32_t leaf_1_edx,
                                   uint8_t *physical_bits,
                                   uint64_t *physical_limit)
{
    uint32_t width;

    if (!physical_bits || !physical_limit) return -1;
    if (max_extended_leaf >= 0x80000008u) {
        width = extended_leaf_8_eax & 0xffu;
    } else {
        /* CPUID.01H:EDX.PAE is bit 6. Long mode alone is not enough
         * to infer a physical-address width when leaf 80000008 is absent. */
        if ((leaf_1_edx & (1u << 6)) == 0u) return -2;
        width = 36u;
    }

    if (width < 32u || width > 52u) return -3;
    *physical_bits = (uint8_t)width;
    *physical_limit = 1ULL << width;
    return 0;
}

/* Validate the legacy EDD 1.1 locator. This remains firmware-local data. */
int pros_boot_v1_decode_bios_edd_locator(
    const void *payload, size_t payload_size,
    const struct pros_boot_v1_bios_edd_locator **out)
{
    const struct pros_boot_v1_bios_edd_locator *locator =
        (const struct pros_boot_v1_bios_edd_locator *)payload;
    if (!payload || !out || payload_size != sizeof(*locator))
        return -1;
    if (locator->magic != PROSENJIT_BOOT_BIOS_EDD_MAGIC ||
        locator->size != sizeof(*locator) || locator->version != 1u ||
        locator->source != PROSENJIT_BOOT_DEVICE_SOURCE_BIOS_EDD)
        return -2;
    if (locator->edd_version < 0x21u || (locator->edd_features & 1u) == 0u)
        return -3;
    if (locator->bytes_per_sector < 512u ||
        locator->bytes_per_sector > 4096u ||
        (locator->bytes_per_sector & (locator->bytes_per_sector - 1u)) != 0u ||
        locator->total_sectors == 0u || locator->reserved0 != 0u ||
        !all_zero(locator->reserved, sizeof(locator->reserved)))
        return -4;
    *out = locator;
    return 0;
}


/* Validate a copied UEFI device path. This checks only the wire-format
 * framing; matching a path to an enumerated controller/device is a separate
 * kernel operation and must yield exactly one candidate. */
int pros_boot_v1_decode_uefi_path_locator(
    const void *payload, size_t payload_size,
    const struct pros_boot_v1_uefi_path_locator **out)
{
    const struct pros_boot_v1_uefi_path_locator *locator =
        (const struct pros_boot_v1_uefi_path_locator *)payload;
    size_t offset = 0u;
    int found_end = 0;

    if (!payload || !out ||
        payload_size < sizeof(*locator) + 4u ||
        payload_size > sizeof(*locator) + PROSENJIT_BOOT_UEFI_PATH_MAX)
        return -1;
    if (locator->magic != PROSENJIT_BOOT_UEFI_PATH_MAGIC ||
        locator->size != payload_size || locator->version != 1u ||
        locator->source != PROSENJIT_BOOT_DEVICE_SOURCE_UEFI ||
        locator->path_size != payload_size - sizeof(*locator) ||
        locator->reserved != 0u || locator->flags != 0u)
        return -2;

    while (offset < locator->path_size) {
        const uint8_t *node = locator->path_bytes + offset;
        uint16_t node_length;
        if (locator->path_size - offset < 4u) return -3;
        node_length = (uint16_t)node[2] | ((uint16_t)node[3] << 8);
        if (node_length < 4u || node_length > locator->path_size - offset)
            return -3;
        if (node[0] == 0x7fu) {
            /* Only End Entire is valid here. End Instance would make the
             * payload multi-instance and ambiguous for single-device match. */
            if (node[1] != 0xffu || node_length != 4u ||
                offset + node_length != locator->path_size)
                return -4;
            found_end = 1;
            offset += node_length;
            break;
        }
        offset += node_length;
    }
    if (!found_end || offset != locator->path_size) return -5;
    *out = locator;
    return 0;
}

/* Decode the EDD 3.0 path block; it is not an authorization token. */
int pros_boot_v1_decode_bios_edd_path_locator(
    const void *payload, size_t payload_size,
    const struct pros_boot_v1_bios_edd_path_locator **out)
{
    const struct pros_boot_v1_bios_edd_path_locator *locator =
        (const struct pros_boot_v1_bios_edd_path_locator *)payload;
    const uint8_t *path;
    uint8_t sum = 0u;
    int host_pci, host_isa;
    int type_ata, type_atapi, type_scsi, type_usb, type_1394, type_fibre;
    if (!payload || !out || payload_size != sizeof(*locator))
        return -1;
    if (locator->magic != PROSENJIT_BOOT_BIOS_EDD_PATH_MAGIC ||
        locator->size != sizeof(*locator) || locator->version != 1u ||
        locator->source != PROSENJIT_BOOT_DEVICE_SOURCE_BIOS_EDD)
        return -2;
    /* Trust the explicit AH=41h path-information capability, not a
     * version-number threshold: some firmware reports 2.3 while returning
     * a complete EDD3 path. Signature, declared length, reserved bytes and
     * checksum below remain mandatory before the locator is accepted. */
    if ((locator->edd_features & 0x0005u) != 0x0005u)
        return -3;
    if (locator->bytes_per_sector < 512u ||
        locator->bytes_per_sector > 4096u ||
        (locator->bytes_per_sector & (locator->bytes_per_sector - 1u)) != 0u ||
        locator->total_sectors == 0u || locator->reserved0 != 0u)
        return -4;
    if (locator->path_signature != PROSENJIT_BOOT_BIOS_EDD_PATH_SIGNATURE ||
        locator->path_length != PROSENJIT_BOOT_BIOS_EDD_PATH_LENGTH ||
        !all_zero(locator->path_reserved, sizeof(locator->path_reserved)) ||
        locator->path_reserved1 != 0u)
        return -5;
    path = (const uint8_t *)locator +
        offsetof(struct pros_boot_v1_bios_edd_path_locator, path_signature);
    for (uint32_t i = 0u; i < PROSENJIT_BOOT_BIOS_EDD_PATH_LENGTH; ++i)
        sum = (uint8_t)(sum + path[i]);
    if (sum != 0u) return -6;
    host_pci = fixed_ascii_eq(locator->host_bus, sizeof(locator->host_bus), "PCI");
    host_isa = fixed_ascii_eq(locator->host_bus, sizeof(locator->host_bus), "ISA");
    type_ata = fixed_ascii_eq(locator->interface_type, sizeof(locator->interface_type), "ATA");
    type_atapi = fixed_ascii_eq(locator->interface_type, sizeof(locator->interface_type), "ATAPI");
    type_scsi = fixed_ascii_eq(locator->interface_type, sizeof(locator->interface_type), "SCSI");
    type_usb = fixed_ascii_eq(locator->interface_type, sizeof(locator->interface_type), "USB");
    type_1394 = fixed_ascii_eq(locator->interface_type, sizeof(locator->interface_type), "1394");
    type_fibre = fixed_ascii_eq(locator->interface_type, sizeof(locator->interface_type), "FIBRE");
    if ((!host_pci && !host_isa) ||
        !(type_ata || type_atapi || type_scsi || type_usb || type_1394 || type_fibre))
        return -7;
    if (host_pci) {
        /*
         * EDD 3.0 PCI interface path: bus, slot, function, channel.
         * Channel 0/1 identifies primary/secondary IDE interfaces on the
         * same controller BDF. This kernel's legacy PIO path supports only
         * those two channels; the remaining four bytes are reserved.
         */
        if (locator->interface_path[0] == 0xFFu ||
            locator->interface_path[1] > 31u ||
            locator->interface_path[2] > 7u ||
            locator->interface_path[3] > 1u ||
            !all_zero(locator->interface_path + 4u, 4u))
            return -8;
    } else if ((locator->interface_path[0] == 0u &&
                locator->interface_path[1] == 0u) ||
               !all_zero(locator->interface_path + 2u, 6u)) {
        return -8;
    }
    if (type_ata) {
        if (locator->device_path[0] > 1u ||
            !all_zero(locator->device_path + 1u, 7u)) return -9;
    } else if (type_atapi) {
        if (locator->device_path[0] > 1u ||
            !all_zero(locator->device_path + 2u, 6u)) return -9;
    } else if (type_scsi) {
        if (!all_zero(locator->device_path + 1u, 7u)) return -9;
    } else if (type_1394 || type_fibre) {
        if (all_zero(locator->device_path, 8u)) return -9;
    }
    /* EDD 3.0 leaves USB device-path encoding undefined: never match it. */
    *out = locator;
    return 0;
}
