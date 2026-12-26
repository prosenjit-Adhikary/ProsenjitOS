#include "address_space.h"
#include "memory.h"
#include "paging.h"
#include "heap.h"
#include "ticket_lock.h"
#ifndef PROSENJIT_HOST_TEST
#include "kernel_cpu.h"
#include "cpu_local.h"
#endif

struct pros_owned_page {
    uint64_t virtual_address;
    uint64_t physical_address;
    struct pros_owned_page *next;
};

#define PAGE_MASK 0x000FFFFFFFFFF000ULL
#define ENTRIES 512u
#define PT_INDEX(va) (((va) >> 12) & 0x1FFu)
#define PD_INDEX(va) (((va) >> 21) & 0x1FFu)
#define PDPT_INDEX(va) (((va) >> 30) & 0x1FFu)
#define PML4_INDEX(va) (((va) >> 39) & 0x1FFu)
#define LARGE_PAGE_FLAG (1ULL << 7)
#define USER_MIN_VA PROSENJIT_USER_CODE_VA

extern int paging_copy_kernel_root_entries(uint64_t *destination);

static int address_space_current_cpu_id(uint32_t *cpu_id_out)
{
    if (!cpu_id_out)
        return -1;
#ifdef PROSENJIT_HOST_TEST
    return -1;
#else
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu || cpu->logical_id >= 64u ||
        __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 1u)
        return -1;
    *cpu_id_out = cpu->logical_id;
    return 0;
#endif
}

/*
 * A failed/ambiguous shootdown quarantines this root until every resident
 * CPU has switched away. Once the mask reaches zero, the CR3 transition on
 * each CPU has flushed its prior non-PCID translations and the root can be
 * safely reused or destroyed.
 */
static int address_space_mutation_allowed_locked(
    struct pros_address_space *space)
{
    const uint64_t active =
        __atomic_load_n(&space->active_cpu_mask, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&space->tlb_quarantined, __ATOMIC_ACQUIRE) != 0u) {
        if (active != 0u)
            return 0;
        __atomic_store_n(&space->tlb_quarantined, 0u, __ATOMIC_RELEASE);
    }
    return 1;
}

static int address_space_tlb_shootdown(uint64_t active_mask,
                                       uint64_t virtual_address)
{
#ifdef PROSENJIT_HOST_TEST
    (void)active_mask;
    (void)virtual_address;
    return 0;
#else
    return kernel_tlb_shootdown_mask(active_mask, virtual_address);
#endif
}

static void zero_page(uint64_t *page) {
    for (uint32_t i = 0; i < ENTRIES; ++i) page[i] = 0;
}

static int user_va_valid(uint64_t virtual_address) {
    return virtual_address >= USER_MIN_VA &&
           virtual_address < 0x0000800000000000ULL &&
           (virtual_address & 0xFFFULL) == 0;
}

static int physical_already_mapped(const struct pros_address_space *space,
                                   uint64_t physical_address) {
    if (!space || !space->root) return 1;
    for (uint32_t pml4 = 1; pml4 < 256; ++pml4) {
        uint64_t pml4e = space->root[pml4];
        if (!(pml4e & PROSENJIT_PAGE_PRESENT) || (pml4e & LARGE_PAGE_FLAG)) continue;
        uint64_t *pdpt = (uint64_t *)(uintptr_t)(pml4e & PAGE_MASK);
        for (uint32_t pdpti = 0; pdpti < ENTRIES; ++pdpti) {
            uint64_t pdpte = pdpt[pdpti];
            if (!(pdpte & PROSENJIT_PAGE_PRESENT) || (pdpte & LARGE_PAGE_FLAG)) continue;
            uint64_t *pd = (uint64_t *)(uintptr_t)(pdpte & PAGE_MASK);
            for (uint32_t pdi = 0; pdi < ENTRIES; ++pdi) {
                uint64_t pde = pd[pdi];
                if (!(pde & PROSENJIT_PAGE_PRESENT) || (pde & LARGE_PAGE_FLAG)) continue;
                uint64_t *pt = (uint64_t *)(uintptr_t)(pde & PAGE_MASK);
                for (uint32_t pti = 0; pti < ENTRIES; ++pti) {
                    uint64_t pte = pt[pti];
                    if ((pte & PROSENJIT_PAGE_PRESENT) &&
                        (pte & PAGE_MASK) == physical_address)
                        return 1;
                }
            }
        }
    }
    return 0;
}

static int table_empty(const uint64_t *table) {
    if (!table) return 1;
    for (uint32_t i = 0; i < ENTRIES; ++i)
        if (table[i] & PROSENJIT_PAGE_PRESENT)
            return 0;
    return 1;
}

static uint64_t *alloc_table(void) {
    uint64_t physical = physical_page_alloc();
    if (!physical) return 0;
    uint64_t *table = (uint64_t *)(uintptr_t)physical;
    zero_page(table);
    return table;
}

static uint64_t *ensure_table(uint64_t *parent, uint32_t index) {
    uint64_t entry = parent[index];
    if (entry & PROSENJIT_PAGE_PRESENT) {
        if (entry & LARGE_PAGE_FLAG) return 0;
        return (uint64_t *)(uintptr_t)(entry & PAGE_MASK);
    }

    uint64_t *table = alloc_table();
    if (!table) return 0;
    parent[index] = ((uint64_t)(uintptr_t)table & PAGE_MASK) |
                    PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE |
                    PROSENJIT_PAGE_USER;
    return table;
}

int address_space_create(struct pros_address_space *space) {
    if (!space || space->root || space->owned_pages)
        return -1;

    /* Creation is single-owner before publication; never reinitialize a live lock. */
    space->lock = (struct pros_ticket_lock)PROS_TICKET_LOCK_INITIALIZER;
    __atomic_store_n(&space->active_cpu_mask, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&space->tlb_quarantined, 0u, __ATOMIC_RELAXED);
    uint64_t *root = alloc_table();
    if (!root) return -1;

    /*
     * Copy the supervisor kernel mappings under the paging-tree lock. A raw
     * root pointer would let this snapshot race with concurrent page mapping.
     * User slots [1,255] remain zero and are privately owned by this space.
     */
    if (paging_copy_kernel_root_entries(root) != 0) {
        physical_page_free((uint64_t)(uintptr_t)root);
        return -1;
    }

    space->root = root;
    space->owned_pages = 0;
    return 0;
}

static int address_space_map_user_page_impl(struct pros_address_space *space,
                                uint64_t virtual_address,
                                uint64_t physical_address,
                                uint64_t flags) {
    if (!space || !space->root || !user_va_valid(virtual_address)) return -1;
    if ((physical_address & 0xFFFULL) ||
        (physical_address & ~PAGE_MASK) != 0 ||
        physical_address == 0 ||
        physical_address >= PROSENJIT_PHYS_LIMIT ||
        paging_translate(physical_address) != physical_address ||
        !physical_page_is_user_mappable(physical_address) ||
        (flags & ~(PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX)) != 0 ||
        ((flags & PROSENJIT_PAGE_WRITABLE) && !(flags & PROSENJIT_PAGE_NX)))
        return -1;

    uint32_t pml4i = PML4_INDEX(virtual_address);
    uint32_t pdpti = PDPT_INDEX(virtual_address);
    uint32_t pdi = PD_INDEX(virtual_address);
    uint32_t pti = PT_INDEX(virtual_address);
    uint64_t *root = space->root;
    uint64_t old_pml4e = root[pml4i];
    /* Every paging level covering a user mapping must carry USER=1.
     * Never turn an existing supervisor-only hierarchy into a user mapping. */
    if ((old_pml4e & PROSENJIT_PAGE_PRESENT) &&
        (!(old_pml4e & PROSENJIT_PAGE_USER) ||
         (old_pml4e & LARGE_PAGE_FLAG) ||
         ((flags & PROSENJIT_PAGE_WRITABLE) &&
          !(old_pml4e & PROSENJIT_PAGE_WRITABLE))))
        return -1;
    uint64_t *pdpt = ensure_table(root, pml4i);
    if (!pdpt) return -1;
    int created_pdpt = !(old_pml4e & PROSENJIT_PAGE_PRESENT);

    uint64_t old_pdpte = pdpt[pdpti];
    if ((old_pdpte & PROSENJIT_PAGE_PRESENT) &&
        (!(old_pdpte & PROSENJIT_PAGE_USER) ||
         (old_pdpte & LARGE_PAGE_FLAG) ||
         ((flags & PROSENJIT_PAGE_WRITABLE) &&
          !(old_pdpte & PROSENJIT_PAGE_WRITABLE))))
        return -1;
    uint64_t *pd = ensure_table(pdpt, pdpti);
    if (!pd) {
        if (created_pdpt) {
            physical_page_free((uint64_t)(uintptr_t)pdpt);
            root[pml4i] = 0;
        }
        return -1;
    }
    int created_pd = !(old_pdpte & PROSENJIT_PAGE_PRESENT);

    uint64_t old_pde = pd[pdi];
    if ((old_pde & PROSENJIT_PAGE_PRESENT) &&
        (!(old_pde & PROSENJIT_PAGE_USER) ||
         (old_pde & LARGE_PAGE_FLAG) ||
         ((flags & PROSENJIT_PAGE_WRITABLE) &&
          !(old_pde & PROSENJIT_PAGE_WRITABLE))))
        return -1;
    uint64_t *pt = ensure_table(pd, pdi);
    if (!pt) {
        if (created_pd) {
            physical_page_free((uint64_t)(uintptr_t)pd);
            pdpt[pdpti] = 0;
        }
        if (created_pdpt) {
            physical_page_free((uint64_t)(uintptr_t)pdpt);
            root[pml4i] = 0;
        }
        return -1;
    }
    int created_pt = !(old_pde & PROSENJIT_PAGE_PRESENT);

    if (pt[pti] & PROSENJIT_PAGE_PRESENT) {
        if (created_pt) {
            physical_page_free((uint64_t)(uintptr_t)pt);
            pd[pdi] = 0;
        }
        if (created_pd) {
            physical_page_free((uint64_t)(uintptr_t)pd);
            pdpt[pdpti] = 0;
        }
        if (created_pdpt) {
            physical_page_free((uint64_t)(uintptr_t)pdpt);
            root[pml4i] = 0;
        }
        return -1;
    }

    pt[pti] =
        (physical_address & PAGE_MASK) |
        PROSENJIT_PAGE_PRESENT |
        PROSENJIT_PAGE_USER |
        (flags & (PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX));
    return 0;
}

static int address_space_clear_user_mapping(
    struct pros_address_space *space, uint64_t virtual_address,
    uint64_t physical_address)
{
    uint64_t entry;
    if (!space || !space->root)
        return -1;
    entry = space->root[PML4_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT) || (entry & LARGE_PAGE_FLAG))
        return -1;
    uint64_t *pdpt = (uint64_t *)(uintptr_t)(entry & PAGE_MASK);
    entry = pdpt[PDPT_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT) || (entry & LARGE_PAGE_FLAG))
        return -1;
    uint64_t *pd = (uint64_t *)(uintptr_t)(entry & PAGE_MASK);
    entry = pd[PD_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT) || (entry & LARGE_PAGE_FLAG))
        return -1;
    uint64_t *pt = (uint64_t *)(uintptr_t)(entry & PAGE_MASK);
    entry = pt[PT_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT) ||
        (entry & PAGE_MASK) != (physical_address & PAGE_MASK))
        return -1;
    pt[PT_INDEX(virtual_address)] = 0u;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return 0;
}

static void address_space_remove_owned_page(
    struct pros_address_space *space, uint64_t virtual_address)
{
    struct pros_owned_page **link = &space->owned_pages;
    while (*link) {
        if ((*link)->virtual_address == virtual_address) {
            struct pros_owned_page *owned = *link;
            *link = owned->next;
            kfree(owned);
            return;
        }
        link = &(*link)->next;
    }
}

static int address_space_map_user_page_owned_impl(struct pros_address_space *space,
                                      uint64_t virtual_address,
                                      uint64_t physical_address,
                                      uint64_t flags) {
    if (!space || !space->root || !user_va_valid(virtual_address) ||
        (physical_address & 0xFFFULL) ||
        (physical_address & ~PAGE_MASK) != 0 ||
        physical_address == 0 ||
        physical_address >= PROSENJIT_PHYS_LIMIT ||
        paging_translate(physical_address) != physical_address ||
        (flags & ~(PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX)) != 0 ||
        ((flags & PROSENJIT_PAGE_WRITABLE) && !(flags & PROSENJIT_PAGE_NX)))
        return -1;
    if (physical_already_mapped(space, physical_address))
        return -1;
    struct pros_owned_page *owned = (struct pros_owned_page *)kmalloc(sizeof(*owned));
    if (!owned)
        return -1;
    if (address_space_map_user_page_impl(space, virtual_address, physical_address, flags) != 0) {
        kfree(owned);
        return -1;
    }
    owned->virtual_address = virtual_address;
    owned->physical_address = physical_address;
    owned->next = space->owned_pages;
    space->owned_pages = owned;
    return 0;
}

static void destroy_table(uint64_t *table, uint32_t level) {
    if (!table) return;

    for (uint32_t i = 0; i < ENTRIES; ++i) {
        uint64_t entry = table[i];
        if (!(entry & PROSENJIT_PAGE_PRESENT)) continue;
        if (entry & LARGE_PAGE_FLAG) continue;

        uint64_t *child = (uint64_t *)(uintptr_t)(entry & PAGE_MASK);
        if (level > 1) {
            destroy_table(child, level - 1);
            physical_page_free((uint64_t)(uintptr_t)child);
        }
        /* At level 1, entries are leaf mappings; their physical pages
         * are owned by the caller and are intentionally not freed here. */
    }
}

struct address_space_unmap_plan {
    uint64_t *pdpt;
    uint64_t *pd;
    uint64_t *pt;
    uint32_t pdpti;
    uint32_t pdi;
    uint32_t pti;
    uint32_t pml4i;
    uint64_t physical;
};

/* Clear only the leaf PTE. Page-table pages and ownership metadata remain
 * intact until every resident CPU acknowledges the invalidation. */
static int address_space_unmap_user_page_begin(
    struct pros_address_space *space, uint64_t virtual_address,
    struct address_space_unmap_plan *plan)
{
    uint64_t entry;
    if (!space || !space->root || !plan ||
        !user_va_valid(virtual_address))
        return -1;

    entry = space->root[PML4_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT) ||
        !(entry & PROSENJIT_PAGE_USER) || (entry & LARGE_PAGE_FLAG))
        return -1;
    plan->pdpt = (uint64_t *)(uintptr_t)(entry & PAGE_MASK);

    entry = plan->pdpt[PDPT_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT) ||
        !(entry & PROSENJIT_PAGE_USER) || (entry & LARGE_PAGE_FLAG))
        return -1;
    plan->pd = (uint64_t *)(uintptr_t)(entry & PAGE_MASK);

    entry = plan->pd[PD_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT) ||
        !(entry & PROSENJIT_PAGE_USER) || (entry & LARGE_PAGE_FLAG))
        return -1;
    plan->pt = (uint64_t *)(uintptr_t)(entry & PAGE_MASK);

    entry = plan->pt[PT_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT) ||
        !(entry & PROSENJIT_PAGE_USER))
        return -1;

    plan->physical = entry & PAGE_MASK;
    plan->pml4i = PML4_INDEX(virtual_address);
    plan->pdpti = PDPT_INDEX(virtual_address);
    plan->pdi = PD_INDEX(virtual_address);
    plan->pti = PT_INDEX(virtual_address);
    plan->pt[plan->pti] = 0u;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return 0;
}

/* Called only after local and every remote TLB has acknowledged. */
static void address_space_unmap_user_page_finish(
    struct pros_address_space *space,
    const struct address_space_unmap_plan *plan,
    uint64_t *physical_address_out)
{
    struct pros_owned_page **link = &space->owned_pages;
    while (*link) {
        if ((*link)->virtual_address ==
            (((uint64_t)plan->pml4i << 39) |
             ((uint64_t)plan->pdpti << 30) |
             ((uint64_t)plan->pdi << 21) |
             ((uint64_t)plan->pti << 12))) {
            struct pros_owned_page *owned = *link;
            *link = owned->next;
            kfree(owned);
            break;
        }
        link = &(*link)->next;
    }

    if (table_empty(plan->pt)) {
        plan->pd[plan->pdi] = 0u;
        physical_page_free((uint64_t)(uintptr_t)plan->pt);
    }
    if (table_empty(plan->pd)) {
        plan->pdpt[plan->pdpti] = 0u;
        physical_page_free((uint64_t)(uintptr_t)plan->pd);
    }
    if (table_empty(plan->pdpt)) {
        space->root[plan->pml4i] = 0u;
        physical_page_free((uint64_t)(uintptr_t)plan->pdpt);
    }
    if (physical_address_out)
        *physical_address_out = plan->physical;
}

static int address_space_unmap_user_page_impl(
    struct pros_address_space *space, uint64_t virtual_address,
    uint64_t *physical_address_out)
{
    struct address_space_unmap_plan plan;
    const uint64_t active = __atomic_load_n(&space->active_cpu_mask,
                                             __ATOMIC_ACQUIRE);
    if (address_space_unmap_user_page_begin(space, virtual_address,
                                             &plan) != 0)
        return -1;

    if (address_space_tlb_shootdown(active, virtual_address) != 0) {
        /* The PTE is absent, but a remote CPU may still hold the old
         * translation. Keep the physical frame, ownership metadata and all
         * page-table levels; prohibit reuse until all CPUs leave this root. */
        __atomic_store_n(&space->tlb_quarantined, 1u, __ATOMIC_RELEASE);
        return -5;
    }

    address_space_unmap_user_page_finish(space, &plan,
                                          physical_address_out);
    return 0;
}

static int address_space_destroy_impl(struct pros_address_space *space) {
    if (!space || !space->root)
        return -1;

    if (__atomic_load_n(&space->active_cpu_mask, __ATOMIC_ACQUIRE) != 0u)
        return -3;

    /*
     * Never free page tables currently loaded in CR3. Residency is checked
     * separately so a remote CPU cannot be hidden by this BSP-local check.
     */
    uint64_t current_cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(current_cr3) : : "memory");
    uint64_t *root = space->root;
    if ((current_cr3 & PAGE_MASK) ==
        ((uint64_t)(uintptr_t)root & PAGE_MASK))
        return -2;

    struct pros_owned_page *owned = space->owned_pages;
    /* Make the object unreachable before releasing the lock. */
    space->root = 0;
    space->owned_pages = 0;

    /*
     * PML4[0] and PML4[256..511] are shared kernel mappings. Only user
     * PML4[1..255] is recursively owned by this address space.
     */
    for (uint32_t i = 1; i < 256; ++i) {
        uint64_t entry = root[i];
        if (!(entry & PROSENJIT_PAGE_PRESENT) ||
            (entry & LARGE_PAGE_FLAG))
            continue;
        uint64_t *pdpt = (uint64_t *)(uintptr_t)(entry & PAGE_MASK);
        destroy_table(pdpt, 3);
        physical_page_free((uint64_t)(uintptr_t)pdpt);
    }

    while (owned) {
        struct pros_owned_page *next = owned->next;
        physical_page_free(owned->physical_address);
        kfree(owned);
        owned = next;
    }
    physical_page_free((uint64_t)(uintptr_t)root);
    return 0;
}

int address_space_cpu_enter(struct pros_address_space *space,
                            uint32_t logical_cpu_id)
{
    if (!space || logical_cpu_id >= 64u)
        return -1;
    uint32_t caller_id;
    if (address_space_current_cpu_id(&caller_id) != 0 ||
        caller_id != logical_cpu_id)
        return -4;

    uint64_t irq = pros_ticket_lock_acquire(&space->lock);
    const uint64_t active =
        __atomic_load_n(&space->active_cpu_mask, __ATOMIC_ACQUIRE);
    if (!space->root) {
        pros_ticket_lock_release(&space->lock, irq);
        return -1;
    }
    if (__atomic_load_n(&space->tlb_quarantined, __ATOMIC_ACQUIRE) != 0u) {
        if (active != 0u) {
            pros_ticket_lock_release(&space->lock, irq);
            return -5;
        }
        __atomic_store_n(&space->tlb_quarantined, 0u, __ATOMIC_RELEASE);
    }
    __atomic_fetch_or(&space->active_cpu_mask, 1ULL << logical_cpu_id,
                      __ATOMIC_RELEASE);
    pros_ticket_lock_release(&space->lock, irq);
    return 0;
}

int address_space_cpu_leave(struct pros_address_space *space,
                            uint32_t logical_cpu_id)
{
    if (!space || logical_cpu_id >= 64u)
        return -1;
    uint32_t caller_id;
    if (address_space_current_cpu_id(&caller_id) != 0 ||
        caller_id != logical_cpu_id)
        return -4;

    uint64_t irq = pros_ticket_lock_acquire(&space->lock);
    uint64_t mask = 1ULL << logical_cpu_id;
    uint64_t active = __atomic_load_n(&space->active_cpu_mask,
                                      __ATOMIC_ACQUIRE);
    if (!(active & mask)) {
        pros_ticket_lock_release(&space->lock, irq);
        return -2;
    }
    uint64_t current_cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(current_cr3) : : "memory");
    if (space->root &&
        (current_cr3 & PAGE_MASK) ==
        ((uint64_t)(uintptr_t)space->root & PAGE_MASK)) {
        pros_ticket_lock_release(&space->lock, irq);
        return -3;
    }
    const uint64_t remaining =
        __atomic_fetch_and(&space->active_cpu_mask, ~mask, __ATOMIC_ACQ_REL) &
        ~mask;
    if (remaining == 0u)
        __atomic_store_n(&space->tlb_quarantined, 0u, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&space->lock, irq);
    return 0;
}

int address_space_switch(struct pros_address_space *space)
{
    if (!space)
        return -1;
    uint32_t cpu_id;
    if (address_space_current_cpu_id(&cpu_id) != 0)
        return -4;

    uint64_t irq = pros_ticket_lock_acquire(&space->lock);
    uint64_t mask = 1ULL << cpu_id;
    if (!space->root ||
        __atomic_load_n(&space->tlb_quarantined, __ATOMIC_ACQUIRE) != 0u ||
        !(__atomic_load_n(&space->active_cpu_mask, __ATOMIC_ACQUIRE) & mask)) {
        pros_ticket_lock_release(&space->lock, irq);
        return -1;
    }

    /* Residency must be published before CR3 can expose this root to CPU use. */
    __asm__ volatile ("mov %0, %%cr3"
                      : : "r"((uint64_t)(uintptr_t)space->root) : "memory");
    pros_ticket_lock_release(&space->lock, irq);
    return 0;
}


static int address_space_translate_user_impl(const struct pros_address_space *space,
                                 uint64_t virtual_address,
                                 uint64_t *physical_address_out,
                                 uint64_t *flags_out) {
    if (!space || !space->root || !physical_address_out ||
        virtual_address < USER_MIN_VA || virtual_address >= 0x0000800000000000ULL)
        return -1;
    uint64_t pml4e = space->root[PML4_INDEX(virtual_address)];
    if ((pml4e & (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_USER)) !=
        (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_USER))
        return -1;
    if (pml4e & LARGE_PAGE_FLAG) return -1;
    uint64_t *pdpt = (uint64_t *)(uintptr_t)(pml4e & PAGE_MASK);
    uint64_t pdpte = pdpt[PDPT_INDEX(virtual_address)];
    if ((pdpte & (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_USER)) !=
        (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_USER))
        return -1;
    if (pdpte & LARGE_PAGE_FLAG) return -1;
    uint64_t *pd = (uint64_t *)(uintptr_t)(pdpte & PAGE_MASK);
    uint64_t pde = pd[PD_INDEX(virtual_address)];
    if ((pde & (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_USER)) !=
        (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_USER))
        return -1;
    if (pde & LARGE_PAGE_FLAG) return -1;
    uint64_t *pt = (uint64_t *)(uintptr_t)(pde & PAGE_MASK);
    uint64_t pte = pt[PT_INDEX(virtual_address)];
    if ((pte & (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_USER)) !=
        (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_USER))
        return -1;
    *physical_address_out = (pte & PAGE_MASK) | (virtual_address & 0xFFFULL);
    if (flags_out)
        *flags_out = pte & (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX);
    return 0;
}

static int address_space_validate_user_range_impl(const struct pros_address_space *space,
                                      uint64_t virtual_address,
                                      uint64_t size,
                                      int write_access) {
    if (!space || !space->root || size == 0 || virtual_address < USER_MIN_VA) return -1;

    uint64_t end = virtual_address + size - 1ULL;
    if (end < virtual_address || (virtual_address >> 47) != 0 ||
        (end >> 47) != 0)
        return -1;

    for (uint64_t va = virtual_address & PAGE_MASK;; va += 0x1000ULL) {
        uint64_t pml4e = space->root[PML4_INDEX(va)];
        if ((pml4e & (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_USER)) !=
            (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_USER))
            return -1;
        if (write_access && !(pml4e & PROSENJIT_PAGE_WRITABLE))
            return -1;

        uint64_t *pdpt = (uint64_t *)(uintptr_t)(pml4e & PAGE_MASK);
        uint64_t pdpte = pdpt[PDPT_INDEX(va)];
        if ((pdpte & (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_USER)) !=
            (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_USER) ||
            (pdpte & LARGE_PAGE_FLAG))
            return -1;
        if (write_access && !(pdpte & PROSENJIT_PAGE_WRITABLE))
            return -1;

        uint64_t *pd = (uint64_t *)(uintptr_t)(pdpte & PAGE_MASK);
        uint64_t pde = pd[PD_INDEX(va)];
        if ((pde & (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_USER)) !=
            (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_USER) ||
            (pde & LARGE_PAGE_FLAG))
            return -1;
        if (write_access && !(pde & PROSENJIT_PAGE_WRITABLE))
            return -1;

        uint64_t *pt = (uint64_t *)(uintptr_t)(pde & PAGE_MASK);
        uint64_t pte = pt[PT_INDEX(va)];
        if ((pte & (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_USER)) !=
            (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_USER))
            return -1;
        if (write_access && !(pte & PROSENJIT_PAGE_WRITABLE))
            return -1;

        if (va >= (end & PAGE_MASK)) break;
    }

    return 0;
}



/* Public operations serialize each user page-table tree and its ownership list. */
int address_space_map_user_page(struct pros_address_space *space,
                                uint64_t virtual_address,
                                uint64_t physical_address,
                                uint64_t flags)
{
    if (!space)
        return -1;
    uint64_t irq = pros_ticket_lock_acquire(&space->lock);
    int rc = -4;
    if (space->root && address_space_mutation_allowed_locked(space)) {
        rc = address_space_map_user_page_impl(
            space, virtual_address, physical_address, flags);
        if (rc == 0) {
            const uint64_t active = __atomic_load_n(
                &space->active_cpu_mask, __ATOMIC_ACQUIRE);
            if (address_space_tlb_shootdown(active, virtual_address) != 0) {
                (void)address_space_clear_user_mapping(
                    space, virtual_address, physical_address);
                __atomic_store_n(&space->tlb_quarantined, 1u,
                                 __ATOMIC_RELEASE);
                rc = -5;
            }
        }
    }
    pros_ticket_lock_release(&space->lock, irq);
    return rc;
}

int address_space_map_user_page_owned(struct pros_address_space *space,
                                      uint64_t virtual_address,
                                      uint64_t physical_address,
                                      uint64_t flags)
{
    if (!space)
        return -1;
    uint64_t irq = pros_ticket_lock_acquire(&space->lock);
    int rc = -4;
    if (space->root && address_space_mutation_allowed_locked(space)) {
        rc = address_space_map_user_page_owned_impl(
            space, virtual_address, physical_address, flags);
        if (rc == 0) {
            const uint64_t active = __atomic_load_n(
                &space->active_cpu_mask, __ATOMIC_ACQUIRE);
            if (address_space_tlb_shootdown(active, virtual_address) != 0) {
                (void)address_space_clear_user_mapping(
                    space, virtual_address, physical_address);
                address_space_remove_owned_page(space, virtual_address);
                __atomic_store_n(&space->tlb_quarantined, 1u,
                                 __ATOMIC_RELEASE);
                rc = -5;
            }
        }
    }
    pros_ticket_lock_release(&space->lock, irq);
    return rc;
}

int address_space_unmap_user_page(struct pros_address_space *space,
                                  uint64_t virtual_address,
                                  uint64_t *physical_address_out)
{
    if (!space)
        return -1;
    uint64_t irq = pros_ticket_lock_acquire(&space->lock);
    int rc = -4;
    if (space->root && address_space_mutation_allowed_locked(space))
        rc = address_space_unmap_user_page_impl(
            space, virtual_address, physical_address_out);
    pros_ticket_lock_release(&space->lock, irq);
    return rc;
}

int address_space_destroy(struct pros_address_space *space)
{
    if (!space)
        return -1;
    uint64_t irq = pros_ticket_lock_acquire(&space->lock);
    int rc = address_space_destroy_impl(space);
    pros_ticket_lock_release(&space->lock, irq);
    return rc;
}

int address_space_translate_user(const struct pros_address_space *space,
                                 uint64_t virtual_address,
                                 uint64_t *physical_address_out,
                                 uint64_t *flags_out)
{
    if (!space)
        return -1;
    struct pros_address_space *mutable_space =
        (struct pros_address_space *)(uintptr_t)space;
    uint64_t irq = pros_ticket_lock_acquire(&mutable_space->lock);
    int rc = address_space_translate_user_impl(
        space, virtual_address, physical_address_out, flags_out);
    pros_ticket_lock_release(&mutable_space->lock, irq);
    return rc;
}

int address_space_validate_user_range(const struct pros_address_space *space,
                                      uint64_t virtual_address,
                                      uint64_t size,
                                      int write_access)
{
    if (!space)
        return -1;
    struct pros_address_space *mutable_space =
        (struct pros_address_space *)(uintptr_t)space;
    uint64_t irq = pros_ticket_lock_acquire(&mutable_space->lock);
    int rc = address_space_validate_user_range_impl(
        space, virtual_address, size, write_access);
    pros_ticket_lock_release(&mutable_space->lock, irq);
    return rc;
}


/*
 * Walk the supplied address-space root, not the live kernel root. This lets
 * the boot self-test prove that a kernel mapping created after address-space
 * creation is visible through the root that was copied earlier.
 */
static int address_space_kernel_mapping_visible(
    const struct pros_address_space *space,
    uint64_t virtual_address,
    uint64_t expected_physical)
{
    if (!space || !space->root ||
        (virtual_address & 0xFFFu) != 0u ||
        (expected_physical & 0xFFFu) != 0u)
        return 0;

    uint64_t entry = space->root[PML4_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT) || (entry & LARGE_PAGE_FLAG))
        return 0;
    uint64_t *pdpt = (uint64_t *)(uintptr_t)(entry & PAGE_MASK);

    entry = pdpt[PDPT_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT) || (entry & LARGE_PAGE_FLAG))
        return 0;
    uint64_t *pd = (uint64_t *)(uintptr_t)(entry & PAGE_MASK);

    entry = pd[PD_INDEX(virtual_address)];
    if (!(entry & PROSENJIT_PAGE_PRESENT) || (entry & LARGE_PAGE_FLAG))
        return 0;
    uint64_t *pt = (uint64_t *)(uintptr_t)(entry & PAGE_MASK);

    entry = pt[PT_INDEX(virtual_address)];
    return (entry & PROSENJIT_PAGE_PRESENT) != 0u &&
           (entry & PAGE_MASK) == expected_physical;
}

/*
 * A process root is copied before later kernel MMIO/firmware mappings are
 * requested. Those mappings must land below PDPT pages shared at boot, not
 * create a new top-level PML4 entry that only the BSP kernel root can see.
 */
static int address_space_shared_kernel_root_selftest(
    struct pros_address_space *space)
{
    uint64_t physical = physical_page_alloc();
    uint64_t kernel_va = PROSENJIT_KERNEL_TEST_VA + 0x3000ULL;
    uint64_t mmio_va = 0u;
    uint64_t firmware_va = 0u;
    int kernel_mapped = 0;
    int mmio_mapped = 0;
    int firmware_mapped = 0;
    int rc = -1;

    if (!physical)
        return -1;

    if (paging_map_page(kernel_va, physical,
                        PROSENJIT_PAGE_WRITABLE |
                        PROSENJIT_PAGE_NX) != 0)
        goto out;
    kernel_mapped = 1;

    if (paging_map_mmio_region(physical, PROSENJIT_PAGE_SIZE,
                               &mmio_va) != 0)
        goto out;
    mmio_mapped = 1;

    if (paging_map_ram_region(physical, PROSENJIT_PAGE_SIZE,
                              &firmware_va) != 0)
        goto out;
    firmware_mapped = 1;

    if (!address_space_kernel_mapping_visible(space, kernel_va, physical) ||
        !address_space_kernel_mapping_visible(space, mmio_va, physical) ||
        !address_space_kernel_mapping_visible(space, firmware_va, physical))
        goto out;

    rc = 0;
out:
    if (firmware_mapped)
        paging_unmap_ram_region(firmware_va, PROSENJIT_PAGE_SIZE);
    if (mmio_mapped)
        paging_unmap_mmio_region(mmio_va, PROSENJIT_PAGE_SIZE);
    if (kernel_mapped)
        paging_unmap_page(kernel_va);
    physical_page_free(physical);
    return rc;
}

int address_space_selftest(void) {
    struct pros_address_space space = { 0 };
    uint64_t physical = 0;
    uint64_t translated = 0;
    uint64_t flags = 0;

    if (address_space_create(&space) != 0)
        return -1;

    if (address_space_shared_kernel_root_selftest(&space) != 0) {
        address_space_destroy(&space);
        return -10;
    }

    physical = physical_page_alloc_user();
    if (!physical) {
        address_space_destroy(&space);
        return -2;
    }

    if (address_space_map_user_page_owned(&space, PROSENJIT_USER_TEST_VA,
                                          physical,
                                          PROSENJIT_PAGE_WRITABLE |
                                          PROSENJIT_PAGE_NX) != 0) {
        physical_page_free(physical);
        address_space_destroy(&space);
        return -3;
    }

    if (address_space_translate_user(&space, PROSENJIT_USER_TEST_VA,
                                     &translated, &flags) != 0 ||
        translated != physical ||
        !(flags & PROSENJIT_PAGE_WRITABLE) ||
        !(flags & PROSENJIT_PAGE_NX) ||
        address_space_validate_user_range(&space, PROSENJIT_USER_TEST_VA,
                                          PROSENJIT_PAGE_SIZE, 1) != 0) {
        address_space_destroy(&space);
        return -4;
    }

    if (address_space_map_user_page(&space, PROSENJIT_USER_TEST_VA,
                                    physical, PROSENJIT_PAGE_NX) == 0 ||
        address_space_map_user_page_owned(&space, PROSENJIT_USER_TEST_VA + 0x1000ULL,
                                          physical, PROSENJIT_PAGE_WRITABLE |
                                          PROSENJIT_PAGE_NX) == 0 ||
        address_space_validate_user_range(&space, PROSENJIT_USER_TEST_VA,
                                          PROSENJIT_PAGE_SIZE, 0) != 0) {
        address_space_destroy(&space);
        return -5;
    }

    if (address_space_unmap_user_page(&space, PROSENJIT_USER_TEST_VA,
                                      &translated) != 0 ||
        translated != physical ||
        address_space_translate_user(&space, PROSENJIT_USER_TEST_VA,
                                     &translated, &flags) == 0) {
        physical_page_free(physical);
        address_space_destroy(&space);
        return -6;
    }

    physical_page_free(physical);

    /* Generic kernel pages must never be accepted by the user mapper. */
    uint64_t kernel_physical = physical_page_alloc();
    if (!kernel_physical ||
        physical_page_is_user_mappable(kernel_physical) ||
        address_space_map_user_page(&space, PROSENJIT_USER_TEST_VA,
                                    kernel_physical, PROSENJIT_PAGE_NX) == 0) {
        if (kernel_physical) physical_page_free(kernel_physical);
        address_space_destroy(&space);
        return -7;
    }
    physical_page_free(kernel_physical);

    /* A read-only ancestor must not permit or report a writable leaf. */
    uint64_t second_physical = physical_page_alloc_user();
    if (!second_physical)
        return -7;
    if (address_space_map_user_page(&space,
                                    PROSENJIT_USER_TEST_VA,
                                    second_physical,
                                    PROSENJIT_PAGE_WRITABLE |
                                    PROSENJIT_PAGE_NX) != 0) {
        physical_page_free(second_physical);
        address_space_destroy(&space);
        return -7;
    }
    uint32_t test_pml4i = PML4_INDEX(PROSENJIT_USER_TEST_VA);
    space.root[test_pml4i] &= ~PROSENJIT_PAGE_WRITABLE;
    if (address_space_map_user_page(&space,
                                    PROSENJIT_USER_TEST_VA + 0x1000ULL,
                                    second_physical,
                                    PROSENJIT_PAGE_WRITABLE |
                                    PROSENJIT_PAGE_NX) == 0 ||
        address_space_validate_user_range(&space,
                                          PROSENJIT_USER_TEST_VA,
                                          PROSENJIT_PAGE_SIZE,
                                          1) == 0 ||
        address_space_unmap_user_page(&space,
                                     PROSENJIT_USER_TEST_VA,
                                     0) != 0) {
        physical_page_free(second_physical);
        address_space_destroy(&space);
        return -7;
    }
    physical_page_free(second_physical);

    if (address_space_validate_user_range(&space,
                                           PROSENJIT_USER_TEST_VA,
                                           0, 0) == 0 ||
        address_space_validate_user_range(&space,
                                           0x00007FFFFFFFF000ULL,
                                           0x2000ULL, 0) == 0 ||
        address_space_map_user_page(&space,
                                    0x0000800000000000ULL,
                                    physical,
                                    PROSENJIT_PAGE_NX) == 0 ||
        address_space_map_user_page(&space,
                                    PROSENJIT_USER_TEST_VA,
                                    PROSENJIT_PHYS_LIMIT,
                                    PROSENJIT_PAGE_NX) == 0) {
        address_space_destroy(&space);
        return -7;
    }

    if (address_space_destroy(&space) != 0 || space.root != 0 ||
        space.owned_pages != 0)
        return -9;

    return 0;
}
