#include "paging.h"
#include "ticket_lock.h"
#include "memory.h"
#include "cpu_local_alias_policy.h"
#define CPU_LOCAL_ALIAS_PML4_INDEX PROS_CPU_LOCAL_ALIAS_PML4_INDEX
#define CPU_LOCAL_ALIAS_VIRTUAL_BASE PROS_CPU_LOCAL_ALIAS_VIRTUAL_BASE
#define CPU_LOCAL_ALIAS_VIRTUAL_LIMIT PROS_CPU_LOCAL_ALIAS_VIRTUAL_LIMIT

extern char __kernel_text_start[];
extern char __kernel_text_end[];
extern char __kernel_rodata_start[];
extern char __kernel_rodata_end[];
extern char __kernel_bss_start[];
extern char __kernel_bss_end[];
extern char stack_bottom[];
extern char stack_top[];
extern char ist1_stack_bottom[];
extern char ist1_stack_top[];
extern char ist2_stack_bottom[];
extern char ist2_stack_top[];

#define PAGE_MASK 0x000FFFFFFFFFF000ULL
#define ENTRIES 512u
#define PT_INDEX(va) (((va) >> 12) & 0x1FFu)
#define PD_INDEX(va) (((va) >> 21) & 0x1FFu)
#define PDPT_INDEX(va) (((va) >> 30) & 0x1FFu)
#define PML4_INDEX(va) (((va) >> 39) & 0x1FFu)
#define LARGE_PAGE_FLAG (1ULL << 7)
#define MMIO_VIRTUAL_BASE  0xFFFFC00000000000ULL
#define MMIO_VIRTUAL_LIMIT 0xFFFFD00000000000ULL
#define FIRMWARE_VIRTUAL_BASE  0xFFFFD00000000000ULL
#define FIRMWARE_VIRTUAL_LIMIT 0xFFFFE00000000000ULL
/* PML4[448] is reserved for a future supervisor-only CPU-local GS alias. */

static uint64_t mmio_next_virtual;
static uint64_t firmware_next_virtual;
/* Zero until the boot CPU's CPUID-derived physical limit is installed. */
static uint64_t paging_physical_limit;

static uint64_t *kernel_pml4;
/* Serializes every runtime reader/writer of the shared kernel page tables. */
static struct pros_ticket_lock paging_lock = PROS_TICKET_LOCK_INITIALIZER;

/* Region rollback paths call the locked implementation before its definition. */
static void paging_unmap_page_impl(uint64_t virtual_address);
static void paging_unmap_page_internal(uint64_t virtual_address,
                                       int allow_cpu_local_alias);
static uint64_t paging_translate_impl(uint64_t virtual_address);
static int paging_query_page_impl(uint64_t virtual_address, uint64_t *flags_out);
static int paging_map_cpu_local_alias_impl(uint64_t physical_page_base,
                                    uint64_t page_count,
                                    uint64_t object_offset,
                                    uint64_t object_address,
                                    uint64_t object_size,
                                    uint64_t bss_start,
                                    uint64_t bss_end,
                                    uint64_t *alias_address,
                                    uint64_t inject_failure_after_pages);
int paging_map_cpu_local_alias(uint64_t physical_page_base,
                               uint64_t page_count,
                               uint64_t object_offset,
                               uint64_t object_address,
                               uint64_t object_size,
                               uint64_t bss_start,
                               uint64_t bss_end,
                               uint64_t *alias_address)
{
    return paging_map_cpu_local_alias_impl(
        physical_page_base, page_count, object_offset, object_address,
        object_size, bss_start, bss_end, alias_address, UINT64_MAX);
}

/*
 * Exercise the real alias mapper's partial-install rollback before the
 * permanent boot mapping. Inject failure after the first leaf, then require
 * the reserved root and translations to be empty and PMM free-page accounting
 * to return to its exact pre-attempt value. The caller performs the normal
 * successful installation immediately afterward.
 */
int paging_cpu_local_alias_rollback_selftest(uint64_t physical_page_base,
                                              uint64_t page_count,
                                              uint64_t object_offset,
                                              uint64_t object_address,
                                              uint64_t object_size,
                                              uint64_t bss_start,
                                              uint64_t bss_end)
{
    if (!kernel_pml4 || page_count < 2u ||
        kernel_pml4[PROS_CPU_LOCAL_ALIAS_PML4_INDEX] != 0u)
        return -1;

    const uint64_t free_before = physical_memory_free_pages();
    uint64_t unused_alias = 0xA55AA55AA55AA55AULL;
    const int rc = paging_map_cpu_local_alias_impl(
        physical_page_base, page_count, object_offset, object_address,
        object_size, bss_start, bss_end, &unused_alias, 1u);
    const uint64_t free_after = physical_memory_free_pages();

    if (rc != -5 || unused_alias != 0xA55AA55AA55AA55AULL ||
        kernel_pml4[PROS_CPU_LOCAL_ALIAS_PML4_INDEX] != 0u ||
        free_after != free_before)
        return -2;

    for (uint64_t page = 0u; page < page_count; ++page) {
        const uint64_t va = PROS_CPU_LOCAL_ALIAS_VIRTUAL_BASE +
                            page * PROSENJIT_PAGE_SIZE;
        if (paging_translate_impl(va) != 0u)
            return -3;
    }
    return 0;
}

static int paging_cpu_local_alias_supervisor_page_valid(
    uint64_t virtual_address);

static int canonical_address(uint64_t address) {
    uint64_t upper = address >> 48;
    uint64_t sign = (address >> 47) & 1ULL;
    return sign ? upper == 0xFFFFULL : upper == 0;
}

/* Generic mappers must not allocate the CPU-local alias PML4 slot. */
static int paging_cpu_local_alias_reserved(uint64_t virtual_address) {
    return PML4_INDEX(virtual_address) == CPU_LOCAL_ALIAS_PML4_INDEX;
}

int paging_set_physical_limit(uint64_t exclusive_limit) {
    if (exclusive_limit < (1ULL << 32) ||
        exclusive_limit > (1ULL << 52) ||
        (exclusive_limit & (exclusive_limit - 1u)) != 0u)
        return -1;
    paging_physical_limit = exclusive_limit;
    return 0;
}

uint64_t *paging_kernel_root(void) {
    return kernel_pml4;
}

int paging_switch_kernel(void) {
    if (!kernel_pml4) return -1;
    __asm__ volatile ("mov %0, %%cr3" : : "r"((uint64_t)kernel_pml4) : "memory");
    return 0;
}

static void page_zero(uint64_t *page) {
    for (uint32_t i = 0; i < ENTRIES; ++i) page[i] = 0;
}

static uint64_t *alloc_table(void) {
    uint64_t physical = physical_page_alloc();
    if (physical == 0) return 0;
    uint64_t *table = (uint64_t *)physical;
    page_zero(table);
    return table;
}

static uint64_t *ensure_table(uint64_t *parent, uint32_t index, uint64_t flags) {
    uint64_t entry = parent[index];
    if (entry & PROSENJIT_PAGE_PRESENT) {
        if (entry & LARGE_PAGE_FLAG) return 0;
        if ((flags & PROSENJIT_PAGE_USER) && !(entry & PROSENJIT_PAGE_USER)) return 0;
        if ((flags & PROSENJIT_PAGE_WRITABLE) && !(entry & PROSENJIT_PAGE_WRITABLE)) return 0;
        return (uint64_t *)(entry & PAGE_MASK);
    }

    uint64_t *table = alloc_table();
    if (!table) return 0;
    parent[index] = ((uint64_t)table & PAGE_MASK) | flags | PROSENJIT_PAGE_PRESENT;
    return table;
}

static int paging_map_page_internal(uint64_t virtual_address,
                                      uint64_t physical_address,
                                      uint64_t flags, int allow_mmio,
                                      int allow_cpu_local_alias) {
    uint64_t allowed = PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_USER |
                       PROSENJIT_PAGE_NX;
    if (allow_mmio)
        allowed |= PROSENJIT_PAGE_WRITE_THROUGH |
                   PROSENJIT_PAGE_CACHE_DISABLE;
    if (!kernel_pml4 ||
        (virtual_address & 0xFFFULL) != 0 ||
        (physical_address & 0xFFFULL) != 0)
        return -1;
    if (!canonical_address(virtual_address) ||
        (paging_cpu_local_alias_reserved(virtual_address) &&
         (!allow_cpu_local_alias ||
          virtual_address < PROS_CPU_LOCAL_ALIAS_VIRTUAL_BASE ||
          virtual_address >= PROS_CPU_LOCAL_ALIAS_VIRTUAL_LIMIT)) ||
        (!paging_cpu_local_alias_reserved(virtual_address) &&
         allow_cpu_local_alias) ||
        (allow_mmio ? (physical_address & ~PAGE_MASK) != 0 :
                      physical_address >= PROSENJIT_PHYS_LIMIT) ||
        (flags & ~allowed) != 0)
        return -1;

    uint64_t table_flags = PROSENJIT_PAGE_WRITABLE;
    if (flags & PROSENJIT_PAGE_USER) table_flags |= PROSENJIT_PAGE_USER;

    uint32_t pml4_index = PML4_INDEX(virtual_address);
    uint32_t pdpt_index = PDPT_INDEX(virtual_address);
    uint32_t pd_index = PD_INDEX(virtual_address);
    uint64_t old_pml4e = kernel_pml4[pml4_index];
    uint64_t *pdpt = ensure_table(kernel_pml4, pml4_index, table_flags);
    if (!pdpt) return -1;
    int created_pdpt = !(old_pml4e & PROSENJIT_PAGE_PRESENT);

    uint64_t old_pdpte = pdpt[pdpt_index];
    uint64_t *pd = ensure_table(pdpt, pdpt_index, table_flags);
    if (!pd) {
        if (created_pdpt) {
            physical_page_free((uint64_t)(uintptr_t)pdpt);
            kernel_pml4[pml4_index] = 0;
        }
        return -1;
    }
    int created_pd = !(old_pdpte & PROSENJIT_PAGE_PRESENT);

    uint64_t old_pde = pd[pd_index];
    uint64_t *pt = ensure_table(pd, pd_index, table_flags);
    if (!pt) {
        if (created_pd) {
            physical_page_free((uint64_t)(uintptr_t)pd);
            pdpt[pdpt_index] = 0;
        }
        if (created_pdpt) {
            physical_page_free((uint64_t)(uintptr_t)pdpt);
            kernel_pml4[pml4_index] = 0;
        }
        return -1;
    }
    int created_pt = !(old_pde & PROSENJIT_PAGE_PRESENT);

    if (pt[PT_INDEX(virtual_address)] & PROSENJIT_PAGE_PRESENT) {
        if (created_pt) {
            physical_page_free((uint64_t)(uintptr_t)pt);
            pd[pd_index] = 0;
        }
        if (created_pd) {
            physical_page_free((uint64_t)(uintptr_t)pd);
            pdpt[pdpt_index] = 0;
        }
        if (created_pdpt) {
            physical_page_free((uint64_t)(uintptr_t)pdpt);
            kernel_pml4[pml4_index] = 0;
        }
        return -2;
    }

    pt[PT_INDEX(virtual_address)] = (physical_address & PAGE_MASK) |
                                    (flags & (PROSENJIT_PAGE_WRITABLE |
                                              PROSENJIT_PAGE_USER |
                                              PROSENJIT_PAGE_NX |
                                              PROSENJIT_PAGE_WRITE_THROUGH |
                                              PROSENJIT_PAGE_CACHE_DISABLE)) |
                                    PROSENJIT_PAGE_PRESENT;
    __asm__ volatile ("invlpg (%0)" : : "r"(virtual_address) : "memory");
    return 0;
}

static int paging_map_page_impl(uint64_t virtual_address, uint64_t physical_address,
                    uint64_t flags) {
    return paging_map_page_internal(virtual_address, physical_address, flags, 0, 0);
}

static int paging_map_mmio_region_impl(uint64_t physical_address, uint64_t length,
                           uint64_t *virtual_address) {
    uint64_t offset, aligned_physical, span, rounded_span;
    uint64_t virtual_base, pages, mapped = 0u;

    if (!kernel_pml4 || !virtual_address || length == 0u)
        return -1;
    const uint64_t pte_physical_limit = PAGE_MASK + PROSENJIT_PAGE_SIZE;
    if (paging_physical_limit == 0u ||
        physical_address >= paging_physical_limit ||
        length - 1u > (paging_physical_limit - 1u) - physical_address ||
        physical_address >= pte_physical_limit ||
        length - 1u > (pte_physical_limit - 1u) - physical_address)
        return -1;

    offset = physical_address & 0xFFFu;
    aligned_physical = physical_address & ~0xFFFULL;
    if (length > UINT64_MAX - offset)
        return -1;
    span = offset + length;
    if (span > UINT64_MAX - 0xFFFu)
        return -1;
    rounded_span = (span + 0xFFFu) & ~0xFFFULL;
    pages = rounded_span / PROSENJIT_PAGE_SIZE;

    if (mmio_next_virtual == 0u)
        mmio_next_virtual = MMIO_VIRTUAL_BASE;
    virtual_base = (mmio_next_virtual + 0xFFFu) & ~0xFFFULL;
    if (virtual_base >= MMIO_VIRTUAL_LIMIT ||
        rounded_span > MMIO_VIRTUAL_LIMIT - virtual_base)
        return -1;

    while (mapped < pages) {
        int rc = paging_map_page_internal(
            virtual_base + mapped * PROSENJIT_PAGE_SIZE,
            aligned_physical + mapped * PROSENJIT_PAGE_SIZE,
            PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX |
                PROSENJIT_PAGE_WRITE_THROUGH |
                PROSENJIT_PAGE_CACHE_DISABLE,
            1, 0);
        if (rc != 0) {
            while (mapped != 0u) {
                --mapped;
                paging_unmap_page_impl(virtual_base +
                                  mapped * PROSENJIT_PAGE_SIZE);
            }
            return rc;
        }
        ++mapped;
    }

    mmio_next_virtual = virtual_base + rounded_span;
    *virtual_address = virtual_base + offset;
    return 0;
}

static int paging_map_ram_region_impl(uint64_t physical_address, uint64_t length,
                          uint64_t *virtual_address)
{
    uint64_t offset, aligned_physical, span, rounded_span;
    uint64_t virtual_base, pages, mapped = 0u;

    if (!kernel_pml4 || !virtual_address || length == 0u ||
        paging_physical_limit == 0u ||
        physical_address >= paging_physical_limit ||
        length - 1u > (paging_physical_limit - 1u) - physical_address ||
        physical_address >= PAGE_MASK + PROSENJIT_PAGE_SIZE ||
        length - 1u > (PAGE_MASK + PROSENJIT_PAGE_SIZE - 1u) -
                      physical_address)
        return -1;

    offset = physical_address & 0xFFFu;
    aligned_physical = physical_address & ~0xFFFULL;
    if (length > UINT64_MAX - offset)
        return -1;
    span = offset + length;
    if (span > UINT64_MAX - 0xFFFu)
        return -1;
    rounded_span = (span + 0xFFFu) & ~0xFFFULL;
    pages = rounded_span / PROSENJIT_PAGE_SIZE;

    if (firmware_next_virtual == 0u)
        firmware_next_virtual = FIRMWARE_VIRTUAL_BASE;
    virtual_base = (firmware_next_virtual + 0xFFFu) & ~0xFFFULL;
    if (virtual_base >= FIRMWARE_VIRTUAL_LIMIT ||
        rounded_span > FIRMWARE_VIRTUAL_LIMIT - virtual_base)
        return -1;

    while (mapped < pages) {
        /* No PCD/PWT bits: ACPI reclaim/NVS memory is read as WB RAM. */
        int rc = paging_map_page_internal(
            virtual_base + mapped * PROSENJIT_PAGE_SIZE,
            aligned_physical + mapped * PROSENJIT_PAGE_SIZE,
            PROSENJIT_PAGE_NX, 1, 0);
        if (rc != 0) {
            while (mapped != 0u) {
                --mapped;
                paging_unmap_page_impl(virtual_base +
                                  mapped * PROSENJIT_PAGE_SIZE);
            }
            return rc;
        }
        ++mapped;
    }

    firmware_next_virtual = virtual_base + rounded_span;
    *virtual_address = virtual_base + offset;
    return 0;
}

static void paging_unmap_ram_region_impl(uint64_t virtual_address, uint64_t length)
{
    uint64_t offset, span, rounded_span, virtual_base;
    if (length == 0u || virtual_address < FIRMWARE_VIRTUAL_BASE ||
        virtual_address >= FIRMWARE_VIRTUAL_LIMIT)
        return;
    offset = virtual_address & 0xFFFu;
    virtual_base = virtual_address & ~0xFFFULL;
    if (length > UINT64_MAX - offset)
        return;
    span = offset + length;
    if (span > UINT64_MAX - 0xFFFu)
        return;
    rounded_span = (span + 0xFFFu) & ~0xFFFULL;
    if (rounded_span > FIRMWARE_VIRTUAL_LIMIT - virtual_base)
        return;
    for (uint64_t offset_pages = 0u;
         offset_pages < rounded_span;
         offset_pages += PROSENJIT_PAGE_SIZE)
        paging_unmap_page_impl(virtual_base + offset_pages);
}

static void paging_unmap_mmio_region_impl(uint64_t virtual_address, uint64_t length) {
    uint64_t offset, span, rounded_span, virtual_base;
    if (length == 0u || virtual_address < MMIO_VIRTUAL_BASE ||
        virtual_address >= MMIO_VIRTUAL_LIMIT)
        return;
    offset = virtual_address & 0xFFFu;
    virtual_base = virtual_address & ~0xFFFULL;
    if (length > UINT64_MAX - offset)
        return;
    span = offset + length;
    if (span > UINT64_MAX - 0xFFFu)
        return;
    rounded_span = (span + 0xFFFu) & ~0xFFFULL;
    if (rounded_span > MMIO_VIRTUAL_LIMIT - virtual_base)
        return;
    for (uint64_t offset_pages = 0u;
         offset_pages < rounded_span;
         offset_pages += PROSENJIT_PAGE_SIZE)
        paging_unmap_page_impl(virtual_base + offset_pages);
}

static void paging_unmap_page_internal(uint64_t virtual_address,
                                       int allow_cpu_local_alias) {
    if (!kernel_pml4 || (virtual_address & 0xFFFULL) ||
        !canonical_address(virtual_address) ||
        (paging_cpu_local_alias_reserved(virtual_address) &&
         (!allow_cpu_local_alias ||
          virtual_address < PROS_CPU_LOCAL_ALIAS_VIRTUAL_BASE ||
          virtual_address >= PROS_CPU_LOCAL_ALIAS_VIRTUAL_LIMIT)) ||
        (!paging_cpu_local_alias_reserved(virtual_address) &&
         allow_cpu_local_alias)) return;
    uint64_t pml4e = kernel_pml4[PML4_INDEX(virtual_address)];
    if (!(pml4e & PROSENJIT_PAGE_PRESENT) || (pml4e & LARGE_PAGE_FLAG)) return;
    uint64_t *pdpt = (uint64_t *)(pml4e & PAGE_MASK);
    uint64_t pdpte = pdpt[PDPT_INDEX(virtual_address)];
    if (!(pdpte & PROSENJIT_PAGE_PRESENT) || (pdpte & LARGE_PAGE_FLAG)) return;
    uint64_t *pd = (uint64_t *)(pdpte & PAGE_MASK);
    uint64_t pde = pd[PD_INDEX(virtual_address)];
    if (!(pde & PROSENJIT_PAGE_PRESENT) || (pde & LARGE_PAGE_FLAG)) return;
    uint64_t *pt = (uint64_t *)(pde & PAGE_MASK);
    if (!(pt[PT_INDEX(virtual_address)] & PROSENJIT_PAGE_PRESENT)) return;
    pt[PT_INDEX(virtual_address)] = 0;
    __asm__ volatile ("invlpg (%0)" : : "r"(virtual_address) : "memory");
}

static void paging_unmap_page_impl(uint64_t virtual_address) {
    paging_unmap_page_internal(virtual_address, 0);
}


/*
 * Install one permanent, supervisor-only alias for a validated static BSS
 * object. The alias is intentionally separate from the generic mapper:
 * PML4[448] is reserved, and no caller may remove or repurpose this mapping.
 * APs must remain offline until the mapping has been inherited by new roots.
 */
/*
 * The alias subtree is exclusively owned by the current installation attempt.
 * Validate every table frame against the PMM before dereferencing it, reject
 * nonzero non-present entries and large pages, then reclaim bottom-up.
 */
static int paging_cpu_local_alias_table_entry_valid(uint64_t entry)
{
    if (!(entry & PROSENJIT_PAGE_PRESENT) || (entry & LARGE_PAGE_FLAG))
        return 0;

    const uint64_t physical = entry & PAGE_MASK;
    return physical >= 0x00100000ULL &&
           physical < PROSENJIT_PHYS_LIMIT &&
           physical < paging_physical_limit &&
           physical_page_is_allocated(physical);
}

static int paging_cpu_local_alias_reclaim_empty_hierarchy(void)
{
    const uint64_t pml4e =
        kernel_pml4[PROS_CPU_LOCAL_ALIAS_PML4_INDEX];
    if (pml4e == 0u)
        return 0;
    if (!paging_cpu_local_alias_table_entry_valid(pml4e))
        return -1;

    uint64_t *pdpt = (uint64_t *)(pml4e & PAGE_MASK);
    for (uint32_t i = 0u; i < ENTRIES; ++i) {
        const uint64_t pdpte = pdpt[i];
        if (pdpte == 0u)
            continue;
        if (!paging_cpu_local_alias_table_entry_valid(pdpte))
            return -1;

        uint64_t *pd = (uint64_t *)(pdpte & PAGE_MASK);
        for (uint32_t j = 0u; j < ENTRIES; ++j) {
            const uint64_t pde = pd[j];
            if (pde == 0u)
                continue;
            if (!paging_cpu_local_alias_table_entry_valid(pde))
                return -1;

            uint64_t *pt = (uint64_t *)(pde & PAGE_MASK);
            for (uint32_t k = 0u; k < ENTRIES; ++k) {
                if (pt[k] != 0u)
                    return -1;
            }
        }
    }

    /*
     * The validation pass proved all child tables are PMM-owned and every
     * leaf is exactly zero. Clear each parent pointer before returning the
     * child frame to the allocator, so no live hierarchy points at freed RAM.
     */
    for (uint32_t i = 0u; i < ENTRIES; ++i) {
        const uint64_t pdpte = pdpt[i];
        if (pdpte == 0u)
            continue;

        uint64_t *pd = (uint64_t *)(pdpte & PAGE_MASK);
        for (uint32_t j = 0u; j < ENTRIES; ++j) {
            const uint64_t pde = pd[j];
            if (pde == 0u)
                continue;

            uint64_t *pt = (uint64_t *)(pde & PAGE_MASK);
            pd[j] = 0u;
            physical_page_free(pde & PAGE_MASK);
        }
        pdpt[i] = 0u;
        physical_page_free(pdpte & PAGE_MASK);
    }

    kernel_pml4[PROS_CPU_LOCAL_ALIAS_PML4_INDEX] = 0u;
    physical_page_free(pml4e & PAGE_MASK);
    return 0;
}

static int paging_map_cpu_local_alias_impl(uint64_t physical_page_base,
                                    uint64_t page_count,
                                    uint64_t object_offset,
                                    uint64_t object_address,
                                    uint64_t object_size,
                                    uint64_t bss_start,
                                    uint64_t bss_end,
                                    uint64_t *alias_address,
                                    uint64_t inject_failure_after_pages)
{
    if (!kernel_pml4 || !alias_address || page_count == 0u ||
        (bss_start & (PROSENJIT_PAGE_SIZE - 1u)) != 0u ||
        (bss_end & (PROSENJIT_PAGE_SIZE - 1u)) != 0u ||
        bss_end <= bss_start ||
        (physical_page_base & (PROSENJIT_PAGE_SIZE - 1u)) != 0u ||
        physical_page_base < 0x00100000ULL ||
        physical_page_base >= PROSENJIT_PHYS_LIMIT ||
        physical_page_base >= paging_physical_limit ||
        page_count > (PROSENJIT_PHYS_LIMIT - physical_page_base) /
                         PROSENJIT_PAGE_SIZE ||
        page_count > (paging_physical_limit - physical_page_base) /
                         PROSENJIT_PAGE_SIZE ||
        object_address < bss_start || object_address >= bss_end ||
        object_size == 0u || object_size > bss_end - object_address ||
        physical_page_base !=
            (object_address & ~(PROSENJIT_PAGE_SIZE - 1u)) ||
        object_offset != object_address - physical_page_base ||
        object_offset >= PROSENJIT_PAGE_SIZE ||
        page_count > UINT64_MAX / PROSENJIT_PAGE_SIZE)
        return -1;

    const uint64_t mapped_bytes = page_count * PROSENJIT_PAGE_SIZE;
    if (physical_page_base < bss_start ||
        physical_page_base > bss_end ||
        mapped_bytes > bss_end - physical_page_base ||
        object_offset > mapped_bytes ||
        object_size > mapped_bytes - object_offset ||
        mapped_bytes > PROS_CPU_LOCAL_ALIAS_VIRTUAL_LIMIT -
                           PROS_CPU_LOCAL_ALIAS_VIRTUAL_BASE)
        return -1;

    const uint64_t virtual_page_base = PROS_CPU_LOCAL_ALIAS_VIRTUAL_BASE;
    const uint64_t object_alias = virtual_page_base + object_offset;
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);

    if (kernel_pml4[PROS_CPU_LOCAL_ALIAS_PML4_INDEX] != 0u) {
        pros_ticket_lock_release(&paging_lock, irq);
        return -2;
    }

    uint64_t mapped = 0u;
    int rc = 0;
    while (mapped < page_count) {
        rc = paging_map_page_internal(
            virtual_page_base + mapped * PROSENJIT_PAGE_SIZE,
            physical_page_base + mapped * PROSENJIT_PAGE_SIZE,
            PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX, 0, 1);
        if (rc != 0)
            break;
        ++mapped;
        if (inject_failure_after_pages != UINT64_MAX &&
            mapped == inject_failure_after_pages) {
            rc = -5; /* Deterministic runtime self-test fault injection. */
            break;
        }
    }

    if (rc == 0) {
        for (uint64_t page = 0u; page < page_count; ++page) {
            const uint64_t virtual_page =
                virtual_page_base + page * PROSENJIT_PAGE_SIZE;
            const uint64_t physical_page =
                physical_page_base + page * PROSENJIT_PAGE_SIZE;
            uint64_t flags = 0u;
            if (paging_translate_impl(virtual_page) != physical_page ||
                paging_query_page_impl(virtual_page, &flags) != 0 ||
                (flags & (PROSENJIT_PAGE_PRESENT |
                          PROSENJIT_PAGE_WRITABLE |
                          PROSENJIT_PAGE_NX)) !=
                    (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE |
                     PROSENJIT_PAGE_NX) ||
                (flags & PROSENJIT_PAGE_USER) != 0u ||
                !paging_cpu_local_alias_supervisor_page_valid(virtual_page)) {
                rc = -3;
                break;
            }
        }
        if (rc == 0 &&
            paging_translate_impl(object_alias) !=
                physical_page_base + object_offset)
            rc = -3;
    }

    if (rc != 0) {
        while (mapped != 0u) {
            --mapped;
            paging_unmap_page_internal(
                virtual_page_base + mapped * PROSENJIT_PAGE_SIZE, 1);
        }
        /*
         * PML4[448] was empty before this locked installation attempt, so its
         * subtree is exclusively owned here. Reclaim it only after proving
         * that every leaf is absent; otherwise preserve the hierarchy.
         */
        if (paging_cpu_local_alias_reclaim_empty_hierarchy() != 0)
            rc = -4;
        pros_ticket_lock_release(&paging_lock, irq);
        return rc;
    }

    *alias_address = object_alias;
    pros_ticket_lock_release(&paging_lock, irq);
    return 0;
}

static int paging_cpu_local_alias_supervisor_page_valid(
    uint64_t virtual_address)
{
    if (!kernel_pml4 || virtual_address < PROS_CPU_LOCAL_ALIAS_VIRTUAL_BASE ||
        virtual_address >= PROS_CPU_LOCAL_ALIAS_VIRTUAL_LIMIT)
        return 0;

    uint64_t entry = kernel_pml4[PROS_CPU_LOCAL_ALIAS_PML4_INDEX];
    if (!(entry & PROSENJIT_PAGE_PRESENT) ||
        !(entry & PROSENJIT_PAGE_WRITABLE) ||
        (entry & (PROSENJIT_PAGE_USER | LARGE_PAGE_FLAG)))
        return 0;
    uint64_t *pdpt = (uint64_t *)(entry & PAGE_MASK);

    entry = pdpt[PDPT_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT) ||
        !(entry & PROSENJIT_PAGE_WRITABLE) ||
        (entry & (PROSENJIT_PAGE_USER | LARGE_PAGE_FLAG)))
        return 0;
    uint64_t *pd = (uint64_t *)(entry & PAGE_MASK);

    entry = pd[PD_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT) ||
        !(entry & PROSENJIT_PAGE_WRITABLE) ||
        (entry & (PROSENJIT_PAGE_USER | LARGE_PAGE_FLAG)))
        return 0;
    uint64_t *pt = (uint64_t *)(entry & PAGE_MASK);

    entry = pt[PT_INDEX(virtual_address)];
    return (entry & (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE |
                     PROSENJIT_PAGE_NX)) ==
               (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE |
                PROSENJIT_PAGE_NX) &&
           (entry & PROSENJIT_PAGE_USER) == 0u;
}

static uint64_t paging_translate_impl(uint64_t virtual_address) {
    if (!kernel_pml4 || !canonical_address(virtual_address)) return 0;
    uint64_t entry = kernel_pml4[PML4_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT)) return 0;
    uint64_t *pdpt = (uint64_t *)(entry & PAGE_MASK);
    entry = pdpt[PDPT_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT)) return 0;
    uint64_t *pd = (uint64_t *)(entry & PAGE_MASK);
    entry = pd[PD_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT)) return 0;
    if (entry & LARGE_PAGE_FLAG)
        return (entry & 0x000FFFFFFFE00000ULL) | (virtual_address & 0x1FFFFFULL);
    uint64_t *pt = (uint64_t *)(entry & PAGE_MASK);
    entry = pt[PT_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT)) return 0;
    return (entry & PAGE_MASK) | (virtual_address & 0xFFFULL);
}

extern char __kernel_text_start[];
extern char __kernel_text_end[];
extern char __kernel_rodata_start[];
extern char __kernel_rodata_end[];

static int paging_query_page_impl(uint64_t virtual_address, uint64_t *flags_out) {
    if (!kernel_pml4 || !flags_out || !canonical_address(virtual_address))
        return -1;

    uint64_t entry = kernel_pml4[PML4_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT))
        return -1;
    uint64_t *pdpt = (uint64_t *)(entry & PAGE_MASK);

    entry = pdpt[PDPT_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT))
        return -1;
    uint64_t *pd = (uint64_t *)(entry & PAGE_MASK);

    entry = pd[PD_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT))
        return -1;
    if (entry & LARGE_PAGE_FLAG) {
        *flags_out = entry & (PROSENJIT_PAGE_PRESENT |
                              PROSENJIT_PAGE_WRITABLE |
                              PROSENJIT_PAGE_USER |
                              PROSENJIT_PAGE_NX |
                              PROSENJIT_PAGE_WRITE_THROUGH |
                              PROSENJIT_PAGE_CACHE_DISABLE);
        return 0;
    }

    uint64_t *pt = (uint64_t *)(entry & PAGE_MASK);
    entry = pt[PT_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT))
        return -1;

    *flags_out = entry & (PROSENJIT_PAGE_PRESENT |
                          PROSENJIT_PAGE_WRITABLE |
                          PROSENJIT_PAGE_USER |
                          PROSENJIT_PAGE_NX |
                          PROSENJIT_PAGE_WRITE_THROUGH |
                          PROSENJIT_PAGE_CACHE_DISABLE);
    return 0;
}

static int map_identity_4k(uint64_t virtual_address, uint64_t physical_address, uint64_t flags) {
    uint64_t *pdpt = ensure_table(kernel_pml4, PML4_INDEX(virtual_address),
                                   PROSENJIT_PAGE_WRITABLE);
    if (!pdpt) return -1;
    uint64_t *pd = ensure_table(pdpt, PDPT_INDEX(virtual_address),
                                PROSENJIT_PAGE_WRITABLE);
    if (!pd) return -1;
    uint64_t *pt = ensure_table(pd, PD_INDEX(virtual_address),
                                PROSENJIT_PAGE_WRITABLE);
    if (!pt) return -1;
    pt[PT_INDEX(virtual_address)] = (physical_address & PAGE_MASK) |
                                    PROSENJIT_PAGE_PRESENT |
                                    (flags & (PROSENJIT_PAGE_WRITABLE |
                                              PROSENJIT_PAGE_NX));
    return 0;
}

static int map_identity_range(uint64_t start, uint64_t end, uint64_t flags) {
    if (start >= end || end > UINT64_MAX - (PROSENJIT_PAGE_SIZE - 1ULL))
        return -1;
    start &= ~0xFFFULL;
    end = (end + PROSENJIT_PAGE_SIZE - 1ULL) & ~(PROSENJIT_PAGE_SIZE - 1ULL);
    if (start >= end || end > PROSENJIT_PHYS_LIMIT)
        return -1;
    for (uint64_t address = start; address < end; address += PROSENJIT_PAGE_SIZE) {
        if (map_identity_4k(address, address, flags) != 0) return -1;
    }
    return 0;
}

int paging_init(void) {
    kernel_pml4 = alloc_table();
    if (!kernel_pml4) return -1;

    uint64_t *pdpt = alloc_table();
    if (!pdpt) return -1;
    kernel_pml4[0] = ((uint64_t)pdpt & PAGE_MASK) |
                     PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE;

    /*
     * Replace the bootstrap 2 MiB identity mapping with 4 KiB mappings.
     * All identity-mapped pages default to writable + NX. Kernel text is
     * subsequently changed to read/execute only, giving the kernel a
     * section-aware W^X foundation.
     */
    if (map_identity_range(0, PROSENJIT_PHYS_LIMIT,
                           PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0)
        return -1;

    /*
     * Thread-stack virtual slots live below PML4[256], PDPT[32]. Establish
     * this supervisor-only hierarchy before address spaces copy the kernel
     * PML4[256] entry, so later stack mappings are shared by every process.
     */
    uint64_t *kernel_high_pdpt =
        ensure_table(kernel_pml4, 256u, PROSENJIT_PAGE_WRITABLE);
    if (!kernel_high_pdpt ||
        !ensure_table(kernel_high_pdpt, 32u, PROSENJIT_PAGE_WRITABLE))
        return -1;

    uint64_t text_start = (uint64_t)(uintptr_t)__kernel_text_start;
    uint64_t text_end = (uint64_t)(uintptr_t)__kernel_text_end;
    if (map_identity_range(text_start, text_end, 0) != 0) return -1;

    uint64_t rodata_start = (uint64_t)(uintptr_t)__kernel_rodata_start;
    uint64_t rodata_end = (uint64_t)(uintptr_t)__kernel_rodata_end;
    if (map_identity_range(rodata_start, rodata_end, PROSENJIT_PAGE_NX) != 0)
        return -1;

    /* BSS contains bootstrap stacks and other mutable kernel state. Keep it supervisor-writable. */
    uint64_t bss_start = (uint64_t)(uintptr_t)__kernel_bss_start;
    uint64_t bss_end = (uint64_t)(uintptr_t)__kernel_bss_end;
    if (map_identity_range(bss_start, bss_end,
                           PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0)
        return -1;

    /*
     * The bootstrap and IST stacks must remain mapped after CR3 switches.
     * Map them explicitly as supervisor RW + NX. Keep the linker symbols as
     * integer addresses before doing end-1 arithmetic so -Warray-bounds does
     * not treat stack_top as an actual C array object.
     */
    uint64_t stack_start = (uint64_t)(uintptr_t)stack_bottom;
    uint64_t stack_end = (uint64_t)(uintptr_t)stack_top;
    uint64_t ist1_start = (uint64_t)(uintptr_t)ist1_stack_bottom;
    uint64_t ist1_end = (uint64_t)(uintptr_t)ist1_stack_top;
    uint64_t ist2_start = (uint64_t)(uintptr_t)ist2_stack_bottom;
    uint64_t ist2_end = (uint64_t)(uintptr_t)ist2_stack_top;

    if (map_identity_range(stack_start, stack_end,
                           PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0 ||
        map_identity_range(ist1_start, ist1_end,
                           PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0 ||
        map_identity_range(ist2_start, ist2_end,
                           PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0)
        return -1;

    uint64_t test_page = physical_page_alloc();
    if (!test_page) return -1;
    if (paging_map_page(PROSENJIT_KERNEL_TEST_VA, test_page,
                        PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX)) {
        physical_page_free(test_page);
        return -1;
    }

    if (stack_end <= stack_start || ist1_end <= ist1_start ||
        ist2_end <= ist2_start ||
        paging_translate_impl(stack_end - 1u) == 0 ||
        paging_translate_impl(ist1_end - 1u) == 0 ||
        paging_translate_impl(ist2_end - 1u) == 0) {
        paging_unmap_page_impl(PROSENJIT_KERNEL_TEST_VA);
        physical_page_free(test_page);
        return -1;
    }

    __asm__ volatile ("mov %0, %%cr3" : : "r"((uint64_t)kernel_pml4) : "memory");
    paging_unmap_page_impl(PROSENJIT_KERNEL_TEST_VA);
    if (paging_translate_impl(PROSENJIT_KERNEL_TEST_VA) != 0) {
        physical_page_free(test_page);
        return -1;
    }
    physical_page_free(test_page);
    return 0;
}


int paging_selftest(void) {
    static const uint64_t va = PROSENJIT_KERNEL_TEST_VA + 0x1000ULL;
    uint64_t physical = physical_page_alloc();
    if (!physical) return -1;

    if (paging_map_page(va, physical, PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0) {
        physical_page_free(physical);
        return -2;
    }

    uint64_t translated = paging_translate(va);
    uint64_t flags = 0;
    if (translated != physical || paging_query_page(va, &flags) != 0 ||
        !(flags & PROSENJIT_PAGE_PRESENT) ||
        !(flags & PROSENJIT_PAGE_WRITABLE) ||
        !(flags & PROSENJIT_PAGE_NX)) {
        paging_unmap_page(va);
        physical_page_free(physical);
        return -3;
    }

    /* A second mapping must never silently replace an existing live PTE. */
    if (paging_map_page(va, physical, PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) == 0) {
        paging_unmap_page(va);
        physical_page_free(physical);
        return -4;
    }

    paging_unmap_page(va);
    if (paging_translate(va) != 0 || paging_query_page(va, &flags) == 0) {
        physical_page_free(physical);
        return -5;
    }

    physical_page_free(physical);

    /* MMIO mappings must preserve the physical offset and be uncached. */
    uint64_t mmio_page = physical_page_alloc();
    uint64_t mmio_va = 0u;
    if (!mmio_page ||
        paging_map_mmio_region(mmio_page + 0x80u, 0x800u, &mmio_va) != 0) {
        if (mmio_page) physical_page_free(mmio_page);
        return -8;
    }
    if ((mmio_va & 0xFFFu) != 0x80u ||
        paging_translate(mmio_va) != mmio_page + 0x80u ||
        paging_query_page(mmio_va, &flags) != 0 ||
        !(flags & PROSENJIT_PAGE_CACHE_DISABLE) ||
        !(flags & PROSENJIT_PAGE_WRITE_THROUGH)) {
        paging_unmap_mmio_region(mmio_va, 0x800u);
        physical_page_free(mmio_page);
        return -9;
    }
    paging_unmap_mmio_region(mmio_va, 0x800u);
    if (paging_translate(mmio_va) != 0u) {
        physical_page_free(mmio_page);
        return -10;
    }
    physical_page_free(mmio_page);

    /* Firmware ACPI tables may live above the 1-GiB bootstrap identity map.
     * Their temporary alias must be WB, read-only, and NX (not device-UC). */
    uint64_t firmware_va = 0u;
    if (paging_map_ram_region(0x100000080ULL, 0x800u, &firmware_va) != 0)
        return -16;
    if (paging_translate(firmware_va) != 0x100000080ULL ||
        paging_query_page(firmware_va, &flags) != 0 ||
        !(flags & PROSENJIT_PAGE_NX) ||
        (flags & (PROSENJIT_PAGE_WRITABLE |
                  PROSENJIT_PAGE_CACHE_DISABLE |
                  PROSENJIT_PAGE_WRITE_THROUGH)) != 0u) {
        paging_unmap_ram_region(firmware_va, 0x800u);
        return -17;
    }
    paging_unmap_ram_region(firmware_va, 0x800u);
    if (paging_translate(firmware_va) != 0u)
        return -18;

    /* PCI MMIO BARs commonly live above the allocator's 1-GiB RAM window. */
    if (paging_map_mmio_region(0x100000080ULL, 0x800u, &mmio_va) != 0)
        return -11;
    if (paging_translate(mmio_va) != 0x100000080ULL) {
        paging_unmap_mmio_region(mmio_va, 0x800u);
        return -11;
    }
    paging_unmap_mmio_region(mmio_va, 0x800u);
    if (paging_translate(mmio_va) != 0u)
        return -12;

    /*
     * The exclusive CPU physical limit must reject both an address starting
     * at the boundary and a range whose final byte crosses that boundary.
     * These checks must not create partial page-table mappings.
     */
    if (paging_physical_limit == 0u ||
        paging_map_mmio_region(paging_physical_limit, 1u, &mmio_va) == 0)
        return -13;
    if (paging_physical_limit < 2u ||
        paging_map_mmio_region(paging_physical_limit - 1u, 2u,
                               &mmio_va) == 0)
        return -14;

    /* The x86-64 PTE address field is independently capped at 52 bits. */
    if (paging_map_mmio_region(PAGE_MASK + PROSENJIT_PAGE_SIZE, 1u,
                               &mmio_va) == 0)
        return -15;

    if (paging_map_page(0x0000800000000000ULL, physical,
                         PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) == 0)
        return -6;
    if (paging_map_page(PROSENJIT_KERNEL_TEST_VA, PROSENJIT_PHYS_LIMIT,
                        PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) == 0)
        return -7;

    /* PML4[448] is exclusively reserved for the future CPU-local alias.
     * Neither the first nor last page may be claimed by generic mappings,
     * and rejected attempts must not allocate a top-level page-table entry. */
    uint64_t *kernel_root = paging_kernel_root();
    const uint64_t cpu_alias_first = CPU_LOCAL_ALIAS_VIRTUAL_BASE;
    const uint64_t cpu_alias_last = CPU_LOCAL_ALIAS_VIRTUAL_LIMIT -
                                    PROSENJIT_PAGE_SIZE;
    if (!kernel_root || kernel_root[CPU_LOCAL_ALIAS_PML4_INDEX] != 0u ||
        paging_map_page(cpu_alias_first, physical,
                        PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) == 0 ||
        paging_map_page(cpu_alias_last, physical,
                        PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) == 0 ||
        paging_translate(cpu_alias_first) != 0u ||
        paging_translate(cpu_alias_last) != 0u ||
        paging_query_page(cpu_alias_first, &flags) == 0 ||
        paging_query_page(cpu_alias_last, &flags) == 0 ||
        kernel_root[CPU_LOCAL_ALIAS_PML4_INDEX] != 0u)
        return -19;
    paging_unmap_page(cpu_alias_first);
    paging_unmap_page(cpu_alias_last);
    if (kernel_root[CPU_LOCAL_ALIAS_PML4_INDEX] != 0u)
        return -20;

    return 0;
}

/*
 * Public page-table API. All runtime table walks and mutations share one
 * cross-CPU ticket lock. Local IF is saved by the lock so interrupt handlers
 * cannot recursively acquire it on the same CPU. This does NOT provide TLB
 * shootdown: unmap remains BSP-only until remote invalidation/ack exists.
 */
int paging_map_page(uint64_t va, uint64_t pa, uint64_t flags) {
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    int rc = paging_map_page_impl(va, pa, flags);
    pros_ticket_lock_release(&paging_lock, irq);
    return rc;
}

int paging_map_mmio_region(uint64_t pa, uint64_t length, uint64_t *va) {
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    int rc = paging_map_mmio_region_impl(pa, length, va);
    pros_ticket_lock_release(&paging_lock, irq);
    return rc;
}

int paging_map_ram_region(uint64_t pa, uint64_t length, uint64_t *va) {
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    int rc = paging_map_ram_region_impl(pa, length, va);
    pros_ticket_lock_release(&paging_lock, irq);
    return rc;
}

void paging_unmap_page(uint64_t va) {
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    paging_unmap_page_impl(va);
    pros_ticket_lock_release(&paging_lock, irq);
}

void paging_unmap_mmio_region(uint64_t va, uint64_t length) {
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    paging_unmap_mmio_region_impl(va, length);
    pros_ticket_lock_release(&paging_lock, irq);
}

void paging_unmap_ram_region(uint64_t va, uint64_t length) {
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    paging_unmap_ram_region_impl(va, length);
    pros_ticket_lock_release(&paging_lock, irq);
}

uint64_t paging_translate(uint64_t va) {
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    uint64_t result = paging_translate_impl(va);
    pros_ticket_lock_release(&paging_lock, irq);
    return result;
}

int paging_query_page(uint64_t va, uint64_t *flags) {
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    int rc = paging_query_page_impl(va, flags);
    pros_ticket_lock_release(&paging_lock, irq);
    return rc;
}

