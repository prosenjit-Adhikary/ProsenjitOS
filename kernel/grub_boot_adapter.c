#include "grub_boot_adapter.h"

#include <stdint.h>

#define MB2_BOOT_INFO_MAX_SIZE (16u * 1024u * 1024u)
#define MB2_EARLY_PHYS_LIMIT   0x40000000ULL
#define MB2_TAG_END            0u
#define MB2_TAG_MODULE         3u
#define MB2_TAG_MMAP           6u
#define MB2_TAG_FRAMEBUFFER    8u
#define MB2_MEMORY_AVAILABLE   1u
#define MB2_MEMORY_ACPI_RECLAIM 3u
#define MB2_MEMORY_ACPI_NVS     4u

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

/*
 * Firmware maps may omit holes which nevertheless contain a live object
 * already loaded by the boot chain (the kernel image, normalized handoff,
 * framebuffer aperture, or a module). Such gaps are never allocator RAM:
 * represent just those occupied gaps as RESERVED so the v1 parser can prove
 * ownership without inventing any usable memory.
 *
 * Only the original firmware-derived output entries are scanned here; the
 * reservation intervals were normalized to be disjoint before this pass.
 */
static int append_missing_reserved_map_ranges(
    struct pros_boot_v1_mmap_entry *entries, uint32_t *count,
    uint32_t firmware_count, uint64_t start, uint64_t end)
{
    uint64_t cursor = start;

    if (!entries || !count || start >= end ||
        firmware_count > *count)
        return -1;

    for (uint32_t i = 0u; i < firmware_count && cursor < end; ++i) {
        uint64_t entry_end;

        if (!add_u64(entries[i].base, entries[i].length, &entry_end))
            return -1;
        if (entry_end <= cursor)
            continue;
        if (entries[i].base >= end)
            break;

        if (entries[i].base > cursor) {
            uint64_t gap_end = entries[i].base < end
                ? entries[i].base : end;
            if (append_map_entry(entries, count, cursor,
                                 gap_end - cursor,
                                 PROSENJIT_BOOT_MEMORY_RESERVED) != 0)
                return -1;
            cursor = gap_end;
        }

        if (entry_end > cursor) {
            uint64_t overlap_end = entry_end < end ? entry_end : end;
            /* The primary split pass must already have removed every
             * usable overlap with a live reservation. Fail closed otherwise. */
            if (entries[i].type == PROSENJIT_BOOT_MEMORY_USABLE)
                return -1;
            cursor = overlap_end;
        }
    }

    if (cursor < end &&
        append_map_entry(entries, count, cursor, end - cursor,
                         PROSENJIT_BOOT_MEMORY_RESERVED) != 0)
        return -1;
    return 0;
}

static void sort_boot_map_by_base(struct pros_boot_v1_mmap_entry *entries,
                                  uint32_t count)
{
    for (uint32_t i = 1u; i < count; ++i) {
        struct pros_boot_v1_mmap_entry value = entries[i];
        uint32_t j = i;
        while (j != 0u && entries[j - 1u].base > value.base) {
            entries[j] = entries[j - 1u];
            --j;
        }
        entries[j] = value;
    }
}

int pros_grub_boot_v1_build(const void *multiboot_info,
                            size_t available_bytes,
                            uint64_t multiboot_info_phys,
                            uint64_t kernel_start,
                            uint64_t kernel_end,
                            uint64_t storage_phys,
                            void *storage,
                            size_t storage_capacity,
                            uint64_t physical_limit,
                            struct pros_boot_v1_view *out)
{
    const uint8_t *info = (const uint8_t *)multiboot_info;
    const uint8_t *mmap_entries = 0;
    uint32_t mmap_tag_size = 0u;
    uint32_t mmap_entry_size = 0u;
    uint32_t mmap_count = 0u;
    struct pros_boot_v1_module_entry modules[PROSENJIT_BOOT_V1_MAX_MODULES];
    struct reserved_range reserved[PROSENJIT_BOOT_V1_MAX_MODULES + 3u];
    uint64_t framebuffer_phys = 0u;
    uint64_t framebuffer_size = 0u;
    uint64_t framebuffer_reserved_phys = 0u;
    uint64_t framebuffer_reserved_size = 0u;
    uint32_t framebuffer_width = 0u;
    uint32_t framebuffer_height = 0u;
    uint32_t framebuffer_pitch = 0u;
    uint32_t framebuffer_format = PROSENJIT_BOOT_FRAMEBUFFER_NONE;
    uint8_t framebuffer_tag_seen = 0u;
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
        storage_capacity < PROS_GRUB_BOOT_V1_STORAGE_SIZE)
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

        if (type == MB2_TAG_FRAMEBUFFER) {
            if (framebuffer_tag_seen || size < 32u)
                return -4;
            framebuffer_tag_seen = 1u;

            /* Even unsupported modes own a physical aperture: validate and
             * reserve it so PMM can never recycle video memory as ordinary RAM. */
            {
                uint64_t minimum_pitch, framebuffer_end;
                uint32_t bpp = tag[28u];
                uint32_t type_specific = tag[29u];
                framebuffer_reserved_phys = read_le64(tag + 8u);
                framebuffer_pitch = read_le32(tag + 16u);
                framebuffer_width = read_le32(tag + 20u);
                framebuffer_height = read_le32(tag + 24u);
                minimum_pitch = ((uint64_t)framebuffer_width * bpp + 7u) / 8u;
                framebuffer_reserved_size =
                    (uint64_t)framebuffer_pitch * framebuffer_height;
                if (!framebuffer_reserved_phys || !bpp ||
                    !framebuffer_width || !framebuffer_height ||
                    framebuffer_pitch < minimum_pitch ||
                    !framebuffer_reserved_size ||
                    !add_u64(framebuffer_reserved_phys,
                             framebuffer_reserved_size, &framebuffer_end) ||
                    framebuffer_reserved_phys >= physical_limit ||
                    framebuffer_end > physical_limit)
                    return -4;

                /* Indexed palettes contain a u16 count followed by RGB triples. */
                if (type_specific == 0u) {
                    uint64_t palette_bytes;
                    uint16_t palette_colors;
                    if (size < 34u)
                        return -4;
                    palette_colors = (uint16_t)tag[32u] |
                                     ((uint16_t)tag[33u] << 8);
                    palette_bytes = (uint64_t)palette_colors * 3u;
                    if (palette_bytes > (uint64_t)size - 34u)
                        return -4;
                } else if (type_specific == 1u) {
                    if (size < 38u)
                        return -4;
                    if (bpp == 32u) {
                        if (tag[32u] == 16u && tag[33u] == 8u &&
                            tag[34u] == 8u && tag[35u] == 8u &&
                            tag[36u] == 0u && tag[37u] == 8u) {
                            framebuffer_format =
                                PROSENJIT_BOOT_FRAMEBUFFER_BGRX8888;
                        } else if (tag[32u] == 0u && tag[33u] == 8u &&
                                   tag[34u] == 8u && tag[35u] == 8u &&
                                   tag[36u] == 16u && tag[37u] == 8u) {
                            framebuffer_format =
                                PROSENJIT_BOOT_FRAMEBUFFER_RGBX8888;
                        }
                    }
                }

                if (framebuffer_format != PROSENJIT_BOOT_FRAMEBUFFER_NONE) {
                    framebuffer_phys = framebuffer_reserved_phys;
                    framebuffer_size = framebuffer_reserved_size;
                }
            }
        } else if (type == MB2_TAG_MMAP) {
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

    if (range_append(reserved, &reserved_count,
                     PROSENJIT_BOOT_V1_MAX_MODULES + 3u,
                     kernel_start, kernel_end, 0u) != 0 ||
        range_append(reserved, &reserved_count,
                     PROSENJIT_BOOT_V1_MAX_MODULES + 3u,
                     storage_phys, storage_phys + storage_capacity, 0u) != 0)
        return -7;

    if (framebuffer_reserved_size != 0u) {
        uint64_t framebuffer_end =
            framebuffer_reserved_phys + framebuffer_reserved_size;
        if ((framebuffer_reserved_phys < info_end &&
             multiboot_info_phys < framebuffer_end) ||
            (framebuffer_reserved_phys < kernel_end &&
             kernel_start < framebuffer_end) ||
            (framebuffer_reserved_phys < storage_end &&
             storage_phys < framebuffer_end))
            return -7;
        for (uint32_t i = 0u; i < module_count; ++i) {
            uint64_t module_end = modules[i].start + modules[i].length;
            if (framebuffer_reserved_phys < module_end &&
                modules[i].start < framebuffer_end)
                return -7;
        }
        if (range_append(reserved, &reserved_count,
                         PROSENJIT_BOOT_V1_MAX_MODULES + 3u,
                         framebuffer_reserved_phys, framebuffer_end, 0u) != 0)
            return -7;
    }

    for (uint32_t i = 0u; i < module_count; ++i) {
        uint64_t end;
        if (!add_u64(modules[i].start, modules[i].length, &end) ||
            range_append(reserved, &reserved_count,
                         PROSENJIT_BOOT_V1_MAX_MODULES + 3u,
                         modules[i].start, end, 1u) != 0)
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
        if (reserved_field != 0u)
            return -90;
        /* Empty E820/Multiboot2 ranges describe no physical memory. Some
         * firmware/GRUB combinations expose them; ignore them rather than
         * rejecting an otherwise valid map. Validate reserved bits first. */
        if (!length)
            continue;
        if (!add_u64(base, length, &end))
            return -92;
        if (end > physical_limit)
            return -93;
        if (i != 0u && base < previous_end)
            return -94;
        previous_end = end;

        uint32_t output_type;
        if (type == MB2_MEMORY_AVAILABLE) {
            output_type = PROSENJIT_BOOT_MEMORY_USABLE;
        } else if (type == MB2_MEMORY_ACPI_RECLAIM) {
            output_type = PROSENJIT_BOOT_MEMORY_ACPI_RECLAIM;
        } else if (type == MB2_MEMORY_ACPI_NVS) {
            output_type = PROSENJIT_BOOT_MEMORY_ACPI_NVS;
        } else {
            if (append_map_entry(output_map, &output_count,
                                 base, length, 2u) != 0)
                return -10;
            continue;
        }

        /* Preserve ACPI reclaim/NVS classifications, but split any loader,
         * kernel, module, or other explicitly reserved overlap back to type 2. */
        uint64_t position = base;
        for (uint32_t r = 0u; r < reserved_count && position < end; ++r) {
            uint64_t reserve_start = reserved[r].start;
            uint64_t reserve_end = reserved[r].end;
            if (reserve_end <= position || reserve_start >= end)
                continue;
            if (reserve_start > position) {
                uint64_t permitted_end = reserve_start < end ? reserve_start : end;
                if (append_map_entry(output_map, &output_count,
                                     position, permitted_end - position,
                                     output_type) != 0)
                    return -10;
                position = permitted_end;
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
                             end - position, output_type) != 0)
            return -10;
    }

    if (output_count == 0u)
        return -11;

    /*
     * The raw firmware map is authoritative for usable RAM, but it need not
     * describe every gap occupied by an already-loaded object. Add only those
     * uncovered reservation fragments, then restore canonical base ordering.
     * This is especially important when GRUB's map has holes across the
     * kernel image: its in-kernel handoff buffer must still be explicitly
     * classified RESERVED rather than rejected or exposed to PMM.
     */
    {
        uint32_t firmware_map_count = output_count;
        for (uint32_t r = 0u; r < reserved_count; ++r) {
            if (append_missing_reserved_map_ranges(
                    output_map, &output_count, firmware_map_count,
                    reserved[r].start, reserved[r].end) != 0)
                return -10;
        }
        sort_boot_map_by_base(output_map, output_count);
    }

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
    header->framebuffer_phys = framebuffer_phys;
    header->framebuffer_size = framebuffer_size;
    header->framebuffer_width =
        framebuffer_format != PROSENJIT_BOOT_FRAMEBUFFER_NONE
            ? framebuffer_width : 0u;
    header->framebuffer_height =
        framebuffer_format != PROSENJIT_BOOT_FRAMEBUFFER_NONE
            ? framebuffer_height : 0u;
    header->framebuffer_pitch =
        framebuffer_format != PROSENJIT_BOOT_FRAMEBUFFER_NONE
            ? framebuffer_pitch : 0u;
    header->framebuffer_format = framebuffer_format;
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

    {
        int parser_rc = pros_boot_v1_parse_with_limit(
            storage, (size_t)total_size, storage_phys, physical_limit, &parsed);
        if (parser_rc != 0)
            return -100 + parser_rc;
    }
    *out = parsed;
    return 0;
}
