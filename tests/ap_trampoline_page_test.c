#include "ap_trampoline_page.h"
#include "abi/boot.h"
#include <string.h>

#include <stdint.h>
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\\n", __FILE__, __LINE__, #x); return 1; \
} } while (0)

int main(void)
{
    struct pros_ap_memory_range map[] = {
        { 0x10000u, 0x80000u, PROS_AP_MEMORY_USABLE }
    };
    struct pros_ap_reserved_range reserved[] = {
        { 0x18000u, 0x2000u },
        { 0x24000u, 0x1000u }
    };
    uint64_t page = 0xDEADBEEFu;

    CHECK(pros_ap_trampoline_page_select(map, 1u, reserved, 2u,
                                         0x18000u, 0x90000u, &page) == 0);
    CHECK(page == 0x1A000u);

    /* A reserved page is skipped; the selected page must be wholly usable. */
    reserved[0].base = 0x1A000u;
    reserved[0].length = 0x1000u;
    CHECK(pros_ap_trampoline_page_select(map, 1u, reserved, 2u,
                                         0x1A000u, 0x90000u, &page) == 0);
    CHECK(page == 0x1B000u);

    /* An adjacent pair of usable records may not be stitched into one page. */
    {
        const struct pros_ap_memory_range split[] = {
            { 0x20000u, 0x800u, PROS_AP_MEMORY_USABLE },
            { 0x20800u, 0x800u, PROS_AP_MEMORY_USABLE }
        };
        page = 0xDEADBEEFu;
        CHECK(pros_ap_trampoline_page_select(split, 2u, 0, 0u,
                                             0x20000u, 0x21000u, &page) == -2);
        CHECK(page == 0xDEADBEEFu);
    }

    /* Gaps and reserved firmware overlays are never treated as RAM. */
    {
        const struct pros_ap_memory_range gap[] = {
            { 0x20000u, 0x1000u, PROS_AP_MEMORY_USABLE },
            { 0x22000u, 0x1000u, PROS_AP_MEMORY_USABLE }
        };
        CHECK(pros_ap_trampoline_page_select(gap, 2u, 0, 0u,
                                             0x21000u, 0x23000u, &page) == 0);
        CHECK(page == 0x22000u);
    }
    {
        const struct pros_ap_memory_range mixed[] = {
            { 0x20000u, 0x1000u, 2u },
            { 0x21000u, 0x1000u, PROS_AP_MEMORY_USABLE }
        };
        CHECK(pros_ap_trampoline_page_select(mixed, 2u, 0, 0u,
                                             0x20000u, 0x22000u, &page) == 0);
        CHECK(page == 0x21000u);
    }

    /* EBDA/VGA boundary is exclusive; a page crossing it is rejected. */
    CHECK(pros_ap_trampoline_page_select(map, 1u, 0, 0u,
                                         0x8F000u, 0x8F800u, &page) == -2);
    CHECK(pros_ap_trampoline_page_select(map, 1u, 0, 0u,
                                         0x8F000u, 0x90000u, &page) == 0);
    CHECK(page == 0x8F000u);

    /* Invalid ordering, overlaps, zero lengths, and integer overflow fail closed. */
    {
        const struct pros_ap_memory_range unsorted[] = {
            { 0x30000u, 0x1000u, 1u }, { 0x20000u, 0x1000u, 1u }
        };
        const struct pros_ap_memory_range overlap[] = {
            { 0x20000u, 0x2000u, 1u }, { 0x21000u, 0x1000u, 2u }
        };
        const struct pros_ap_memory_range overflow[] = {
            { UINT64_MAX - 0x7FFu, 0x1000u, 1u }
        };
        const struct pros_ap_memory_range zero[] = {
            { 0x20000u, 0u, 1u }
        };
        page = 0xDEADBEEFu;
        CHECK(pros_ap_trampoline_page_select(unsorted, 2u, 0, 0u,
                                             0x20000u, 0x40000u, &page) == -1);
        CHECK(pros_ap_trampoline_page_select(overlap, 2u, 0, 0u,
                                             0x20000u, 0x24000u, &page) == -1);
        CHECK(pros_ap_trampoline_page_select(overflow, 1u, 0, 0u,
                                             0x20000u, 0x24000u, &page) == -1);
        CHECK(pros_ap_trampoline_page_select(zero, 1u, 0, 0u,
                                             0x20000u, 0x24000u, &page) == -1);
        CHECK(page == 0xDEADBEEFu);
    }

    /* Malformed exclusions and invalid EBDA/conventional bounds fail closed. */
    {
        const struct pros_ap_reserved_range bad[] = {
            { UINT64_MAX - 3u, 8u }
        };
        CHECK(pros_ap_trampoline_page_select(map, 1u, bad, 1u,
                                             0x18000u, 0x90000u, &page) == -1);
        CHECK(pros_ap_trampoline_page_select(map, 1u, 0, 0u,
                                             0x100000u, 0xA0000u, &page) == -1);
        CHECK(pros_ap_trampoline_page_select(map, 1u, 0, 0u,
                                             0x18000u, 0xA1000u, &page) == -1);
        CHECK(pros_ap_trampoline_page_select(map, 1u, 0, 0u,
                                             0x18000u, 0x18000u, &page) == -1);
        CHECK(pros_ap_trampoline_page_select(map, 1u, 0, 0u,
                                             0x18000u, 0x90000u, 0) == -1);
    }

    /* BDA fields must describe a plausible conventional-memory/EBDA pair. */
    {
        uint64_t conventional_end = 0xDEADBEEFu;
        CHECK(pros_ap_conventional_end_from_bda(0x9FC0u, 639u,
                                                 &conventional_end) == 0);
        CHECK(conventional_end == 0x9FC00u);
        CHECK(pros_ap_conventional_end_from_bda(0x9FC0u, 636u,
                                                 &conventional_end) == 0);
        CHECK(conventional_end == 0x9F000u);

        /* The paged kernel uses conservative bounds, never BDA dereferences. */
        CHECK(pros_ap_conventional_end_from_bda(
                  PROS_AP_CONSERVATIVE_EBDA_SEGMENT,
                  PROS_AP_CONVENTIONAL_SCAN_CEILING_KB,
                  &conventional_end) == 0);
        CHECK(conventional_end == 0x80000u);
        conventional_end = 0xDEADBEEFu;
        CHECK(pros_ap_conventional_end_from_bda(0u, 640u,
                                                 &conventional_end) == -1);
        CHECK(pros_ap_conventional_end_from_bda(0x7FFFu, 640u,
                                                 &conventional_end) == -1);
        CHECK(pros_ap_conventional_end_from_bda(0xA000u, 640u,
                                                 &conventional_end) == -1);
        CHECK(pros_ap_conventional_end_from_bda(0x9FC0u, 641u,
                                                 &conventional_end) == -1);
        CHECK(pros_ap_conventional_end_from_bda(0x9FC0u, 0u,
                                                 &conventional_end) == -1);
        CHECK(pros_ap_conventional_end_from_bda(0x9FC0u, 640u, 0) == -1);
        CHECK(conventional_end == 0xDEADBEEFu);
    }


    /* Boot Protocol v1 adapter excludes the handoff, kernel, and modules. */
    {
        struct pros_boot_v1_header header;
        struct pros_boot_v1_mmap_entry mmap_entry;
        struct pros_boot_v1_module_entry module;
        struct pros_boot_v1_view view;
        memset(&header, 0, sizeof(header));
        memset(&mmap_entry, 0, sizeof(mmap_entry));
        memset(&module, 0, sizeof(module));
        header.self_phys = 0x6000u;
        header.total_size = 152u;
        header.mmap_count = 1u;
        header.modules_count = 1u;
        header.mmap_entry_size = sizeof(mmap_entry);
        mmap_entry.base = 0x10000u;
        mmap_entry.length = 0x8FC00u;
        mmap_entry.type = PROSENJIT_BOOT_MEMORY_USABLE;
        module.start = 0x18000u;
        module.length = 0x1000u;
        view.header = &header;
        view.mmap = &mmap_entry;
        view.modules = &module;
        view.boot_device = 0;
        page = 0xDEADBEEFu;
        CHECK(pros_ap_trampoline_page_select_boot_v1(
                  &view, 0x200000u, 0x100000u, 0x9FC0u, 639u, &page) == 0);
        CHECK(page == 0x19000u && page < 0x100000u);
        view.modules = 0;
        CHECK(pros_ap_trampoline_page_select_boot_v1(
                  &view, 0x200000u, 0x100000u, 0x9FC0u, 639u, &page) == -1);
    }

    /* Multiboot2 adapter parses map/module/framebuffer tags and reserves them. */
    {
        uint8_t info[128];
        uint32_t offset = 8u;
        uint8_t *tag;
        memset(info, 0, sizeof(info));

        /* Memory-map tag: one usable conventional-memory record. */
        tag = info + offset;
        *(uint32_t *)(void *)(tag + 0u) = 6u;
        *(uint32_t *)(void *)(tag + 4u) = 40u;
        *(uint32_t *)(void *)(tag + 8u) = 24u;
        *(uint32_t *)(void *)(tag + 12u) = 0u;
        *(uint64_t *)(void *)(tag + 16u) = 0x10000u;
        *(uint64_t *)(void *)(tag + 24u) = 0x8FC00u;
        *(uint32_t *)(void *)(tag + 32u) = 1u;
        *(uint32_t *)(void *)(tag + 36u) = 0u;
        offset += 40u;

        /* Framebuffer range consumes the first candidate page. */
        tag = info + offset;
        *(uint32_t *)(void *)(tag + 0u) = 8u;
        *(uint32_t *)(void *)(tag + 4u) = 32u;
        *(uint64_t *)(void *)(tag + 8u) = 0x18000u;
        *(uint32_t *)(void *)(tag + 16u) = 256u;
        *(uint32_t *)(void *)(tag + 20u) = 64u;
        *(uint32_t *)(void *)(tag + 24u) = 16u;
        offset += 32u;

        /* Module range consumes the next candidate page. */
        tag = info + offset;
        *(uint32_t *)(void *)(tag + 0u) = 3u;
        *(uint32_t *)(void *)(tag + 4u) = 17u;
        *(uint32_t *)(void *)(tag + 8u) = 0x19000u;
        *(uint32_t *)(void *)(tag + 12u) = 0x1A000u;
        tag[16] = 0u;
        offset += 24u;

        tag = info + offset;
        *(uint32_t *)(void *)(tag + 0u) = 0u;
        *(uint32_t *)(void *)(tag + 4u) = 8u;
        offset += 8u;
        *(uint32_t *)(void *)(info + 0u) = offset;
        *(uint32_t *)(void *)(info + 4u) = 0u;

        page = 0xDEADBEEFu;
        CHECK(pros_ap_trampoline_page_select_multiboot2(
                  info, sizeof(info), 0x200000u, 0x100000u,
                  0x9FC0u, 639u, &page) == 0);
        CHECK(page == 0x1A000u && page < 0x100000u);

        /* Nonzero framebuffer reserved bits and unterminated module strings reject. */
        page = 0xDEADBEEFu;
        info[78u] = 1u;
        CHECK(pros_ap_trampoline_page_select_multiboot2(
                  info, sizeof(info), 0x200000u, 0x100000u,
                  0x9FC0u, 639u, &page) == -1);
        CHECK(page == 0xDEADBEEFu);
        info[78u] = 0u;
        info[96u] = 1u;
        CHECK(pros_ap_trampoline_page_select_multiboot2(
                  info, sizeof(info), 0x200000u, 0x100000u,
                  0x9FC0u, 639u, &page) == -1);
        CHECK(page == 0xDEADBEEFu);
        info[96u] = 0u;

        /* Truncated info and missing map tag fail closed without output. */
        page = 0xDEADBEEFu;
        CHECK(pros_ap_trampoline_page_select_multiboot2(
                  info, 15u, 0x200000u, 0x100000u,
                  0x9FC0u, 639u, &page) == -1);
        CHECK(page == 0xDEADBEEFu);
        *(uint32_t *)(void *)(info + 8u) = 0u;
        CHECK(pros_ap_trampoline_page_select_multiboot2(
                  info, sizeof(info), 0x200000u, 0x100000u,
                  0x9FC0u, 639u, &page) == -1);
        CHECK(page == 0xDEADBEEFu);
    }

    puts("AP trampoline page selector tests passed.");
    return 0;
}
