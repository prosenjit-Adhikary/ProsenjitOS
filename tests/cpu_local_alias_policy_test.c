#include <stdint.h>
#include "cpu_local_alias_policy.h"

static int expect_rejected(uint64_t address, uint64_t size, int expected)
{
    uint64_t base = 0x1111111111111111ULL;
    uint64_t pages = 0x2222222222222222ULL;
    uint64_t offset = 0x3333333333333333ULL;
    int rc = pros_cpu_local_alias_describe(
        address, size, &base, &pages, &offset);
    return rc == expected &&
           base == 0x1111111111111111ULL &&
           pages == 0x2222222222222222ULL &&
           offset == 0x3333333333333333ULL;
}


static int expect_bss_rejected(uint64_t address, uint64_t size,
                               uint64_t bss_start, uint64_t bss_end,
                               uint64_t physical_limit, int expected)
{
    uint64_t base = 0x1111111111111111ULL;
    uint64_t pages = 0x2222222222222222ULL;
    uint64_t offset = 0x3333333333333333ULL;
    int rc = pros_cpu_local_alias_describe_bss(
        address, size, bss_start, bss_end, physical_limit,
        &base, &pages, &offset);
    return rc == expected &&
           base == 0x1111111111111111ULL &&
           pages == 0x2222222222222222ULL &&
           offset == 0x3333333333333333ULL;
}

int main(void)
{
    uint64_t base = 0u, pages = 0u, offset = 0u;

    if (pros_cpu_local_alias_describe(
            0x00123456ULL, 0x2000ULL, &base, &pages, &offset) !=
            PROS_CPU_LOCAL_ALIAS_OK ||
        base != 0x00123000ULL || pages != 3u || offset != 0x456ULL)
        return 1;

    if (pros_cpu_local_alias_describe(
            0x00200000ULL, PROS_CPU_LOCAL_ALIAS_PAGE_SIZE,
            &base, &pages, &offset) != PROS_CPU_LOCAL_ALIAS_OK ||
        base != 0x00200000ULL || pages != 1u || offset != 0u)
        return 2;

    if (pros_cpu_local_alias_describe(
            PROS_CPU_LOCAL_ALIAS_LOWER_CANONICAL_LIMIT -
                PROS_CPU_LOCAL_ALIAS_PAGE_SIZE,
            PROS_CPU_LOCAL_ALIAS_PAGE_SIZE,
            &base, &pages, &offset) != PROS_CPU_LOCAL_ALIAS_OK ||
        base != PROS_CPU_LOCAL_ALIAS_LOWER_CANONICAL_LIMIT -
                    PROS_CPU_LOCAL_ALIAS_PAGE_SIZE ||
        pages != 1u || offset != 0u)
        return 3;

    if (!expect_rejected(0u, 1u, PROS_CPU_LOCAL_ALIAS_EINVAL) ||
        !expect_rejected(0x00100000ULL, 0u,
                         PROS_CPU_LOCAL_ALIAS_EINVAL) ||
        !expect_rejected(0xFFFF800000000000ULL, 0x1000ULL,
                         PROS_CPU_LOCAL_ALIAS_EADDRESS) ||
        !expect_rejected(
            PROS_CPU_LOCAL_ALIAS_LOWER_CANONICAL_LIMIT, 1u,
            PROS_CPU_LOCAL_ALIAS_EADDRESS) ||
        !expect_rejected(UINT64_MAX - 3u, 8u,
                         PROS_CPU_LOCAL_ALIAS_EADDRESS))
        return 4;

    if (!expect_rejected(
            0x00200000ULL,
            (PROS_CPU_LOCAL_ALIAS_VIRTUAL_LIMIT -
             PROS_CPU_LOCAL_ALIAS_VIRTUAL_BASE) + 1u,
            PROS_CPU_LOCAL_ALIAS_ERANGE))
        return 5;

    if (pros_cpu_local_alias_describe(
            0x00100000ULL, 1u, 0, &pages, &offset) !=
            PROS_CPU_LOCAL_ALIAS_EINVAL ||
        pros_cpu_local_alias_describe(
            0x00100000ULL, 1u, &base, 0, &offset) !=
            PROS_CPU_LOCAL_ALIAS_EINVAL ||
        pros_cpu_local_alias_describe(
            0x00100000ULL, 1u, &base, &pages, 0) !=
            PROS_CPU_LOCAL_ALIAS_EINVAL)
        return 6;

    if (pros_cpu_local_alias_describe_bss(
            0x00201234ULL, 0x1800ULL,
            0x00200000ULL, 0x00204000ULL, 0x40000000ULL,
            &base, &pages, &offset) != PROS_CPU_LOCAL_ALIAS_OK ||
        base != 0x00201000ULL || pages != 2u || offset != 0x234ULL)
        return 7;

    if (pros_cpu_local_alias_describe_bss(
            0x3FFFE123ULL, 0x1000ULL,
            0x3FFFE000ULL, 0x40000000ULL, 0x40000000ULL,
            &base, &pages, &offset) != PROS_CPU_LOCAL_ALIAS_OK ||
        base != 0x3FFFE000ULL || pages != 2u || offset != 0x123ULL)
        return 8;

    if (!expect_bss_rejected(
            0x00201234ULL, 0x1800ULL,
            0x00200001ULL, 0x00204000ULL, 0x40000000ULL,
            PROS_CPU_LOCAL_ALIAS_EINVAL) ||
        !expect_bss_rejected(
            0x001FF000ULL, 0x1000ULL,
            0x00200000ULL, 0x00204000ULL, 0x40000000ULL,
            PROS_CPU_LOCAL_ALIAS_EADDRESS) ||
        !expect_bss_rejected(
            0x00203000ULL, 0x2000ULL,
            0x00200000ULL, 0x00204000ULL, 0x40000000ULL,
            PROS_CPU_LOCAL_ALIAS_EADDRESS) ||
        !expect_bss_rejected(
            0x001FF234ULL, 0x1800ULL,
            0x001FE000ULL, 0x00202000ULL, 0x00200000ULL,
            PROS_CPU_LOCAL_ALIAS_EADDRESS) ||
        !expect_bss_rejected(
            0x00201234ULL, 0x1800ULL,
            0x00200000ULL, 0x00204000ULL, 0x40000001ULL,
            PROS_CPU_LOCAL_ALIAS_EINVAL) ||
        !expect_bss_rejected(
            0x00201234ULL, 0x1800ULL,
            0x00200000ULL, 0x00200000ULL, 0x40000000ULL,
            PROS_CPU_LOCAL_ALIAS_EINVAL))
        return 9;

    if (pros_cpu_local_alias_describe_bss(
            0x00201234ULL, 0x1800ULL,
            0x00200000ULL, 0x00204000ULL, 0x40000000ULL,
            0, &pages, &offset) != PROS_CPU_LOCAL_ALIAS_EINVAL ||
        pros_cpu_local_alias_describe_bss(
            0x00201234ULL, 0x1800ULL,
            0x00200000ULL, 0x00204000ULL, 0x40000000ULL,
            &base, 0, &offset) != PROS_CPU_LOCAL_ALIAS_EINVAL ||
        pros_cpu_local_alias_describe_bss(
            0x00201234ULL, 0x1800ULL,
            0x00200000ULL, 0x00204000ULL, 0x40000000ULL,
            &base, &pages, 0) != PROS_CPU_LOCAL_ALIAS_EINVAL)
        return 10;

    return 0;
}
