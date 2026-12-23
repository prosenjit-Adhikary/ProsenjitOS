#include "acpi_runtime.h"
#include "acpi_boot.h"

#include <stdint.h>

#define MB2_TAG_END 0u
#define MB2_TAG_MMAP 6u
#define MB2_MEMORY_AVAILABLE 1u
#define MB2_MAX_TAGS 4096u

struct mb2_tag_header {
    uint32_t type;
    uint32_t size;
};

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t *p)
{
    return (uint64_t)read_le32(p) |
           ((uint64_t)read_le32(p + 4u) << 32);
}

static int add_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (b > UINT64_MAX - a)
        return 0;
    *out = a + b;
    return 1;
}

int pros_acpi_boot_v1_range_reserved(const struct pros_boot_v1_view *view,
                                     uint64_t base, uint64_t length)
{
    uint64_t end;
    uint64_t cursor;
    uint64_t previous_end = 0u;
    uint8_t covered = 0u;
    if (!view || !view->header || !view->mmap ||
        view->header->mmap_count == 0u || length == 0u ||
        !add_u64(base, length, &end))
        return 0;

    cursor = base;
    for (uint32_t i = 0u; i < view->header->mmap_count; ++i) {
        const struct pros_boot_v1_mmap_entry *entry = &view->mmap[i];
        uint64_t entry_end;
        if (entry->length == 0u ||
            !add_u64(entry->base, entry->length, &entry_end) ||
            (i != 0u && entry->base < previous_end))
            return 0;
        previous_end = entry_end;
        if (entry_end <= cursor)
            continue;
        if (entry->base > cursor ||
            entry->type == PROSENJIT_BOOT_MEMORY_USABLE)
            return 0;
        if (!covered) {
            cursor = entry_end < end ? entry_end : end;
            if (cursor == end)
                covered = 1u;
        }
    }
    return covered != 0u;
}

int pros_acpi_multiboot2_range_reserved(const void *info,
                                        size_t available_bytes,
                                        uint64_t base, uint64_t length)
{
    const uint8_t *bytes = (const uint8_t *)info;
    const uint8_t *mmap_entries = 0;
    uint32_t mmap_entry_size = 0u;
    uint32_t mmap_count = 0u;
    uint32_t total_size;
    uint32_t offset;
    uint32_t tag_count = 0u;
    uint64_t end;
    uint64_t cursor;
    uint64_t previous_end = 0u;
    uint8_t end_seen = 0u;
    uint8_t covered = 0u;

    if (!bytes || available_bytes < 8u || length == 0u ||
        !add_u64(base, length, &end))
        return 0;
    total_size = read_le32(bytes);
    if (total_size < 16u || total_size > PROS_ACPI_MB2_MAX_INFO_SIZE ||
        total_size > available_bytes || read_le32(bytes + 4u) != 0u)
        return 0;

    offset = 8u;
    while (offset <= total_size && total_size - offset >= 8u) {
        const uint8_t *tag = bytes + offset;
        uint32_t type = read_le32(tag);
        uint32_t size = read_le32(tag + 4u);
        uint32_t next;
        if (++tag_count > MB2_MAX_TAGS || size < 8u ||
            size > total_size - offset)
            return 0;
        if (type == MB2_TAG_END) {
            if (size != 8u || offset + size != total_size)
                return 0;
            end_seen = 1u;
            break;
        }
        if (type == MB2_TAG_MMAP) {
            if (mmap_entries || size < 16u)
                return 0;
            mmap_entry_size = read_le32(tag + 8u);
            if (mmap_entry_size < 24u ||
                (size - 16u) % mmap_entry_size != 0u)
                return 0;
            mmap_entries = tag + 16u;
            mmap_count = (size - 16u) / mmap_entry_size;
        }
        if (size > UINT32_MAX - 7u)
            return 0;
        next = offset + size;
        if (next > UINT32_MAX - 7u)
            return 0;
        offset = (next + 7u) & ~7u;
    }
    if (!end_seen || !mmap_entries || mmap_count == 0u ||
        mmap_count > PROS_ACPI_ROOT_MAX_ENTRIES)
        return 0;

    cursor = base;
    for (uint32_t i = 0u; i < mmap_count; ++i) {
        const uint8_t *entry = mmap_entries + (size_t)i * mmap_entry_size;
        uint64_t entry_base = read_le64(entry);
        uint64_t entry_length = read_le64(entry + 8u);
        uint64_t entry_end;
        uint32_t type = read_le32(entry + 16u);
        if (entry_length == 0u ||
            !add_u64(entry_base, entry_length, &entry_end) ||
            (i != 0u && entry_base < previous_end))
            return 0;
        previous_end = entry_end;
        if (entry_end <= cursor)
            continue;
        if (entry_base > cursor || type == MB2_MEMORY_AVAILABLE)
            return 0;
        if (!covered) {
            cursor = entry_end < end ? entry_end : end;
            if (cursor == end)
                covered = 1u;
        }
    }
    return covered != 0u;
}

int pros_acpi_discover_from_rsdp(const void *rsdp, size_t rsdp_size,
                                 pros_acpi_phys_reader reader,
                                 void *reader_context,
                                 struct pros_acpi_runtime_result *out)
{
    struct pros_acpi_root_result root;
    struct pros_acpi_madt_info madt;
    struct pros_acpi_runtime_result result;
    const uint8_t *madt_table = 0;
    int rc;

    if (!rsdp || !reader || !out)
        return PROS_ACPI_RUNTIME_EINVAL;
    rc = pros_acpi_find_madt(rsdp, rsdp_size, reader, reader_context, &root);
    if (rc != PROS_ACPI_ROOT_OK)
        return PROS_ACPI_RUNTIME_EROOT;
    if (reader(reader_context, root.madt_phys, root.madt_length,
               &madt_table) != 0 || !madt_table)
        return PROS_ACPI_RUNTIME_EREAD;
    rc = pros_acpi_madt_parse(madt_table, root.madt_length, &madt);
    if (rc != PROS_ACPI_MADT_OK)
        return PROS_ACPI_RUNTIME_EMADT;

    result.root = root;
    result.madt = madt;
    *out = result;
    return PROS_ACPI_RUNTIME_OK;
}
