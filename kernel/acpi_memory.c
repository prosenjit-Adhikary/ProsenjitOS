#include "acpi_memory.h"
#include "memory.h"

static int acpi_memory_type_allowed(uint32_t type)
{
    return type == PROSENJIT_BOOT_MEMORY_USABLE ||
           type == PROSENJIT_BOOT_MEMORY_ACPI_RECLAIM ||
           type == PROSENJIT_BOOT_MEMORY_ACPI_NVS;
}

static int append_allowed_range(struct pros_acpi_memory_map *map,
                                uint32_t *count,
                                uint64_t base, uint64_t length)
{
    uint64_t end;
    if (!length || length > UINT64_MAX - base)
        return PROS_ACPI_MEMORY_EFORMAT;
    end = base + length;

    if (*count != 0u) {
        struct pros_acpi_memory_range *previous =
            &map->ranges[*count - 1u];
        uint64_t previous_end;
        if (!previous->length ||
            previous->length > UINT64_MAX - previous->base)
            return PROS_ACPI_MEMORY_EFORMAT;
        previous_end = previous->base + previous->length;
        if (base < previous_end)
            return PROS_ACPI_MEMORY_EFORMAT;
        if (base == previous_end) {
            previous->length = end - previous->base;
            return PROS_ACPI_MEMORY_OK;
        }
    }

    if (*count >= PROS_ACPI_MEMORY_MAX_RANGES)
        return PROS_ACPI_MEMORY_ENOSPC;
    map->ranges[*count].base = base;
    map->ranges[*count].length = length;
    ++*count;
    return PROS_ACPI_MEMORY_OK;
}

int pros_acpi_memory_map_from_boot_v1(
    const struct pros_boot_v1_view *view,
    struct pros_acpi_memory_map *out)
{
    uint32_t count = 0u;
    uint64_t previous_end = 0u;

    if (!view || !view->header || !view->mmap || !out ||
        view->header->mmap_count == 0u ||
        view->header->mmap_count > PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES ||
        view->header->modules_count > PROSENJIT_BOOT_V1_MAX_MODULES ||
        (view->header->modules_count != 0u && !view->modules))
        return PROS_ACPI_MEMORY_EINVAL;

    out->count = 0u;
    for (uint32_t i = 0u; i < view->header->mmap_count; ++i) {
        const struct pros_boot_v1_mmap_entry *entry = &view->mmap[i];
        uint64_t end;
        if (!entry->length || entry->attributes != 0u ||
            entry->length > UINT64_MAX - entry->base)
            return PROS_ACPI_MEMORY_EFORMAT;
        end = entry->base + entry->length;
        if (i != 0u && entry->base < previous_end)
            return PROS_ACPI_MEMORY_EFORMAT;
        previous_end = end;

        if (acpi_memory_type_allowed(entry->type)) {
            int rc = append_allowed_range(out, &count,
                                          entry->base, entry->length);
            if (rc != PROS_ACPI_MEMORY_OK)
                return rc;
        }
    }

    if (count == 0u)
        return PROS_ACPI_MEMORY_ENOTFOUND;
    out->count = count;
    return PROS_ACPI_MEMORY_OK;
}

int pros_acpi_memory_range_allowed(const struct pros_acpi_memory_map *map,
                                   uint64_t physical, uint64_t length)
{
    uint64_t end, page_start, page_end;

    if (!map || map->count == 0u ||
        map->count > PROS_ACPI_MEMORY_MAX_RANGES ||
        length == 0u || length > UINT64_MAX - physical)
        return 0;
    end = physical + length;
    if (end > UINT64_MAX - (PROSENJIT_PAGE_SIZE - 1u))
        return 0;

    page_start = physical & ~(PROSENJIT_PAGE_SIZE - 1u);
    page_end = (end + PROSENJIT_PAGE_SIZE - 1u) &
               ~(PROSENJIT_PAGE_SIZE - 1u);
    if (page_end <= page_start)
        return 0;

    for (uint32_t i = 0u; i < map->count; ++i) {
        const struct pros_acpi_memory_range *range = &map->ranges[i];
        uint64_t range_end;
        if (!range->length || range->length > UINT64_MAX - range->base)
            return 0;
        range_end = range->base + range->length;
        if (page_start >= range->base && page_end <= range_end)
            return 1;
    }
    return 0;
}

int pros_acpi_memory_range_disjoint_from_allowed(
    const struct pros_acpi_memory_map *map,
    uint64_t physical, uint64_t length)
{
    uint64_t end;
    uint64_t previous_end = 0u;

    if (!map || map->count == 0u ||
        map->count > PROS_ACPI_MEMORY_MAX_RANGES ||
        length == 0u || length > UINT64_MAX - physical)
        return PROS_ACPI_MEMORY_EINVAL;
    end = physical + length;

    for (uint32_t i = 0u; i < map->count; ++i) {
        const struct pros_acpi_memory_range *range = &map->ranges[i];
        uint64_t range_end;
        if (range->length == 0u ||
            range->length > UINT64_MAX - range->base)
            return PROS_ACPI_MEMORY_EFORMAT;
        range_end = range->base + range->length;
        if (i != 0u && range->base < previous_end)
            return PROS_ACPI_MEMORY_EFORMAT;
        previous_end = range_end;
        if (physical < range_end && range->base < end)
            return PROS_ACPI_MEMORY_EFORMAT;
    }
    return PROS_ACPI_MEMORY_OK;
}
