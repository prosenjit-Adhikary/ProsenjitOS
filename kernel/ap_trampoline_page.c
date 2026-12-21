#include "ap_trampoline_page.h"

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
