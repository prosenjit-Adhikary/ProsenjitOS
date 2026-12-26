#include "acpi_memory.h"
#include "memory.h"

#include <stdio.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; \
} } while (0)

static int test_reserved_memory_is_never_admitted(void)
{
    struct pros_acpi_memory_map map = {0};
    struct pros_boot_v1_header header = {0};
    struct pros_boot_v1_mmap_entry entries[2] = {
        {0x0A2813Cu, 0x5F5B6EC4u, PROSENJIT_BOOT_MEMORY_USABLE, 0u},
        {0x5FFDF000u, 0x21000u, PROSENJIT_BOOT_MEMORY_RESERVED, 0u}
    };
    struct pros_boot_v1_view view = {0};

    header.self_phys = 0x6000u;
    header.total_size = 128u;
    header.mmap_count = 2u;
    view.header = &header;
    view.mmap = entries;

    /* Adjacency, large preceding RAM, page alignment, and small size do not
       establish the provenance of a type-2 range. It must remain denied. */
    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_OK);
    CHECK(map.count == 1u);
    CHECK(pros_acpi_memory_range_allowed(&map, 0x5FFE233Bu, 0x24u) == 0);
    CHECK(pros_acpi_memory_range_allowed(&map, 0x5FFDF000u, 0x100u) == 0);

    /* Vary geometry adversarially: none of these reserved ranges becomes RAM. */
    entries[1].base += PROSENJIT_PAGE_SIZE;
    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_OK);
    CHECK(pros_acpi_memory_range_allowed(&map, entries[1].base, 0x100u) == 0);

    entries[1].base = 0x5FFDF000u;
    entries[1].length = 0x1000u;
    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_OK);
    CHECK(pros_acpi_memory_range_allowed(&map, entries[1].base, 0x100u) == 0);

    entries[1].length = PROSENJIT_PAGE_SIZE + 1u;
    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_OK);
    CHECK(pros_acpi_memory_range_allowed(&map, entries[1].base, 0x100u) == 0);

    /* Even a fully aligned reserved range directly after large usable RAM
       cannot be admitted without an explicit trusted producer designation. */
    entries[1].base = entries[0].base + entries[0].length;
    entries[1].length = 0x21000u;
    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_OK);
    CHECK(pros_acpi_memory_range_allowed(&map, entries[1].base, 0x100u) == 0);
    return 0;
}

int main(void)
{
    CHECK(test_reserved_memory_is_never_admitted() == 0);

    /* The public admission helper must enforce the borrowed module-array
     * bounds itself, not rely only on the kernel snapshot caller. */
    {
        struct pros_acpi_memory_map invalid_map = {0};
        struct pros_boot_v1_header invalid_header = {0};
        struct pros_boot_v1_mmap_entry invalid_mmap[1] = {
            {0x1000u, 0x1000u, PROSENJIT_BOOT_MEMORY_USABLE, 0u}
        };
        struct pros_boot_v1_view invalid_view = {0};
        invalid_header.mmap_count = 1u;
        invalid_header.modules_count =
            PROSENJIT_BOOT_V1_MAX_MODULES + 1u;
        invalid_view.header = &invalid_header;
        invalid_view.mmap = invalid_mmap;
        invalid_map.count = 7u;
        CHECK(pros_acpi_memory_map_from_boot_v1(&invalid_view, &invalid_map) ==
              PROS_ACPI_MEMORY_EINVAL);
        CHECK(invalid_map.count == 7u);

        invalid_header.modules_count = 1u;
        CHECK(pros_acpi_memory_map_from_boot_v1(&invalid_view, &invalid_map) ==
              PROS_ACPI_MEMORY_EINVAL);
        CHECK(invalid_map.count == 7u);
    }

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

    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_OK);
    CHECK(map.count == 2u);
    CHECK(map.ranges[0].base == 0x1000u &&
          map.ranges[0].length == 0x4000u);
    CHECK(map.ranges[1].base == 0x6000u &&
          map.ranges[1].length == 0x2000u);

    /* MMIO must be disjoint from every admitted RAM/ACPI range, including
     * partial overlaps; a reserved gap between ranges remains mappable. */
    CHECK(pros_acpi_memory_range_disjoint_from_allowed(
              &map, 0xFEE00000u, 0x1000u) == PROS_ACPI_MEMORY_OK);
    CHECK(pros_acpi_memory_range_disjoint_from_allowed(
              &map, 0x5000u, 0x1000u) == PROS_ACPI_MEMORY_OK);
    CHECK(pros_acpi_memory_range_disjoint_from_allowed(
              &map, 0x1000u, 0x1000u) == PROS_ACPI_MEMORY_EFORMAT);
    CHECK(pros_acpi_memory_range_disjoint_from_allowed(
              &map, 0x0F00u, 0x200u) == PROS_ACPI_MEMORY_EFORMAT);
    CHECK(pros_acpi_memory_range_disjoint_from_allowed(
              &map, UINT64_MAX - 3u, 8u) == PROS_ACPI_MEMORY_EINVAL);
    {
        struct pros_acpi_memory_map invalid = {0};
        CHECK(pros_acpi_memory_range_disjoint_from_allowed(
                  &invalid, 0xFEE00000u, 0x1000u) ==
              PROS_ACPI_MEMORY_EINVAL);
        invalid.count = PROS_ACPI_MEMORY_MAX_RANGES + 1u;
        CHECK(pros_acpi_memory_range_disjoint_from_allowed(
                  &invalid, 0xFEE00000u, 0x1000u) ==
              PROS_ACPI_MEMORY_EINVAL);
        invalid.count = 1u;
        invalid.ranges[0].base = UINT64_MAX - 0x7FFu;
        invalid.ranges[0].length = 0x1000u;
        CHECK(pros_acpi_memory_range_disjoint_from_allowed(
                  &invalid, 0xFEE00000u, 0x1000u) ==
              PROS_ACPI_MEMORY_EFORMAT);
    }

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
