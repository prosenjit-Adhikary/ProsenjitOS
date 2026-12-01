#include "acpi_boot.h"
#include "abi/boot.h"

#define MB2_TAG_END 0u
#define MB2_TAG_ACPI_OLD 14u
#define MB2_TAG_ACPI_NEW 15u
#define MB2_TAG_HEADER_SIZE 8u
#define MB2_TAG_MMAP 6u
#define MB2_MMAP_HEADER_SIZE 16u
#define MB2_MMAP_ENTRY_MIN_SIZE 24u
#define MB2_MMAP_ENTRY_MAX_SIZE 256u
#define MB2_MMAP_MAX_ENTRIES 4096u

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t *p)
{
    return (uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4u) << 32);
}

static int add_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (!out || b > UINT64_MAX - a) return 0;
    *out = a + b;
    return 1;
}

/*
 * Prove that a physical interval is completely covered by non-available
 * Multiboot2 memory-map entries. Only reserved (2), ACPI reclaimable (3),
 * and ACPI NVS (4) types are readable; available, bad-RAM, and unknown types
 * fail closed. The caller supplies the still-live, bounded info block.
 */
static int multiboot2_range_covered(const void *info,
                                     size_t available_bytes,
                                     uint64_t base, uint64_t length,
                                     uint32_t allowed_types)
{
    const uint8_t *bytes = (const uint8_t *)info;
    const uint8_t *map_entries = 0;
    uint32_t map_entry_size = 0u, map_count = 0u;
    uint32_t total_size, offset = 8u, tags = 0u;
    uint8_t seen_map = 0u, seen_end = 0u;
    uint64_t end, cursor;

    if (!bytes || !length || !add_u64(base, length, &end))
        return 0;
    if (available_bytes < 16u)
        return 0;
    total_size = read_le32(bytes);
    if (read_le32(bytes + 4u) != 0u || total_size < 16u ||
        total_size > PROS_ACPI_MB2_MAX_INFO_SIZE ||
        total_size > available_bytes)
        return 0;

    while (offset < total_size) {
        uint32_t type, size, aligned_size;
        if (total_size - offset < MB2_TAG_HEADER_SIZE) return 0;
        type = read_le32(bytes + offset);
        size = read_le32(bytes + offset + 4u);
        if (size < MB2_TAG_HEADER_SIZE || size > total_size - offset)
            return 0;
        if (++tags > PROS_ACPI_MB2_MAX_TAGS) return 0;

        if (type == MB2_TAG_END) {
            if (size != MB2_TAG_HEADER_SIZE || offset + size != total_size)
                return 0;
            offset += size;
            seen_end = 1u;
            break;
        }
        if (type == MB2_TAG_MMAP) {
            uint32_t entry_size, entry_version;
            uint32_t payload_size;
            if (seen_map || size < MB2_MMAP_HEADER_SIZE) return 0;
            entry_size = read_le32(bytes + offset + 8u);
            entry_version = read_le32(bytes + offset + 12u);
            payload_size = size - MB2_MMAP_HEADER_SIZE;
            if (entry_version != 0u ||
                entry_size < MB2_MMAP_ENTRY_MIN_SIZE ||
                entry_size > MB2_MMAP_ENTRY_MAX_SIZE ||
                payload_size == 0u || payload_size % entry_size != 0u)
                return 0;
            map_count = payload_size / entry_size;
            if (map_count > MB2_MMAP_MAX_ENTRIES) return 0;
            map_entry_size = entry_size;
            map_entries = bytes + offset + MB2_MMAP_HEADER_SIZE;
            seen_map = 1u;
        }
        if (size > UINT32_MAX - 7u) return 0;
        aligned_size = (size + 7u) & ~7u;
        if (aligned_size > total_size - offset) return 0;
        offset += aligned_size;
    }
    if (offset != total_size || !seen_end || !seen_map || !map_entries)
        return 0;

    cursor = base;
    {
        uint64_t previous_end = 0u;
        for (uint32_t i = 0u; i < map_count; ++i) {
            const uint8_t *entry = map_entries + (size_t)i * map_entry_size;
            uint64_t entry_base = read_le64(entry);
            uint64_t entry_length = read_le64(entry + 8u);
            uint64_t entry_end;
            uint32_t entry_type = read_le32(entry + 16u);
            if (!entry_length || read_le32(entry + 20u) != 0u ||
                (entry_type < 1u || entry_type > 5u) ||
                !add_u64(entry_base, entry_length, &entry_end) ||
                (i != 0u && entry_base < previous_end))
                return 0;
            previous_end = entry_end;
            if (cursor >= end || entry_end <= cursor) continue;
            if (entry_base > cursor || entry_type >= 32u ||
                (allowed_types & (1u << entry_type)) == 0u)
                return 0;
            cursor = entry_end < end ? entry_end : end;
        }
    }
    return cursor == end;
}


int pros_acpi_rsdp_from_multiboot2(const void *info, size_t available_bytes,
                                   void *out, size_t out_capacity,
                                   size_t *out_size)
{
    const uint8_t *bytes = (const uint8_t *)info;
    const uint8_t *selected = 0;
    size_t selected_size = 0u;
    uint32_t total_size, offset = 8u, tags = 0u;
    uint8_t seen_old = 0u, seen_new = 0u, seen_end = 0u;

    if (!bytes || !out || !out_size || out_capacity == 0u)
        return PROS_ACPI_MB2_EINVAL;
    if (available_bytes < 16u)
        return PROS_ACPI_MB2_EFORMAT;

    total_size = read_le32(bytes);
    if (read_le32(bytes + 4u) != 0u ||
        total_size < 16u ||
        total_size > PROS_ACPI_MB2_MAX_INFO_SIZE ||
        total_size > available_bytes)
        return PROS_ACPI_MB2_EFORMAT;

    while (offset < total_size) {
        uint32_t type, size, aligned_size;
        const uint8_t *payload;
        size_t payload_size;
        int rsdp_rc;

        if (total_size - offset < MB2_TAG_HEADER_SIZE)
            return PROS_ACPI_MB2_EFORMAT;
        type = read_le32(bytes + offset);
        size = read_le32(bytes + offset + 4u);
        if (size < MB2_TAG_HEADER_SIZE || size > total_size - offset)
            return PROS_ACPI_MB2_EFORMAT;
        if (++tags > PROS_ACPI_MB2_MAX_TAGS)
            return PROS_ACPI_MB2_ENOSPC;

        if (type == MB2_TAG_END) {
            if (size != MB2_TAG_HEADER_SIZE ||
                offset + size != total_size)
                return PROS_ACPI_MB2_EFORMAT;
            offset += size;
            seen_end = 1u;
            break;
        }

        if (type == MB2_TAG_ACPI_OLD || type == MB2_TAG_ACPI_NEW) {
            payload = bytes + offset + MB2_TAG_HEADER_SIZE;
            payload_size = size - MB2_TAG_HEADER_SIZE;
            if (payload_size > PROS_ACPI_MB2_MAX_RSDP_SIZE)
                return PROS_ACPI_MB2_EFORMAT;
            rsdp_rc = pros_boot_v1_validate_rsdp(payload, payload_size);
            if (rsdp_rc != 0)
                return rsdp_rc == -4 || rsdp_rc == -6
                    ? PROS_ACPI_MB2_ECHECKSUM : PROS_ACPI_MB2_EFORMAT;

            if (type == MB2_TAG_ACPI_OLD) {
                if (seen_old || payload_size != 20u || payload[15] != 0u)
                    return PROS_ACPI_MB2_EFORMAT;
                seen_old = 1u;
                if (!seen_new) {
                    selected = payload;
                    selected_size = payload_size;
                }
            } else {
                if (seen_new || payload_size < 36u || payload[15] < 2u)
                    return PROS_ACPI_MB2_EFORMAT;
                seen_new = 1u;
                selected = payload;
                selected_size = payload_size;
            }
        }

        if (size > UINT32_MAX - 7u)
            return PROS_ACPI_MB2_EFORMAT;
        aligned_size = (size + 7u) & ~7u;
        if (aligned_size > total_size - offset)
            return PROS_ACPI_MB2_EFORMAT;
        offset += aligned_size;
    }

    if (offset != total_size || !seen_end)
        return PROS_ACPI_MB2_EFORMAT;
    if (!selected)
        return PROS_ACPI_MB2_ENOTFOUND;
    if (selected_size > out_capacity)
        return PROS_ACPI_MB2_ENOSPC;

    for (size_t i = 0u; i < selected_size; ++i)
        ((uint8_t *)out)[i] = selected[i];
    *out_size = selected_size;
    return PROS_ACPI_MB2_OK;
}

int pros_acpi_multiboot2_range_reserved(const void *info,
                                        size_t available_bytes,
                                        uint64_t base, uint64_t length)
{
    return multiboot2_range_covered(info, available_bytes, base, length,
                                    (1u << 2) | (1u << 3) | (1u << 4));
}

int pros_acpi_multiboot2_range_acpi_ram(const void *info,
                                        size_t available_bytes,
                                        uint64_t base, uint64_t length)
{
    return multiboot2_range_covered(info, available_bytes, base, length,
                                    (1u << 3) | (1u << 4));
}
