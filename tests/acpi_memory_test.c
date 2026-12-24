#include "acpi_memory.h"
#include "memory.h"

#include <stdio.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; \
} } while (0)

static int test_seabios_firmware_tail_candidate(void)
{
    struct pros_acpi_memory_map map = {0};
    struct pros_boot_v1_header header = {0};
    struct pros_boot_v1_mmap_entry entries[4] = {
        {0x0A2813Cu, 0x5F5B6EC4u, PROSENJIT_BOOT_MEMORY_USABLE, 0u},
        {0x5FFDF000u, 0x21000u, PROSENJIT_BOOT_MEMORY_RESERVED, 0u},
        {0xFFFC0000u, 0x40000u, PROSENJIT_BOOT_MEMORY_RESERVED, 0u},
        {0u, 0u, 0u, 0u}
    };
    struct pros_boot_v1_module_entry module = {0};
    struct pros_boot_v1_view view = {0};

    header.self_phys = 0x6000u;
    header.total_size = 128u;
    header.mmap_count = 3u;
    view.header = &header;
    view.mmap = entries;

    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_OK);
    CHECK(map.count == 1u);
    CHECK(map.firmware_table_tail_valid == 1u);
    CHECK(map.firmware_table_tail.base == 0x5FFDF000u);
    CHECK(map.firmware_table_tail.length == 0x21000u);

    /* The ordinary allowlist still rejects E820 Reserved. Only the separately
     * derived, tightly bounded candidate can authorize the RSDT page. */
    CHECK(!pros_acpi_memory_range_allowed(&map, 0x5FFE233Bu, 0x24u));
    CHECK(pros_acpi_memory_firmware_tail_range_allowed(
        &map, 0x5FFE233Bu, 0x24u));
    CHECK(!pros_acpi_memory_firmware_tail_range_allowed(
        &map, 0xFFFC0000u, 0x100u));
    CHECK(!pros_acpi_memory_firmware_tail_range_allowed(
        &map, 0x5FFFFF80u, 0x100u));
    CHECK(!pros_acpi_memory_firmware_tail_range_allowed(
        &map, 0x5FFDEFFFu, 1u));

    /* A reserved hole that is not contiguous with the highest usable extent
     * cannot become a firmware-table candidate. */
    entries[1].base += PROSENJIT_PAGE_SIZE;
    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_OK);
    CHECK(map.firmware_table_tail_valid == 0u);
    entries[1].base -= PROSENJIT_PAGE_SIZE;

    /* The reserved tail must remain small and page-granular. */
    entries[1].length = PROS_ACPI_MEMORY_FIRMWARE_TAIL_MAX_BYTES +
                        PROSENJIT_PAGE_SIZE;
    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_OK);
    CHECK(map.firmware_table_tail_valid == 0u);
    entries[1].length = 0x21000u;

    entries[1].length = 0x21001u;
    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_OK);
    CHECK(map.firmware_table_tail_valid == 0u);
    entries[1].length = 0x21000u;

    /* A small preceding usable descriptor cannot donate a large apparent tail. */
    entries[0].base = 0x5DFDF000u;
    entries[0].length = 0x02000000u;
    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_OK);
    CHECK(map.firmware_table_tail_valid == 0u);
    entries[0].base = 0x0A2813Cu;
    entries[0].length = 0x5F5B6EC4u;

    /* Any overlap with the v1 handoff allocation, module or framebuffer
     * disables the exception even when the E820 geometry otherwise matches. */
    header.self_phys = 0x5FFDF000u + 0x1000u;
    header.total_size = 0x1000u;
    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_OK);
    CHECK(map.firmware_table_tail_valid == 0u);
    header.self_phys = 0x6000u;
    header.total_size = 128u;

    header.modules_count = 1u;
    module.start = 0x5FFDF000u + 0x2000u;
    module.length = 0x1000u;
    view.modules = &module;
    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_OK);
    CHECK(map.firmware_table_tail_valid == 0u);
    header.modules_count = 0u;
    view.modules = 0;

    header.framebuffer_phys = 0x5FFDF000u + 0x3000u;
    header.framebuffer_size = 0x1000u;
    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_OK);
    CHECK(map.firmware_table_tail_valid == 0u);
    header.framebuffer_phys = 0u;
    header.framebuffer_size = 0u;

    /* A later usable extent supersedes the previous high-water mark. */
    entries[2] = (struct pros_boot_v1_mmap_entry) {
        0x70000000u, 0x100000u, PROSENJIT_BOOT_MEMORY_USABLE, 0u
    };
    entries[3] = (struct pros_boot_v1_mmap_entry) {
        0xFFFC0000u, 0x40000u, PROSENJIT_BOOT_MEMORY_RESERVED, 0u
    };
    header.mmap_count = 4u;
    CHECK(pros_acpi_memory_map_from_boot_v1(&view, &map) ==
          PROS_ACPI_MEMORY_OK);
    CHECK(map.firmware_table_tail_valid == 0u);

    return 0;
}

int main(void)
{
    CHECK(test_seabios_firmware_tail_candidate() == 0);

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
