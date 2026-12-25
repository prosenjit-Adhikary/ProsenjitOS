#include "ap_trampoline_page.h"
#include "abi/boot.h"

#include <stddef.h>
#include <stdint.h>

#define PROS_AP_CONVENTIONAL_LIMIT 0xA0000ULL

int pros_ap_conventional_end_from_bda(uint16_t ebda_segment,
                                          uint16_t conventional_kilobytes,
                                          uint64_t *end_out)
{
    uint64_t ebda_base;
    uint64_t conventional_end;

    if (!end_out || ebda_segment < 0x8000u || ebda_segment >= 0xA000u ||
        conventional_kilobytes < 128u || conventional_kilobytes > 640u)
        return -1;

    ebda_base = (uint64_t)ebda_segment << 4;
    conventional_end = (uint64_t)conventional_kilobytes * 1024u;
    if (ebda_base < 0x80000ULL || ebda_base >= PROS_AP_CONVENTIONAL_LIMIT ||
        conventional_end < 0x20000ULL ||
        conventional_end > PROS_AP_CONVENTIONAL_LIMIT)
        return -1;

    if (ebda_base < conventional_end)
        conventional_end = ebda_base;
    *end_out = conventional_end;
    return 0;
}

static int range_end(uint64_t base, uint64_t length, uint64_t *end)
{
    if (length == 0u || length > UINT64_MAX - base)
        return 0;
    *end = base + length;
    return 1;
}

static int overlaps(uint64_t a_base, uint64_t a_end,
                    uint64_t b_base, uint64_t b_end)
{
    return a_base < b_end && b_base < a_end;
}

static int map_valid(const struct pros_ap_memory_range *map,
                     uint32_t map_count)
{
    uint64_t previous_end = 0u;

    if (!map || map_count == 0u ||
        map_count > PROS_AP_TRAMPOLINE_MAX_MAP_ENTRIES)
        return 0;

    for (uint32_t i = 0u; i < map_count; ++i) {
        uint64_t end;
        if (!range_end(map[i].base, map[i].length, &end))
            return 0;
        if (i != 0u && map[i].base < previous_end)
            return 0;
        previous_end = end;
    }
    return 1;
}

static int reserved_valid(const struct pros_ap_reserved_range *reserved,
                          uint32_t reserved_count)
{
    if (reserved_count > PROS_AP_TRAMPOLINE_MAX_RESERVED_RANGES ||
        (reserved_count != 0u && !reserved))
        return 0;

    for (uint32_t i = 0u; i < reserved_count; ++i) {
        uint64_t end;
        if (!range_end(reserved[i].base, reserved[i].length, &end))
            return 0;
    }
    return 1;
}

static int page_is_usable(const struct pros_ap_memory_range *map,
                          uint32_t map_count,
                          uint64_t page, uint64_t page_end)
{
    for (uint32_t i = 0u; i < map_count; ++i) {
        uint64_t entry_end = map[i].base + map[i].length;
        if (map[i].base > page)
            return 0;
        if (map[i].base <= page && entry_end >= page_end)
            return map[i].type == PROS_AP_MEMORY_USABLE;
    }
    return 0;
}

static int page_is_unreserved(
    const struct pros_ap_reserved_range *reserved,
    uint32_t reserved_count, uint64_t page, uint64_t page_end)
{
    for (uint32_t i = 0u; i < reserved_count; ++i) {
        uint64_t reserved_end = reserved[i].base + reserved[i].length;
        if (overlaps(page, page_end, reserved[i].base, reserved_end))
            return 0;
    }
    return 1;
}

int pros_ap_trampoline_page_select(
    const struct pros_ap_memory_range *map, uint32_t map_count,
    const struct pros_ap_reserved_range *reserved, uint32_t reserved_count,
    uint64_t conventional_start, uint64_t conventional_end,
    uint64_t *page_out)
{
    uint64_t candidate;

    if (!page_out || !map_valid(map, map_count) ||
        !reserved_valid(reserved, reserved_count) ||
        conventional_start < 0x1000ULL ||
        conventional_start >= conventional_end ||
        conventional_end > PROS_AP_CONVENTIONAL_LIMIT)
        return -1;

    if (conventional_start > UINT64_MAX -
            (PROS_AP_TRAMPOLINE_PAGE_SIZE - 1u))
        return -1;
    candidate = (conventional_start +
                 (PROS_AP_TRAMPOLINE_PAGE_SIZE - 1u)) &
                ~(PROS_AP_TRAMPOLINE_PAGE_SIZE - 1u);

    while (candidate < conventional_end &&
           PROS_AP_TRAMPOLINE_PAGE_SIZE <= conventional_end - candidate) {
        const uint64_t candidate_end =
            candidate + PROS_AP_TRAMPOLINE_PAGE_SIZE;
        if (page_is_usable(map, map_count, candidate, candidate_end) &&
            page_is_unreserved(reserved, reserved_count,
                               candidate, candidate_end)) {
            *page_out = candidate;
            return 0;
        }
        if (candidate > UINT64_MAX - PROS_AP_TRAMPOLINE_PAGE_SIZE)
            return -1;
        candidate += PROS_AP_TRAMPOLINE_PAGE_SIZE;
    }

    return -2;
}


/* Boot adapters run during BSP-only early boot; static scratch avoids placing
 * a 4096-entry firmware map on the small bootstrap stack. */
static struct pros_ap_memory_range adapter_map[PROS_AP_TRAMPOLINE_MAX_MAP_ENTRIES];
static struct pros_ap_reserved_range adapter_reserved[
    PROS_AP_TRAMPOLINE_MAX_RESERVED_RANGES];

static int adapter_add_reserved(uint32_t *count, uint64_t base, uint64_t length)
{
    uint64_t end;
    if (!length || !range_end(base, length, &end) ||
        *count >= PROS_AP_TRAMPOLINE_MAX_RESERVED_RANGES)
        return 0;
    adapter_reserved[*count].base = base;
    adapter_reserved[*count].length = length;
    ++*count;
    return 1;
}

static int adapter_add_common_reserved(uint32_t *count,
                                       uint64_t kernel_base,
                                       uint64_t kernel_length)
{
    /* E820 scratch, Boot v1 handoff slot, bootstrap stack, stage 2, and
     * BIOS disk bounce buffer. The scan also starts after the bounce buffer. */
    if (!adapter_add_reserved(count, 0x5000u, 0x400u) ||
        !adapter_add_reserved(count, 0x6000u, 0x1000u) ||
        !adapter_add_reserved(count, 0x7C00u, 0x2000u) ||
        !adapter_add_reserved(count, 0x8000u, 0x3000u) ||
        !adapter_add_reserved(count, 0x10000u, 0x8000u))
        return 0;
    if (kernel_length &&
        !adapter_add_reserved(count, kernel_base, kernel_length))
        return 0;
    return 1;
}

static int adapter_select(uint32_t map_count, uint32_t reserved_count,
                          uint16_t ebda_segment,
                          uint16_t conventional_kilobytes,
                          uint64_t *page_out)
{
    uint64_t conventional_end;
    if (pros_ap_conventional_end_from_bda(ebda_segment,
                                          conventional_kilobytes,
                                          &conventional_end) != 0)
        return -1;
    return pros_ap_trampoline_page_select(
        adapter_map, map_count, adapter_reserved, reserved_count,
        0x18000u, conventional_end, page_out);
}

int pros_ap_trampoline_page_select_boot_v1(
    const struct pros_boot_v1_view *view,
    uint64_t kernel_base, uint64_t kernel_length,
    uint16_t ebda_segment, uint16_t conventional_kilobytes,
    uint64_t *page_out)
{
    uint32_t reserved_count = 0u;
    uint32_t map_count;

    if (!view || !view->header || !view->mmap || !page_out ||
        view->header->modules_count > PROSENJIT_BOOT_V1_MAX_MODULES ||
        (view->header->modules_count != 0u && !view->modules))
        return -1;
    map_count = view->header->mmap_count;
    if (map_count == 0u || map_count > PROS_AP_TRAMPOLINE_MAX_MAP_ENTRIES ||
        view->header->mmap_entry_size !=
            sizeof(struct pros_boot_v1_mmap_entry) ||
        view->header->total_size < PROSENJIT_BOOT_V1_HEADER_SIZE ||
        !adapter_add_common_reserved(&reserved_count, kernel_base,
                                     kernel_length) ||
        !adapter_add_reserved(&reserved_count, view->header->self_phys,
                              view->header->total_size))
        return -1;

    for (uint32_t i = 0u; i < map_count; ++i) {
        uint64_t end;
        if (!view->mmap[i].length ||
            !range_end(view->mmap[i].base, view->mmap[i].length, &end) ||
            view->mmap[i].attributes != 0u)
            return -1;
        adapter_map[i].base = view->mmap[i].base;
        adapter_map[i].length = view->mmap[i].length;
        adapter_map[i].type =
            view->mmap[i].type == PROSENJIT_BOOT_MEMORY_USABLE
                ? PROS_AP_MEMORY_USABLE : 2u;
    }

    for (uint32_t i = 0u; i < view->header->modules_count; ++i) {
        if (!adapter_add_reserved(&reserved_count, view->modules[i].start,
                                  view->modules[i].length))
            return -1;
    }
    if (view->header->acpi_rsdp_size &&
        !adapter_add_reserved(&reserved_count, view->header->acpi_rsdp_phys,
                              view->header->acpi_rsdp_size))
        return -1;
    if (view->header->framebuffer_size &&
        !adapter_add_reserved(&reserved_count, view->header->framebuffer_phys,
                              view->header->framebuffer_size))
        return -1;

    return adapter_select(map_count, reserved_count, ebda_segment,
                          conventional_kilobytes, page_out);
}

#define ADAPTER_MB2_TAG_END 0u
#define ADAPTER_MB2_TAG_MODULE 3u
#define ADAPTER_MB2_TAG_MMAP 6u
#define ADAPTER_MB2_TAG_FRAMEBUFFER 8u
#define ADAPTER_MB2_MAX_INFO_SIZE (16u * 1024u * 1024u)
#define ADAPTER_MB2_MAX_TAGS 4096u

static uint32_t adapter_read_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t adapter_read_u64(const uint8_t *p)
{
    return (uint64_t)adapter_read_u32(p) |
           ((uint64_t)adapter_read_u32(p + 4u) << 32);
}

int pros_ap_trampoline_page_select_multiboot2(
    const void *info, uint64_t available_bytes,
    uint64_t kernel_base, uint64_t kernel_length,
    uint16_t ebda_segment, uint16_t conventional_kilobytes,
    uint64_t *page_out)
{
    const uint8_t *bytes = (const uint8_t *)info;
    uint32_t total_size, offset = 8u, tags = 0u;
    uint32_t map_count = 0u, reserved_count = 0u;
    uint8_t seen_map = 0u, seen_end = 0u;

    if (!bytes || !page_out || available_bytes < 16u ||
        available_bytes > ADAPTER_MB2_MAX_INFO_SIZE)
        return -1;
    total_size = adapter_read_u32(bytes);
    if (adapter_read_u32(bytes + 4u) != 0u ||
        total_size < 16u || total_size > available_bytes ||
        total_size > ADAPTER_MB2_MAX_INFO_SIZE ||
        !adapter_add_common_reserved(&reserved_count, kernel_base,
                                     kernel_length) ||
        !adapter_add_reserved(&reserved_count, (uint64_t)(uintptr_t)info,
                              total_size))
        return -1;

    while (offset < total_size) {
        uint32_t type, size, aligned_size;
        const uint8_t *tag;
        if (total_size - offset < 8u || ++tags > ADAPTER_MB2_MAX_TAGS)
            return -1;
        tag = bytes + offset;
        type = adapter_read_u32(tag);
        size = adapter_read_u32(tag + 4u);
        if (size < 8u || size > total_size - offset)
            return -1;
        if (type == ADAPTER_MB2_TAG_END) {
            if (size != 8u || offset + size != total_size)
                return -1;
            offset += size;
            seen_end = 1u;
            break;
        }

        if (type == ADAPTER_MB2_TAG_MMAP) {
            uint32_t entry_size, entry_version;
            uint64_t entries_bytes;
            if (seen_map || size < 16u)
                return -1;
            entry_size = adapter_read_u32(tag + 8u);
            entry_version = adapter_read_u32(tag + 12u);
            if (entry_size < 24u || entry_version != 0u ||
                (size - 16u) % entry_size != 0u)
                return -1;
            entries_bytes = size - 16u;
            if (entries_bytes / entry_size == 0u ||
                entries_bytes / entry_size >
                    PROS_AP_TRAMPOLINE_MAX_MAP_ENTRIES)
                return -1;
            map_count = (uint32_t)(entries_bytes / entry_size);
            for (uint32_t i = 0u; i < map_count; ++i) {
                const uint8_t *entry =
                    tag + 16u + (uint64_t)i * entry_size;
                adapter_map[i].base = adapter_read_u64(entry);
                adapter_map[i].length = adapter_read_u64(entry + 8u);
                adapter_map[i].type = adapter_read_u32(entry + 16u) == 1u
                    ? PROS_AP_MEMORY_USABLE : 2u;
                if (adapter_read_u32(entry + 20u) != 0u)
                    return -1;
            }
            seen_map = 1u;
        } else if (type == ADAPTER_MB2_TAG_MODULE) {
            uint32_t start, end;
            if (size < 17u || tag[size - 1u] != 0u)
                return -1;
            start = adapter_read_u32(tag + 8u);
            end = adapter_read_u32(tag + 12u);
            if (end <= start ||
                !adapter_add_reserved(&reserved_count, start,
                                      (uint64_t)end - start))
                return -1;
        } else if (type == ADAPTER_MB2_TAG_FRAMEBUFFER) {
            uint64_t address, length;
            uint32_t pitch, height;
            if (size != 32u || tag[30] != 0u || tag[31] != 0u)
                return -1;
            address = adapter_read_u64(tag + 8u);
            pitch = adapter_read_u32(tag + 16u);
            height = adapter_read_u32(tag + 24u);
            if (!pitch || !height)
                return -1;
            length = (uint64_t)pitch * height;
            if (!adapter_add_reserved(&reserved_count, address, length))
                return -1;
        }

        if (size > UINT32_MAX - 7u)
            return -1;
        aligned_size = (size + 7u) & ~7u;
        if (aligned_size > total_size - offset)
            return -1;
        offset += aligned_size;
    }

    if (!seen_end || offset != total_size || !seen_map)
        return -1;
    return adapter_select(map_count, reserved_count, ebda_segment,
                          conventional_kilobytes, page_out);
}
