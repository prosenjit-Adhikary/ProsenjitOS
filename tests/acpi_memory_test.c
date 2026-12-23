#include "acpi_memory.h"

#include <stdio.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; \
} } while (0)

int main(void)
{
    static struct pros_acpi_memory_map map;
    struct pros_boot_v1_header header = {0};
    struct pros_boot_v1_mmap_entry entries[5] = {
        {0x1000u, 0x2000u, PROSENJIT_BOOT_MEMORY_USABLE, 0u},
        {0x3000u, 0x1000u, PROSENJIT_BOOT_MEMORY_ACPI_RECLAIM, 0u},
        {0x4000u, 0x1000u, PROSENJIT_BOOT_MEMORY_ACPI_NVS, 0u},
        {0x5000u, 0x1000u, 2u, 0u},
        {0x6000u, 0x2000u, PROSENJIT_BOOT_MEMORY_USABLE, 0u}
    };
    struct pros_boot_v1_view view = {0};

    header.mmap_count = 5u;
    view.header = &header;
    view.mmap = entries;

    map.count = 3u;
    CHECK(pros_acpi_memory_map_from_boot_v1(0, &map) ==
          PROS_ACPI_MEMORY_EINVAL);
    CHECK(map.count == 0u);

    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_OK);
    CHECK(map.count == 2u);
    CHECK(map.ranges[0].base == 0x1000u &&
          map.ranges[0].length == 0x4000u);
    CHECK(map.ranges[1].base == 0x6000u &&
          map.ranges[1].length == 0x2000u);

    /* A table may span adjacent usable, ACPI reclaim, and ACPI NVS regions. */
    CHECK(pros_acpi_memory_range_allowed(&map, 0x1800u, 0x100u));
    CHECK(pros_acpi_memory_range_allowed(&map, 0x2F00u, 0x200u));
    CHECK(pros_acpi_memory_range_allowed(&map, 0x3F00u, 0x200u));
    CHECK(pros_acpi_memory_range_allowed(&map, 0x6000u, 0x100u));

    /* Page rounding must not expose reserved/MMIO bytes adjacent to a table. */
    CHECK(!pros_acpi_memory_range_allowed(&map, 0x4F00u, 0x200u));
    CHECK(!pros_acpi_memory_range_allowed(&map, 0x5100u, 0x100u));
    CHECK(!pros_acpi_memory_range_allowed(&map, UINT64_MAX - 3u, 8u));

    /* An unaligned firmware range cannot authorize a page containing reserved bytes. */
    entries[0].base = 0x1100u;
    entries[0].length = 0x1F00u;
    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_OK);
    CHECK(!pros_acpi_memory_range_allowed(&map, 0x1100u, 0x100u));

    /* Overlap, overflow, and nonzero attributes fail closed. */
    entries[1].base = 0x2000u;
    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_EFORMAT);
    entries[1].base = 0x3000u;
    entries[0].base = UINT64_MAX - 0x7FFu;
    entries[0].length = 0x1000u;
    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_EFORMAT);
    entries[0].base = 0x1000u;
    entries[0].length = 0x2000u;
    entries[0].attributes = 1u;
    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_EFORMAT);

    entries[0].attributes = 0u;
    entries[0].type = 2u;
    entries[1].type = 2u;
    entries[2].type = 2u;
    entries[3].type = 2u;
    entries[4].type = 2u;
    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_ENOTFOUND);

    puts("ProsenjitOS: ACPI firmware memory-map admission tests passed");
    return 0;
}
