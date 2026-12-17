#include "grub_boot_adapter.h"

#include <stdint.h>

#define MB2_BOOT_INFO_MAX_SIZE (16u * 1024u * 1024u)
#define MB2_EARLY_PHYS_LIMIT   0x40000000ULL
#define MB2_TAG_END            0u
#define MB2_TAG_MODULE         3u
#define MB2_TAG_MMAP           6u
#define MB2_TAG_ACPI_OLD       14u
#define MB2_TAG_ACPI_NEW       15u
#define MB2_MEMORY_AVAILABLE   1u

struct reserved_range {
    uint64_t start;
    uint64_t end;
    uint8_t module;
};

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t *p)
{
    return (uint64_t)read_le32(p) |
           ((uint64_t)read_le32(p + 4u) << 32);
}

static int add_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (!out || b > UINT64_MAX - a)
        return 0;
    *out = a + b;
    return 1;
}

static void zero_bytes(void *destination, size_t length)
{
    uint8_t *p = (uint8_t *)destination;
    for (size_t i = 0u; i < length; ++i)
        p[i] = 0u;
}

static int module_kind(const uint8_t *command, uint32_t length,
                       uint32_t *type_out, uint32_t *flags_out)
{
    static const char initramfs[] = "initramfs";
    static const char driver_bundle[] = "driver-bundle";
    uint32_t terminator = length;

    if (!command || !type_out || !flags_out)
        return -1;
    for (uint32_t i = 0u; i < length; ++i) {
        if (command[i] == 0u) {
            terminator = i;
            break;
        }
    }
    if (terminator == length)
        return -1;

    if (terminator >= sizeof(initramfs) - 1u) {
        uint32_t i;
        for (i = 0u; i < sizeof(initramfs) - 1u; ++i)
            if (command[i] != (uint8_t)initramfs[i])
                break;
        if (i == sizeof(initramfs) - 1u &&
            (terminator == i || command[i] == ' ')) {
            *type_out = PROSENJIT_BOOT_MODULE_INITRAMFS;
            *flags_out = 0u;
            return 0;
        }
    }

    if (terminator >= sizeof(driver_bundle) - 1u) {
        uint32_t i;
        for (i = 0u; i < sizeof(driver_bundle) - 1u; ++i)
            if (command[i] != (uint8_t)driver_bundle[i])
                break;
        if (i == sizeof(driver_bundle) - 1u &&
            (terminator == i || command[i] == ' ')) {
            *type_out = PROSENJIT_BOOT_MODULE_DRIVER_BUNDLE;
            *flags_out = PROSENJIT_BOOT_MODULE_OPTIONAL;
            return 0;
        }
    }

    /* Unknown loader modules are retained only as explicitly optional data. */
    *type_out = 0u;
    *flags_out = PROSENJIT_BOOT_MODULE_OPTIONAL;
    return 0;
}

static int range_append(struct reserved_range *ranges, uint32_t *count,
                        uint32_t capacity, uint64_t start, uint64_t end,
                        uint8_t module)
{
    if (!ranges || !count || start >= end || *count >= capacity)
        return -1;
    ranges[*count].start = start;
    ranges[*count].end = end;
    ranges[*count].module = module;
    ++*count;
    return 0;
}

static void range_sort(struct reserved_range *ranges, uint32_t count)
{
    for (uint32_t i = 1u; i < count; ++i) {
        struct reserved_range value = ranges[i];
        uint32_t j = i;
        while (j != 0u && ranges[j - 1u].start > value.start) {
            ranges[j] = ranges[j - 1u];
            --j;
        }
        ranges[j] = value;
    }
}

static int range_normalize(struct reserved_range *ranges, uint32_t *count)
{
    uint32_t out = 0u;
    if (!ranges || !count)
        return -1;
    range_sort(ranges, *count);
    for (uint32_t i = 0u; i < *count; ++i) {
        if (out == 0u) {
            ranges[out++] = ranges[i];
            continue;
        }
        struct reserved_range *previous = &ranges[out - 1u];
        if (ranges[i].start < previous->end) {
            /* Kernel/storage reservations may overlap; modules may not. */
            if (ranges[i].module || previous->module)
                return -1;
            if (ranges[i].end > previous->end)
                previous->end = ranges[i].end;
            continue;
        }
        if (ranges[i].start == previous->end &&
            !ranges[i].module && !previous->module) {
            previous->end = ranges[i].end;
            continue;
        }
        ranges[out++] = ranges[i];
    }
    *count = out;
    return 0;
}

static int append_map_entry(struct pros_boot_v1_mmap_entry *entries,
                            uint32_t *count, uint64_t base, uint64_t length,
                            uint32_t type)
{
    uint64_t end;
    if (!entries || !count || !length ||
        *count >= PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES ||
        !add_u64(base, length, &end))
        return -1;
    (void)end;
    entries[*count].base = base;
    entries[*count].length = length;
    entries[*count].type = type;
    entries[*count].attributes = 0u;
    ++*count;
    return 0;
}


static int find_rsdp_storage(const uint8_t *entries, uint32_t count,
                            uint32_t stride,
                            const struct reserved_range *reserved,
                            uint32_t reserved_count,
                            uint64_t info_start, uint64_t info_end,
                            uint32_t copy_size, uint64_t physical_limit,
                            uint64_t *physical_out)
{
    uint64_t previous_end = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        const uint8_t *e = entries + (uint64_t)i * stride;
        uint64_t base = read_le64(e), length = read_le64(e + 8u), end;
        uint32_t type = read_le32(e + 16u);
        if (read_le32(e + 20u) != 0u || !length ||
            !add_u64(base, length, &end) || end > physical_limit ||
            (i && base < previous_end))
            return -1;
        previous_end = end;
        if (type != MB2_MEMORY_AVAILABLE) continue;
        uint64_t pos = base;
        while (pos < end && pos < MB2_EARLY_PHYS_LIMIT) {
            uint64_t gap = end;
            uint8_t skip = 0u;
            for (uint32_t r = 0u; r < reserved_count; ++r) {
                if (reserved[r].end <= pos || reserved[r].start >= end) continue;
                if (reserved[r].start <= pos) {
                    pos = reserved[r].end;
                    skip = 1u;
                    break;
                }
                if (reserved[r].start < gap) gap = reserved[r].start;
            }
            if (skip) continue;
            uint64_t candidate = (pos + 7u) & ~7ULL;
            if (candidate < pos || candidate >= MB2_EARLY_PHYS_LIMIT) break;
            if (candidate <= gap && copy_size <= gap - candidate &&
                copy_size <= MB2_EARLY_PHYS_LIMIT - candidate) {
                uint64_t candidate_end = candidate + copy_size;
                if (candidate < info_end && info_start < candidate_end) {
                    pos = info_end;
                    continue;
                }
                *physical_out = candidate;
                return 0;
            }
            if (gap <= pos) break;
            pos = gap;
        }
    }
    return -1;
}

int pros_grub_boot_v1_build(const void *multiboot_info,
                            size_t available_bytes,
                            uint64_t multiboot_info_phys,
                            uint64_t kernel_start,
                            uint64_t kernel_end,
                            uint64_t storage_phys,
                            void *storage,
                            size_t storage_capacity,
                            void *rsdp_storage,
                            size_t rsdp_storage_capacity,
                            uint64_t physical_limit,
                            struct pros_boot_v1_view *out)
{
    const uint8_t *info = (const uint8_t *)multiboot_info;
    const uint8_t *mmap_entries = 0;
    const uint8_t *rsdp_bytes = 0;
    uint32_t rsdp_size = 0u;
    uint64_t rsdp_phys = 0u;
    uint32_t mmap_tag_size = 0u;
    uint32_t mmap_entry_size = 0u;
    uint32_t mmap_count = 0u;
    struct pros_boot_v1_module_entry modules[PROSENJIT_BOOT_V1_MAX_MODULES];
    struct reserved_range reserved[PROSENJIT_BOOT_V1_MAX_MODULES + 4u];
    uint32_t module_count = 0u;
    uint32_t reserved_count = 0u;
    uint32_t initramfs_count = 0u;
    uint32_t info_size;
    uint32_t cursor;
    uint8_t end_seen = 0u;
    struct pros_boot_v1_view parsed;

    if (!info || available_bytes < 8u || !storage || !out ||
        ((uintptr_t)storage & 7u) != 0u || (storage_phys & 7u) != 0u ||
        !multiboot_info_phys || multiboot_info_phys >= MB2_EARLY_PHYS_LIMIT ||
        kernel_start >= kernel_end || kernel_end > physical_limit ||
        kernel_end > MB2_EARLY_PHYS_LIMIT ||
        storage_phys > UINT64_MAX - storage_capacity ||
        storage_phys + storage_capacity > physical_limit ||
        storage_phys + storage_capacity > MB2_EARLY_PHYS_LIMIT ||
        physical_limit < MB2_EARLY_PHYS_LIMIT ||
        physical_limit > (1ULL << 52) ||
        (physical_limit & (physical_limit - 1u)) != 0u ||
        storage_capacity < PROS_GRUB_BOOT_V1_STORAGE_SIZE ||
        (!rsdp_storage && rsdp_storage_capacity) ||
        (rsdp_storage &&
         (((uintptr_t)rsdp_storage & 7u) != 0u ||
          rsdp_storage_capacity == 0u || rsdp_storage_capacity > 4096u)))
        return -1;

    info_size = read_le32(info);
    if (read_le32(info + 4u) != 0u ||
        info_size < 16u || info_size > MB2_BOOT_INFO_MAX_SIZE ||
        info_size > available_bytes ||
        (info_size & 7u) != 0u ||
        multiboot_info_phys > MB2_EARLY_PHYS_LIMIT - info_size)
        return -2;

    cursor = 8u;
    while (cursor <= info_size && info_size - cursor >= 8u) {
        const uint8_t *tag = info + cursor;
        uint32_t type = read_le32(tag);
        uint32_t size = read_le32(tag + 4u);
        uint32_t next;

        if (size < 8u || size > info_size - cursor)
            return -3;
        if (type == MB2_TAG_END) {
            if (size != 8u || cursor + size != info_size)
                return -3;
            end_seen = 1u;
            break;
        }

        if (type == MB2_TAG_MMAP) {
            if (mmap_entries || size < 16u)
                return -4;
            mmap_entry_size = read_le32(tag + 8u);
            if (read_le32(tag + 12u) != 0u ||
                mmap_entry_size < 24u ||
                (size - 16u) % mmap_entry_size != 0u)
                return -4;
            mmap_count = (size - 16u) / mmap_entry_size;
            if (mmap_count == 0u ||
                mmap_count > PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES)
                return -4;
            mmap_entries = tag + 16u;
            mmap_tag_size = size;
        } else if (type == MB2_TAG_ACPI_OLD || type == MB2_TAG_ACPI_NEW) {
            uint32_t payload_size = size - 8u;
            uint64_t payload_phys;
            if (rsdp_bytes || !add_u64(multiboot_info_phys,
                                       (uint64_t)cursor + 8u,
                                       &payload_phys) ||
                payload_phys > MB2_EARLY_PHYS_LIMIT - payload_size)
                return -5;
            if (type == MB2_TAG_ACPI_OLD) {
                if (payload_size != 20u ||
                    pros_boot_v1_validate_rsdp(tag + 8u, 20u) != 0)
                    return -5;
                rsdp_size = 20u;
            } else {
                uint32_t declared_size;
                if (payload_size < 36u || payload_size > 4096u)
                    return -5;
                declared_size = read_le32(tag + 8u + 20u);
                if (declared_size < 36u || declared_size > payload_size ||
                    declared_size > 4096u ||
                    pros_boot_v1_validate_rsdp(tag + 8u, declared_size) != 0)
                    return -5;
                rsdp_size = declared_size;
            }
            rsdp_bytes = tag + 8u;
            if (rsdp_storage && rsdp_storage_capacity < rsdp_size)
                return -5;
        } else if (type == MB2_TAG_MODULE) {
            uint32_t module_type, module_flags;
            uint32_t start, end;
            if (size < 17u ||
                module_count >= PROSENJIT_BOOT_V1_MAX_MODULES)
                return -5;
            start = read_le32(tag + 8u);
            end = read_le32(tag + 12u);
            if (start == 0u || end <= start || (uint64_t)end > physical_limit)
                return -5;
            if (module_kind(tag + 16u, size - 16u,
                            &module_type, &module_flags) != 0)
                return -5;
            if (module_type == PROSENJIT_BOOT_MODULE_INITRAMFS &&
                ++initramfs_count > 1u)
                return -5;
            modules[module_count].start = start;
            modules[module_count].length = (uint64_t)end - start;
            modules[module_count].type = module_type;
            modules[module_count].flags = module_flags;
            ++module_count;
        }

        if (cursor > UINT32_MAX - size - 7u)
            return -3;
        next = (cursor + size + 7u) & ~7u;
        if (next <= cursor || next > info_size)
            return -3;
        cursor = next;
    }
    if (!end_seen || !mmap_entries || mmap_tag_size == 0u)
        return -6;

    uint64_t info_end;
    uint64_t storage_end = storage_phys + storage_capacity;
    if (!add_u64(multiboot_info_phys, info_size, &info_end) ||
        (multiboot_info_phys < storage_end && storage_phys < info_end))
        return -7;
    for (uint32_t i = 0u; i < module_count; ++i) {
        uint64_t module_end = modules[i].start + modules[i].length;
        if (multiboot_info_phys < module_end && modules[i].start < info_end)
            return -7;
    }
    /*
     * The legacy x86 low-memory area contains the IVT, BDA, EBDA, VGA
     * aperture and firmware ROM. Some GRUB/E820 maps report portions of
     * 0..1 MiB as available; never expose that region to PMM or use it for
     * copied firmware data such as the RSDP.
     */
    if (range_append(reserved, &reserved_count,
                     PROSENJIT_BOOT_V1_MAX_MODULES + 4u,
                     0u, 0x100000u, 0u) != 0 ||
        range_append(reserved, &reserved_count,
                     PROSENJIT_BOOT_V1_MAX_MODULES + 4u,
                     kernel_start, kernel_end, 0u) != 0 ||
        range_append(reserved, &reserved_count,
                     PROSENJIT_BOOT_V1_MAX_MODULES + 4u,
                     storage_phys, storage_phys + storage_capacity, 0u) != 0)
        return -7;

    for (uint32_t i = 0u; i < module_count; ++i) {
        uint64_t end;
        if (!add_u64(modules[i].start, modules[i].length, &end) ||
            range_append(reserved, &reserved_count,
                         PROSENJIT_BOOT_V1_MAX_MODULES + 4u,
                         modules[i].start, end, 1u) != 0)
            return -7;
    }
    if (rsdp_size) {
        uint64_t rsdp_end;
        if (rsdp_storage && rsdp_storage_capacity < rsdp_size)
            return -7;
        if (range_normalize(reserved, &reserved_count) != 0 ||
            find_rsdp_storage(mmap_entries, mmap_count, mmap_entry_size,
                              reserved, reserved_count,
                              multiboot_info_phys, info_end, rsdp_size,
                              physical_limit, &rsdp_phys) != 0 ||
            !add_u64(rsdp_phys, rsdp_size, &rsdp_end))
            return -7;
        (void)rsdp_end;
    }

    if (rsdp_size) {
        uint64_t rsdp_end;
        if (!add_u64(rsdp_phys, rsdp_size, &rsdp_end) ||
            range_append(reserved, &reserved_count,
                         PROSENJIT_BOOT_V1_MAX_MODULES + 4u,
                         rsdp_phys, rsdp_end, 0u) != 0)
            return -7;
    }
    if (range_normalize(reserved, &reserved_count) != 0)
        return -8;

    zero_bytes(storage, storage_capacity);
    struct pros_boot_v1_mmap_entry *output_map =
        (struct pros_boot_v1_mmap_entry *)
            ((uint8_t *)storage + PROSENJIT_BOOT_V1_HEADER_SIZE);
    uint32_t output_count = 0u;
    uint64_t previous_end = 0u;

    for (uint32_t i = 0u; i < mmap_count; ++i) {
        const uint8_t *entry = mmap_entries + (uint64_t)i * mmap_entry_size;
        uint64_t base = read_le64(entry);
        uint64_t length = read_le64(entry + 8u);
        uint32_t type = read_le32(entry + 16u);
        uint32_t reserved_field = read_le32(entry + 20u);
        uint64_t end;
        if (reserved_field != 0u || !length ||
            !add_u64(base, length, &end) || end > physical_limit ||
            (i != 0u && base < previous_end))
            return -9;
        previous_end = end;

        if (type != MB2_MEMORY_AVAILABLE) {
            if (append_map_entry(output_map, &output_count,
                                 base, length, 2u) != 0)
                return -10;
            continue;
        }

        uint64_t position = base;
        for (uint32_t r = 0u; r < reserved_count && position < end; ++r) {
            uint64_t reserve_start = reserved[r].start;
            uint64_t reserve_end = reserved[r].end;
            if (reserve_end <= position || reserve_start >= end)
                continue;
            if (reserve_start > position) {
                uint64_t usable_end = reserve_start < end ? reserve_start : end;
                if (append_map_entry(output_map, &output_count,
                                     position, usable_end - position,
                                     PROSENJIT_BOOT_MEMORY_USABLE) != 0)
                    return -10;
                position = usable_end;
            }
            if (reserve_end > position && reserve_start < end) {
                uint64_t reserved_start = reserve_start > position
                    ? reserve_start : position;
                uint64_t reserved_end = reserve_end < end ? reserve_end : end;
                if (reserved_end > reserved_start &&
                    append_map_entry(output_map, &output_count,
                                     reserved_start,
                                     reserved_end - reserved_start, 2u) != 0)
                    return -10;
                if (reserved_end > position)
                    position = reserved_end;
            }
        }
        if (position < end &&
            append_map_entry(output_map, &output_count, position,
                             end - position,
                             PROSENJIT_BOOT_MEMORY_USABLE) != 0)
            return -10;
    }

    if (output_count == 0u)
        return -11;

    uint64_t mmap_bytes = (uint64_t)output_count *
                          sizeof(struct pros_boot_v1_mmap_entry);
    uint64_t module_bytes = (uint64_t)module_count *
                            sizeof(struct pros_boot_v1_module_entry);
    uint64_t module_offset = PROSENJIT_BOOT_V1_HEADER_SIZE + mmap_bytes;
    uint64_t total_size = module_offset + module_bytes;
    if (total_size > storage_capacity ||
        total_size > PROSENJIT_BOOT_V1_MAX_SIZE ||
        total_size > UINT32_MAX || (total_size & 7u) != 0u)
        return -12;

    struct pros_boot_v1_header *header =
        (struct pros_boot_v1_header *)storage;
    header->magic = PROSENJIT_BOOT_V1_MAGIC;
    header->version = PROSENJIT_BOOT_V1_VERSION;
    header->header_size = PROSENJIT_BOOT_V1_HEADER_SIZE;
    header->total_size = (uint32_t)total_size;
    header->flags = 0u;
    header->self_phys = storage_phys;
    header->mmap_offset = PROSENJIT_BOOT_V1_HEADER_SIZE;
    header->mmap_count = output_count;
    header->mmap_entry_size = sizeof(struct pros_boot_v1_mmap_entry);
    if (rsdp_size != 0u) {
        header->acpi_rsdp_phys = rsdp_phys;
        header->acpi_rsdp_size = rsdp_size;
    }
    if (module_count != 0u) {
        header->modules_offset = (uint32_t)module_offset;
        header->modules_count = module_count;
        header->module_entry_size = sizeof(struct pros_boot_v1_module_entry);
        struct pros_boot_v1_module_entry *output_modules =
            (struct pros_boot_v1_module_entry *)
                ((uint8_t *)storage + module_offset);
        for (uint32_t i = 0u; i < module_count; ++i)
            output_modules[i] = modules[i];
    }

    int parse_rc = pros_boot_v1_parse_with_limit(
        storage, (size_t)total_size, storage_phys, physical_limit, &parsed);
    if (parse_rc != 0)
        return -100 + parse_rc;
    /* Publish an owned exact-length copy, never a pointer into the GRUB MBI. */
    if (rsdp_size) {
        uint8_t *copy = rsdp_storage
            ? (uint8_t *)rsdp_storage : (uint8_t *)(uintptr_t)rsdp_phys;
        for (uint32_t i = 0u; i < rsdp_size; ++i)
            copy[i] = rsdp_bytes[i];
    }
    *out = parsed;
    return 0;
}
