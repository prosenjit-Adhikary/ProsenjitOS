#include "ap_trampoline_page.h"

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

    puts("AP trampoline page selector tests passed.");
    return 0;
}
