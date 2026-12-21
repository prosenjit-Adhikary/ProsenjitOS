#ifndef PROSENJIT_CPU_LOCAL_ALIAS_POLICY_H
#define PROSENJIT_CPU_LOCAL_ALIAS_POLICY_H

#include <stdint.h>

#define PROS_CPU_LOCAL_ALIAS_OK 0
#define PROS_CPU_LOCAL_ALIAS_EINVAL -1
#define PROS_CPU_LOCAL_ALIAS_EADDRESS -2
#define PROS_CPU_LOCAL_ALIAS_ERANGE -3

#define PROS_CPU_LOCAL_ALIAS_PAGE_SIZE 0x1000ULL
#define PROS_CPU_LOCAL_ALIAS_PML4_INDEX 448u
#define PROS_CPU_LOCAL_ALIAS_VIRTUAL_BASE  0xFFFFE00000000000ULL
#define PROS_CPU_LOCAL_ALIAS_VIRTUAL_LIMIT 0xFFFFE08000000000ULL
#define PROS_CPU_LOCAL_ALIAS_PHYSICAL_LIMIT (1ULL << 52)
#define PROS_CPU_LOCAL_ALIAS_LOWER_CANONICAL_LIMIT (1ULL << 47)

_Static_assert(((PROS_CPU_LOCAL_ALIAS_VIRTUAL_BASE >> 39) & 0x1FFu) ==
                   PROS_CPU_LOCAL_ALIAS_PML4_INDEX,
               "CPU-local alias base must be in PML4[448]");
_Static_assert(PROS_CPU_LOCAL_ALIAS_VIRTUAL_LIMIT -
                   PROS_CPU_LOCAL_ALIAS_VIRTUAL_BASE ==
                   (1ULL << 39),
               "CPU-local alias reservation must cover exactly one PML4 slot");
_Static_assert(PROS_CPU_LOCAL_ALIAS_VIRTUAL_LIMIT ==
                   0xFFFFE08000000000ULL,
               "CPU-local alias limit must be the PML4[449] boundary");

/*
 * Describe the identity-mapped physical pages covering a static kernel
 * object. This is geometry validation only: it does not create page tables,
 * reserve physical pages, or authorize a GS_BASE/SWAPGS transition.
 *
 * Outputs are committed only after every check succeeds.
 */
static inline int pros_cpu_local_alias_describe(
    uint64_t object_address, uint64_t object_size,
    uint64_t *physical_page_base, uint64_t *page_count,
    uint64_t *object_offset)
{
    if (!physical_page_base || !page_count || !object_offset ||
        object_address < 0x00100000ULL || object_size == 0u)
        return PROS_CPU_LOCAL_ALIAS_EINVAL;

    if (object_address >= PROS_CPU_LOCAL_ALIAS_LOWER_CANONICAL_LIMIT ||
        object_size >
            PROS_CPU_LOCAL_ALIAS_LOWER_CANONICAL_LIMIT - object_address ||
        object_address >= PROS_CPU_LOCAL_ALIAS_PHYSICAL_LIMIT ||
        object_size >
            PROS_CPU_LOCAL_ALIAS_PHYSICAL_LIMIT - object_address)
        return PROS_CPU_LOCAL_ALIAS_EADDRESS;

    const uint64_t page_base =
        object_address & ~(PROS_CPU_LOCAL_ALIAS_PAGE_SIZE - 1u);
    const uint64_t object_end = object_address + object_size;
    if (object_end >
        UINT64_MAX - (PROS_CPU_LOCAL_ALIAS_PAGE_SIZE - 1u))
        return PROS_CPU_LOCAL_ALIAS_EADDRESS;

    const uint64_t rounded_end =
        (object_end + PROS_CPU_LOCAL_ALIAS_PAGE_SIZE - 1u) &
        ~(PROS_CPU_LOCAL_ALIAS_PAGE_SIZE - 1u);
    if (rounded_end > PROS_CPU_LOCAL_ALIAS_LOWER_CANONICAL_LIMIT ||
        rounded_end <= page_base)
        return PROS_CPU_LOCAL_ALIAS_EADDRESS;

    const uint64_t span = rounded_end - page_base;
    const uint64_t reserved_span =
        PROS_CPU_LOCAL_ALIAS_VIRTUAL_LIMIT -
        PROS_CPU_LOCAL_ALIAS_VIRTUAL_BASE;
    if (span > reserved_span ||
        (span % PROS_CPU_LOCAL_ALIAS_PAGE_SIZE) != 0u)
        return PROS_CPU_LOCAL_ALIAS_ERANGE;

    *physical_page_base = page_base;
    *page_count = span / PROS_CPU_LOCAL_ALIAS_PAGE_SIZE;
    *object_offset = object_address - page_base;
    return PROS_CPU_LOCAL_ALIAS_OK;
}

/*
 * Validate that the entire page-rounded object footprint is contained in the
 * linker-defined, page-aligned BSS interval and in the allocator's identity
 * mapped physical window. The kernel is currently low-linked, so its BSS
 * virtual addresses are also the physical addresses used by the alias mapper.
 */
static inline int pros_cpu_local_alias_describe_bss(
    uint64_t object_address, uint64_t object_size,
    uint64_t bss_start, uint64_t bss_end, uint64_t physical_limit,
    uint64_t *physical_page_base, uint64_t *page_count,
    uint64_t *object_offset)
{
    if (!physical_page_base || !page_count || !object_offset ||
        (bss_start & (PROS_CPU_LOCAL_ALIAS_PAGE_SIZE - 1u)) != 0u ||
        (bss_end & (PROS_CPU_LOCAL_ALIAS_PAGE_SIZE - 1u)) != 0u ||
        bss_end <= bss_start ||
        physical_limit <= 0x00100000ULL ||
        physical_limit > PROS_CPU_LOCAL_ALIAS_PHYSICAL_LIMIT ||
        (physical_limit & (physical_limit - 1u)) != 0u)
        return PROS_CPU_LOCAL_ALIAS_EINVAL;

    if (object_address < bss_start || object_address >= bss_end ||
        object_size == 0u || object_size > bss_end - object_address)
        return PROS_CPU_LOCAL_ALIAS_EADDRESS;

    uint64_t base = 0u, pages = 0u, offset = 0u;
    int rc = pros_cpu_local_alias_describe(
        object_address, object_size, &base, &pages, &offset);
    if (rc != PROS_CPU_LOCAL_ALIAS_OK)
        return rc;

    const uint64_t bytes = pages * PROS_CPU_LOCAL_ALIAS_PAGE_SIZE;
    if (base < bss_start || base > bss_end ||
        bytes > bss_end - base || base > physical_limit ||
        bytes > physical_limit - base)
        return PROS_CPU_LOCAL_ALIAS_EADDRESS;

    *physical_page_base = base;
    *page_count = pages;
    *object_offset = offset;
    return PROS_CPU_LOCAL_ALIAS_OK;
}

#endif
