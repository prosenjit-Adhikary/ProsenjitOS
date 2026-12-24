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

static int boot_objects_overlap_reserved_tail(
    const struct pros_boot_v1_view *view,
    uint64_t base, uint64_t length)
{
    uint64_t end;
    if (!length || length > UINT64_MAX - base)
        return 1;
    end = base + length;

    /* The parsed Boot v1 allocation, including its opaque device bytes,
     * is bootloader-owned and must never be admitted as firmware table RAM. */
    if (!view->header->total_size ||
        view->header->total_size > UINT64_MAX - view->header->self_phys)
        return 1;
    {
        uint64_t boot_end = view->header->self_phys +
                            view->header->total_size;
        if (base < boot_end && view->header->self_phys < end)
            return 1;
    }

    if (view->header->modules_count != 0u) {
        if (!view->modules)
            return 1;
        for (uint32_t i = 0u; i < view->header->modules_count; ++i) {
            const struct pros_boot_v1_module_entry *module =
                &view->modules[i];
            uint64_t module_end;
            if (!module->length ||
                module->length > UINT64_MAX - module->start)
                return 1;
            module_end = module->start + module->length;
            if (base < module_end && module->start < end)
                return 1;
        }
    }

    if (view->header->framebuffer_size != 0u) {
        uint64_t framebuffer_end;
        if (view->header->framebuffer_size >
            UINT64_MAX - view->header->framebuffer_phys)
            return 1;
        framebuffer_end = view->header->framebuffer_phys +
                          view->header->framebuffer_size;
        if (base < framebuffer_end &&
            view->header->framebuffer_phys < end)
            return 1;
    }
    return 0;
}

/*
 * SeaBIOS malloc_high can carve a small firmware table pool from the highest
 * usable low-4-GiB E820 RAM extent and publish that tail as E820_RESERVED.
 * Do not treat reserved memory generally as RAM. Derive one special candidate
 * only when a small page-aligned type-2 range starts exactly at the end of
 * the largest usable range below 4 GiB, that preceding range is large, and
 * no boot module/framebuffer owns any part of the candidate. The caller must
 * still reach it through the validated RSDP/root-table chain and map it
 * read-only, NX, and uncached. The candidate is never admitted to the PMM.
 */
static void derive_firmware_table_tail(
    const struct pros_boot_v1_view *view,
    struct pros_acpi_memory_map *out)
{
    uint64_t highest_usable_end = 0u;
    uint64_t highest_usable_length = 0u;
    uint32_t highest_usable_index = UINT32_MAX;

    out->firmware_table_tail_valid = 0u;
    out->firmware_table_tail.base = 0u;
    out->firmware_table_tail.length = 0u;

    for (uint32_t i = 0u; i < view->header->mmap_count; ++i) {
        const struct pros_boot_v1_mmap_entry *entry = &view->mmap[i];
        uint64_t end;
        if (entry->type != PROSENJIT_BOOT_MEMORY_USABLE ||
            !entry->length || entry->length > UINT64_MAX - entry->base)
            continue;
        end = entry->base + entry->length;
        if (end > PROS_ACPI_MEMORY_FIRMWARE_TAIL_LIMIT)
            continue;
        if (end > highest_usable_end) {
            highest_usable_end = end;
            highest_usable_length = entry->length;
            highest_usable_index = i;
        }
    }

    if (highest_usable_index == UINT32_MAX ||
        highest_usable_index + 1u >= view->header->mmap_count ||
        highest_usable_length <
            PROS_ACPI_MEMORY_FIRMWARE_TAIL_MIN_USABLE)
        return;

    {
        const struct pros_boot_v1_mmap_entry *usable =
            &view->mmap[highest_usable_index];
        const struct pros_boot_v1_mmap_entry *tail =
            &view->mmap[highest_usable_index + 1u];
        uint64_t tail_end;
        if (tail->type != PROSENJIT_BOOT_MEMORY_RESERVED ||
            tail->base != highest_usable_end ||
            !tail->length ||
            tail->length > PROS_ACPI_MEMORY_FIRMWARE_TAIL_MAX_BYTES ||
            (tail->base & (PROSENJIT_PAGE_SIZE - 1u)) != 0u ||
            (tail->length & (PROSENJIT_PAGE_SIZE - 1u)) != 0u ||
            tail->length > UINT64_MAX - tail->base)
            return;
        tail_end = tail->base + tail->length;
        if (tail_end > PROS_ACPI_MEMORY_FIRMWARE_TAIL_LIMIT ||
            usable->base > UINT64_MAX - usable->length ||
            usable->base + usable->length != tail->base ||
            boot_objects_overlap_reserved_tail(view, tail->base,
                                               tail->length))
            return;

        out->firmware_table_tail.base = tail->base;
        out->firmware_table_tail.length = tail->length;
        out->firmware_table_tail_valid = 1u;
    }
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
    out->firmware_table_tail_valid = 0u;
    out->firmware_table_tail.base = 0u;
    out->firmware_table_tail.length = 0u;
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
    derive_firmware_table_tail(view, out);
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

int pros_acpi_memory_firmware_tail_range_allowed(
    const struct pros_acpi_memory_map *map,
    uint64_t physical, uint64_t length)
{
    uint64_t end, page_start, page_end, tail_end;

    if (!map || map->firmware_table_tail_valid != 1u ||
        map->firmware_table_tail.length == 0u ||
        map->firmware_table_tail.length >
            PROS_ACPI_MEMORY_FIRMWARE_TAIL_MAX_BYTES ||
        map->firmware_table_tail.base >=
            PROS_ACPI_MEMORY_FIRMWARE_TAIL_LIMIT ||
        map->firmware_table_tail.length >
            PROS_ACPI_MEMORY_FIRMWARE_TAIL_LIMIT -
                map->firmware_table_tail.base ||
        (map->firmware_table_tail.base &
         (PROSENJIT_PAGE_SIZE - 1u)) != 0u ||
        (map->firmware_table_tail.length &
         (PROSENJIT_PAGE_SIZE - 1u)) != 0u ||
        map->firmware_table_tail.length >
            UINT64_MAX - map->firmware_table_tail.base ||
        length == 0u || length > UINT64_MAX - physical)
        return 0;

    end = physical + length;
    if (end > UINT64_MAX - (PROSENJIT_PAGE_SIZE - 1u))
        return 0;
    page_start = physical & ~(PROSENJIT_PAGE_SIZE - 1u);
    page_end = (end + PROSENJIT_PAGE_SIZE - 1u) &
               ~(PROSENJIT_PAGE_SIZE - 1u);
    tail_end = map->firmware_table_tail.base +
               map->firmware_table_tail.length;

    return page_end > page_start &&
           page_start >= map->firmware_table_tail.base &&
           page_end <= tail_end;
}
