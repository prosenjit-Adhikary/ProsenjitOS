#include "address_space.h"
#include "memory.h"
#include "paging.h"
#include "heap.h"
#include "kernel_cpu.h"
#include "cpu_local.h"
#include "cpu_local_alias_policy.h"

struct pros_mapping {
    uint64_t virtual_address;
    uint64_t physical_address;
    uint32_t pin_count;
    uint8_t owned;
    uint8_t reserved[3];
    struct pros_mapping *next;
};

#define PAGE_MASK 0x000FFFFFFFFFF000ULL
#define ENTRIES 512u
#define PT_INDEX(va) (((va) >> 12) & 0x1FFu)
#define PD_INDEX(va) (((va) >> 21) & 0x1FFu)
#define PDPT_INDEX(va) (((va) >> 30) & 0x1FFu)
#define PML4_INDEX(va) (((va) >> 39) & 0x1FFu)
#define LARGE_PAGE_FLAG (1ULL << 7)
#define USER_MIN_VA PROSENJIT_USER_CODE_VA

extern uint64_t *paging_kernel_root(void);

/*
 * Until remote TLB shootdown/acknowledgement is available, page-table
 * mutation is allowed only when this address space is inactive or active on
 * the calling CPU alone. This is a fail-closed SMP gate, not a shootdown.
 */
static int address_space_remote_mutation_allowed(
    const struct pros_address_space *space) {
    uint64_t active = __atomic_load_n(&space->active_cpu_mask, __ATOMIC_ACQUIRE);
    if (active == 0u)
        return 1;
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu || cpu->logical_id >= 64u)
        return 0;
    return (active & ~(1ULL << cpu->logical_id)) == 0u;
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
    if (!space) return -1;
    uint64_t *root = alloc_table();
    if (!root) return -1;

    uint64_t *kernel_root = paging_kernel_root();
    if (!kernel_root) {
        physical_page_free((uint64_t)(uintptr_t)root);
        return -1;
    }

    /*
     * PML4[0] is shared with the kernel's low identity map so CPL3
     * interrupts can still enter kernel code and use the TSS RSP0 stack.
     * Keep this top-level entry supervisor-only: user pages live at
     * PML4[1] (0x0000008000000000), so they do not need USER on PML4[0].
     */ 
    root[0] = kernel_root[0] & ~PROSENJIT_PAGE_USER;
    /*
     * Every high-half top-level entry is a shared supervisor mapping.
     * Strip USER defensively when cloning it into a process root: in
     * particular, the future CPU-local GS alias at PML4[448] must never
     * become ring-3 accessible through an accidentally permissive ancestor.
     * Lower-level U/S bits are still checked by the page-table walkers.
     */
    for (uint32_t i = 256; i < ENTRIES; ++i)
        root[i] = kernel_root[i] & ~PROSENJIT_PAGE_USER;

    const uint64_t alias_entry = root[PROS_CPU_LOCAL_ALIAS_PML4_INDEX];
    if ((alias_entry & PROSENJIT_PAGE_PRESENT) &&
        ((alias_entry & PROSENJIT_PAGE_USER) ||
         (alias_entry & LARGE_PAGE_FLAG))) {
        physical_page_free((uint64_t)(uintptr_t)root);
        return -1;
    }

    space->root = root;
    space->mappings = 0;
    space->active_cpu_mask = 0u;
    space->reserved = 0u;
    space->lock = (struct pros_ticket_lock)PROS_TICKET_LOCK_INITIALIZER;
    return 0;
}

static int address_space_map_user_page_impl(struct pros_address_space *space,
                                uint64_t virtual_address,
                                uint64_t physical_address,
                                uint64_t flags,
                                struct pros_mapping *mapping) {
    if (!space || !space->root || !mapping ||
        !user_va_valid(virtual_address)) return -1;
    if ((physical_address & 0xFFFULL) ||
        (physical_address & ~PAGE_MASK) != 0 ||
        physical_address == 0 ||
        physical_address >= PROSENJIT_PHYS_LIMIT ||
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
    __asm__ volatile ("invlpg (%0)" : : "r"(virtual_address) : "memory");
    mapping->virtual_address = virtual_address;
    mapping->physical_address = physical_address;
    mapping->pin_count = 0u;
    mapping->owned = 0u;
    mapping->reserved[0] = mapping->reserved[1] = mapping->reserved[2] = 0u;
    mapping->next = space->mappings;
    space->mappings = mapping;
    return 0;
}

int address_space_map_user_page(struct pros_address_space *space,
                                uint64_t virtual_address,
                                uint64_t physical_address,
                                uint64_t flags) {
    if (!space) return -1;
    struct pros_mapping *mapping =
        (struct pros_mapping *)kmalloc(sizeof(*mapping));
    if (!mapping) return -1;
    uint64_t irq_flags = pros_ticket_lock_acquire(&space->lock);
    int rc = address_space_remote_mutation_allowed(space)
        ? address_space_map_user_page_impl(space, virtual_address,
                                            physical_address, flags, mapping)
        : -2;
    pros_ticket_lock_release(&space->lock, irq_flags);
    if (rc != 0) kfree(mapping);
    return rc;
}

int address_space_map_user_page_owned(struct pros_address_space *space,
                                      uint64_t virtual_address,
                                      uint64_t physical_address,
                                      uint64_t flags) {
    if (!space || !user_va_valid(virtual_address) ||
        (physical_address & 0xFFFULL) ||
        (physical_address & ~PAGE_MASK) != 0 ||
        physical_address == 0 ||
        physical_address >= PROSENJIT_PHYS_LIMIT ||
        (flags & ~(PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX)) != 0 ||
        ((flags & PROSENJIT_PAGE_WRITABLE) && !(flags & PROSENJIT_PAGE_NX)))
        return -1;
    struct pros_mapping *mapping =
        (struct pros_mapping *)kmalloc(sizeof(*mapping));
    if (!mapping)
        return -1;
    uint64_t irq_flags = pros_ticket_lock_acquire(&space->lock);
    if (!space->root ||
        !address_space_remote_mutation_allowed(space) ||
        physical_already_mapped(space, physical_address) ||
        address_space_map_user_page_impl(space, virtual_address,
                                         physical_address, flags,
                                         mapping) != 0) {
        pros_ticket_lock_release(&space->lock, irq_flags);
        kfree(mapping);
        return -1;
    }
    mapping->owned = 1u;
    pros_ticket_lock_release(&space->lock, irq_flags);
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

static int address_space_unmap_user_page_impl(struct pros_address_space *space,
                                  uint64_t virtual_address,
                                  uint64_t *physical_address_out,
                                  struct pros_mapping **removed_mapping_out) {
    if (!space || !space->root || !user_va_valid(virtual_address))
        return -1;
    uint64_t e = space->root[PML4_INDEX(virtual_address)];
    if (!(e & PROSENJIT_PAGE_PRESENT) || !(e & PROSENJIT_PAGE_USER) ||
        (e & LARGE_PAGE_FLAG)) return -1;
    uint64_t *pdpt = (uint64_t *)(uintptr_t)(e & PAGE_MASK);
    e = pdpt[PDPT_INDEX(virtual_address)];
    if (!(e & PROSENJIT_PAGE_PRESENT) || !(e & PROSENJIT_PAGE_USER) ||
        (e & LARGE_PAGE_FLAG)) return -1;
    uint64_t *pd = (uint64_t *)(uintptr_t)(e & PAGE_MASK);
    e = pd[PD_INDEX(virtual_address)];
    if (!(e & PROSENJIT_PAGE_PRESENT) || !(e & PROSENJIT_PAGE_USER) ||
        (e & LARGE_PAGE_FLAG)) return -1;
    uint64_t *pt = (uint64_t *)(uintptr_t)(e & PAGE_MASK);
    e = pt[PT_INDEX(virtual_address)];
    if (!(e & PROSENJIT_PAGE_PRESENT) || !(e & PROSENJIT_PAGE_USER))
        return -1;
    uint64_t physical = e & PAGE_MASK;
    struct pros_mapping **link = &space->mappings;
    while (*link && (*link)->virtual_address != virtual_address)
        link = &(*link)->next;
    if (!*link || (*link)->physical_address != physical)
        return -1;
    if ((*link)->pin_count != 0u)
        return -3;
    struct pros_mapping *mapping = *link;
    *link = mapping->next;
    if (removed_mapping_out) *removed_mapping_out = mapping;
    if (physical_address_out) *physical_address_out = physical;
    pt[PT_INDEX(virtual_address)] = 0;
    __asm__ volatile ("invlpg (%0)" : : "r"(virtual_address) : "memory");

    /* Reclaim empty user page-table levels; otherwise repeated map/unmap
     * cycles would leak four KiB paging pages even though the leaf page
     * itself was released by the caller. */
    uint32_t pdi = PD_INDEX(virtual_address);
    uint32_t pdpti = PDPT_INDEX(virtual_address);
    uint32_t pml4i = PML4_INDEX(virtual_address);
    uint64_t *pde_table = pd;
    uint64_t *pdpt_table = pdpt;
    if (table_empty(pt)) {
        pd[pdi] = 0;
        physical_page_free((uint64_t)(uintptr_t)pt);
    }
    if (table_empty(pde_table)) {
        pdpt[pdpti] = 0;
        physical_page_free((uint64_t)(uintptr_t)pd);
    }
    if (table_empty(pdpt_table)) {
        space->root[pml4i] = 0;
        physical_page_free((uint64_t)(uintptr_t)pdpt);
    }
    return 0;
}

int address_space_unmap_user_page(struct pros_address_space *space,
                                  uint64_t virtual_address,
                                  uint64_t *physical_address_out) {
    if (!space) return -1;
    struct pros_mapping *removed_mapping = 0;
    uint64_t irq_flags = pros_ticket_lock_acquire(&space->lock);
    int rc = address_space_remote_mutation_allowed(space)
        ? address_space_unmap_user_page_impl(space, virtual_address,
                                              physical_address_out,
                                              &removed_mapping)
        : -2;
    pros_ticket_lock_release(&space->lock, irq_flags);
    if (removed_mapping) kfree(removed_mapping);
    return rc;
}

/*
 * Read-only teardown preflight. Callers use this before releasing resources
 * that cannot be reconstructed (for example, process capability handles).
 * The actual destroy path repeats every check while holding the same lock.
 */
int address_space_can_destroy(struct pros_address_space *space) {
    if (!space) return -1;
    uint64_t irq_flags = pros_ticket_lock_acquire(&space->lock);
    if (!space->root) {
        pros_ticket_lock_release(&space->lock, irq_flags);
        return -1;
    }
    for (struct pros_mapping *mapping = space->mappings;
         mapping; mapping = mapping->next) {
        if (mapping->pin_count != 0u) {
            pros_ticket_lock_release(&space->lock, irq_flags);
            return -4;
        }
    }
    if (__atomic_load_n(&space->active_cpu_mask, __ATOMIC_ACQUIRE) != 0u) {
        pros_ticket_lock_release(&space->lock, irq_flags);
        return -3;
    }
    uint64_t current_cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(current_cr3) : : "memory");
    if ((current_cr3 & PAGE_MASK) ==
        ((uint64_t)(uintptr_t)space->root & PAGE_MASK)) {
        pros_ticket_lock_release(&space->lock, irq_flags);
        return -2;
    }
    pros_ticket_lock_release(&space->lock, irq_flags);
    return 0;
}

int address_space_destroy(struct pros_address_space *space) {
    if (!space) return -1;
    uint64_t irq_flags = pros_ticket_lock_acquire(&space->lock);
    uint64_t *root = space->root;
    if (!root) {
        pros_ticket_lock_release(&space->lock, irq_flags);
        return -1;
    }
    for (struct pros_mapping *mapping = space->mappings;
         mapping; mapping = mapping->next) {
        if (mapping->pin_count != 0u) {
            pros_ticket_lock_release(&space->lock, irq_flags);
            return -4;
        }
    }
    if (__atomic_load_n(&space->active_cpu_mask, __ATOMIC_ACQUIRE) != 0u) {
        pros_ticket_lock_release(&space->lock, irq_flags);
        return -3;
    }
    /*
     * The active-CPU mask closes the switch-vs-destroy race across CPUs.
     * Remote TLB shootdown is still absent; active spaces reject remote
     * mapping mutations and AP scheduling remains disabled.
     */
    uint64_t current_cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(current_cr3) : : "memory");
    if ((current_cr3 & PAGE_MASK) == ((uint64_t)(uintptr_t)root & PAGE_MASK)) {
        pros_ticket_lock_release(&space->lock, irq_flags);
        return -2;
    }
    /* Make the space unreachable before releasing the lock. Waiters will
     * observe root == NULL and cannot touch tables while they are reclaimed. */
    struct pros_mapping *mappings = space->mappings;
    space->root = 0;
    space->mappings = 0;
    pros_ticket_lock_release(&space->lock, irq_flags);

    /*
     * PML4[0] and PML4[256..511] reference shared kernel mappings and are
     * never owned by this address space. Only user-space PML4[1..255] is
     * recursively owned and released.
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

    while (mappings) {
        struct pros_mapping *next = mappings->next;
        if (mappings->owned)
            physical_page_free(mappings->physical_address);
        kfree(mappings);
        mappings = next;
    }
    physical_page_free((uint64_t)(uintptr_t)root);
    return 0;
}

static int address_space_cpu_enter_for_cpu(
    struct pros_address_space *space, uint32_t logical_cpu_id,
    const struct pros_cpu_local *caller_cpu) {
    if (!space || logical_cpu_id >= 64u || !caller_cpu ||
        caller_cpu->logical_id != logical_cpu_id)
        return -4;

    uint64_t irq_flags = pros_ticket_lock_acquire(&space->lock);
    if (!space->root) {
        pros_ticket_lock_release(&space->lock, irq_flags);
        return -1;
    }
    uint64_t mask = 1ULL << logical_cpu_id;
    __atomic_fetch_or(&space->active_cpu_mask, mask, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&space->lock, irq_flags);
    return 0;
}

int address_space_cpu_enter(struct pros_address_space *space,
                             uint32_t logical_cpu_id) {
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    return address_space_cpu_enter_for_cpu(space, logical_cpu_id, cpu);
}

static int address_space_cpu_leave_for_cpu(
    struct pros_address_space *space, uint32_t logical_cpu_id,
    const struct pros_cpu_local *caller_cpu) {
    if (!space || logical_cpu_id >= 64u || !caller_cpu ||
        caller_cpu->logical_id != logical_cpu_id)
        return -4;

    uint64_t irq_flags = pros_ticket_lock_acquire(&space->lock);
    uint64_t mask = 1ULL << logical_cpu_id;
    uint64_t active = __atomic_load_n(&space->active_cpu_mask,
                                      __ATOMIC_ACQUIRE);
    if (!(active & mask)) {
        pros_ticket_lock_release(&space->lock, irq_flags);
        return -2;
    }

    /*
     * Only the CPU that owns this residency may retire it, and only after
     * loading a different CR3. A remote caller must never clear another
     * CPU's active bit: doing so could let destroy() reclaim live page tables.
     */
    uint64_t current_cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(current_cr3) : : "memory");
    if ((current_cr3 & PAGE_MASK) ==
        ((uint64_t)(uintptr_t)space->root & PAGE_MASK)) {
        pros_ticket_lock_release(&space->lock, irq_flags);
        return -3;
    }

    __atomic_fetch_and(&space->active_cpu_mask, ~mask, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&space->lock, irq_flags);
    return 0;
}

int address_space_cpu_leave(struct pros_address_space *space,
                             uint32_t logical_cpu_id) {
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    return address_space_cpu_leave_for_cpu(space, logical_cpu_id, cpu);
}

int address_space_switch(struct pros_address_space *space) {
    if (!space) return -1;
    uint64_t irq_flags = pros_ticket_lock_acquire(&space->lock);
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!space->root || !cpu || cpu->logical_id >= 64u ||
        !(__atomic_load_n(&space->active_cpu_mask, __ATOMIC_ACQUIRE) &
          (1ULL << cpu->logical_id))) {
        pros_ticket_lock_release(&space->lock, irq_flags);
        return -1;
    }
    /*
     * Callers must publish CPU residency with address_space_cpu_enter()
     * before loading CR3. This closes the unsafe public switch path that
     * could otherwise load a root without participating in destroy's
     * active-CPU exclusion protocol.
     */
    __asm__ volatile ("mov %0, %%cr3" : : "r"((uint64_t)(uintptr_t)space->root) : "memory");
    pros_ticket_lock_release(&space->lock, irq_flags);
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

int address_space_translate_user(const struct pros_address_space *space,
                                 uint64_t virtual_address,
                                 uint64_t *physical_address_out,
                                 uint64_t *flags_out) {
    if (!space) return -1;
    struct pros_address_space *mutable_space =
        (struct pros_address_space *)(uintptr_t)space;
    uint64_t irq_flags = pros_ticket_lock_acquire(&mutable_space->lock);
    int rc = address_space_translate_user_impl(space, virtual_address,
                                                physical_address_out, flags_out);
    pros_ticket_lock_release(&mutable_space->lock, irq_flags);
    return rc;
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


int address_space_validate_user_range(const struct pros_address_space *space,
                                      uint64_t virtual_address,
                                      uint64_t size,
                                      int write_access) {
    if (!space) return -1;
    struct pros_address_space *mutable_space =
        (struct pros_address_space *)(uintptr_t)space;
    uint64_t irq_flags = pros_ticket_lock_acquire(&mutable_space->lock);
    int rc = address_space_validate_user_range_impl(space, virtual_address,
                                                     size, write_access);
    pros_ticket_lock_release(&mutable_space->lock, irq_flags);
    return rc;
}

static struct pros_mapping *address_space_find_mapping(
    struct pros_address_space *space, uint64_t virtual_address) {
    for (struct pros_mapping *mapping = space->mappings;
         mapping; mapping = mapping->next) {
        if (mapping->virtual_address == virtual_address)
            return mapping;
    }
    return 0;
}

int address_space_usercopy_pin(const struct pros_address_space *space,
                               uint64_t virtual_address, uint64_t size,
                               int write_access,
                               struct pros_usercopy_pin *pin_out) {
    if (!space || !pin_out || pin_out->active != 0u ||
        pin_out->reserved != 0u) return -1;
    pin_out->virtual_address = 0u;
    pin_out->size = 0u;
    pin_out->active = 0u;
    pin_out->reserved = 0u;
    struct pros_address_space *mutable_space =
        (struct pros_address_space *)(uintptr_t)space;
    uint64_t irq_flags = pros_ticket_lock_acquire(&mutable_space->lock);
    int rc = -1;
    if (space->root &&
        address_space_validate_user_range_impl(space, virtual_address,
                                                size, write_access) == 0) {
        uint64_t end = virtual_address + size - 1u;
        uint64_t page = virtual_address & PAGE_MASK;
        for (;;) {
            struct pros_mapping *mapping =
                address_space_find_mapping(mutable_space, page);
            uint64_t mapped_physical = 0u;
            if (!mapping || mapping->pin_count == UINT32_MAX ||
                address_space_translate_user_impl(space, page,
                    &mapped_physical, 0) != 0 ||
                (mapped_physical & PAGE_MASK) != mapping->physical_address)
                break;
            if (page >= (end & PAGE_MASK)) {
                rc = 0;
                break;
            }
            page += 0x1000u;
        }
        if (rc == 0) {
            page = virtual_address & PAGE_MASK;
            for (;;) {
                struct pros_mapping *mapping =
                    address_space_find_mapping(mutable_space, page);
                ++mapping->pin_count;
                if (page >= (end & PAGE_MASK))
                    break;
                page += 0x1000u;
            }
            pin_out->virtual_address = virtual_address;
            pin_out->size = size;
            pin_out->active = 1u;
        }
    }
    pros_ticket_lock_release(&mutable_space->lock, irq_flags);
    return rc;
}

int address_space_usercopy_unpin(const struct pros_address_space *space,
                                 struct pros_usercopy_pin *pin) {
    if (!space || !pin || pin->active != 1u || pin->reserved != 0u ||
        pin->size == 0u)
        return -1;
    struct pros_address_space *mutable_space =
        (struct pros_address_space *)(uintptr_t)space;
    uint64_t irq_flags = pros_ticket_lock_acquire(&mutable_space->lock);
    int rc = -1;
    uint64_t end = pin->virtual_address + pin->size - 1u;
    if (end < pin->virtual_address ||
        address_space_validate_user_range_impl(space, pin->virtual_address,
                                                pin->size, 0) != 0) {
        pros_ticket_lock_release(&mutable_space->lock, irq_flags);
        return -1;
    }
    uint64_t page = pin->virtual_address & PAGE_MASK;
    for (;;) {
        struct pros_mapping *mapping =
            address_space_find_mapping(mutable_space, page);
        uint64_t mapped_physical = 0u;
        if (!mapping || mapping->pin_count == 0u ||
            address_space_translate_user_impl(space, page,
                &mapped_physical, 0) != 0 ||
            (mapped_physical & PAGE_MASK) != mapping->physical_address)
            break;
        if (page >= (end & PAGE_MASK)) {
            rc = 0;
            break;
        }
        page += 0x1000u;
    }
    if (rc == 0) {
        page = pin->virtual_address & PAGE_MASK;
        for (;;) {
            struct pros_mapping *mapping =
                address_space_find_mapping(mutable_space, page);
            --mapping->pin_count;
            if (page >= (end & PAGE_MASK))
                break;
            page += 0x1000u;
        }
        pin->active = 0u;
        pin->virtual_address = 0u;
        pin->size = 0u;
    }
    pros_ticket_lock_release(&mutable_space->lock, irq_flags);
    return rc;
}


static int address_space_cpu_local_alias_root_valid(
    const struct pros_address_space *space)
{
    if (!space || !space->root)
        return 0;

    const uint64_t virtual_address = PROS_CPU_LOCAL_ALIAS_VIRTUAL_BASE;
    uint64_t entry = space->root[PROS_CPU_LOCAL_ALIAS_PML4_INDEX];
    if ((entry & (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE)) !=
            (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE) ||
        (entry & (PROSENJIT_PAGE_USER | LARGE_PAGE_FLAG)))
        return 0;
    uint64_t *pdpt = (uint64_t *)(entry & PAGE_MASK);

    entry = pdpt[PDPT_INDEX(virtual_address)];
    if ((entry & (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE)) !=
            (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE) ||
        (entry & (PROSENJIT_PAGE_USER | LARGE_PAGE_FLAG)))
        return 0;
    uint64_t *pd = (uint64_t *)(entry & PAGE_MASK);

    entry = pd[PD_INDEX(virtual_address)];
    if ((entry & (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE)) !=
            (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE) ||
        (entry & (PROSENJIT_PAGE_USER | LARGE_PAGE_FLAG)))
        return 0;
    uint64_t *pt = (uint64_t *)(entry & PAGE_MASK);

    entry = pt[PT_INDEX(virtual_address)];
    const uint64_t kernel_translation = paging_translate(virtual_address);
    return (entry & (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE |
                     PROSENJIT_PAGE_NX)) ==
               (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE |
                PROSENJIT_PAGE_NX) &&
           (entry & PROSENJIT_PAGE_USER) == 0u &&
           kernel_translation != 0u &&
           (entry & PAGE_MASK) == (kernel_translation & PAGE_MASK);
}

int address_space_selftest(void) {
    struct pros_address_space space = { 0 };
    uint64_t physical = 0;
    uint64_t translated = 0;
    uint64_t flags = 0;

    /*
     * Exercise the process-root clone contract with a synthetic entry while
     * preserving the real CPU-local alias (when installed). The USER bit is
     * deliberately set in the synthetic source: process roots must strip it,
     * preserve the physical table address, and leave shared-table ownership
     * with the kernel root.
     */
    uint64_t *kernel_root = paging_kernel_root();
    if (!kernel_root)
        return -1;
    const uint64_t alias_saved_entry =
        kernel_root[PROS_CPU_LOCAL_ALIAS_PML4_INDEX];
    if ((alias_saved_entry & PROSENJIT_PAGE_PRESENT) &&
        ((alias_saved_entry & PROSENJIT_PAGE_USER) ||
         (alias_saved_entry & LARGE_PAGE_FLAG)))
        return -1;
    uint64_t *alias_probe_table = alloc_table();
    if (!alias_probe_table)
        return -1;
    kernel_root[PROS_CPU_LOCAL_ALIAS_PML4_INDEX] =
        ((uint64_t)(uintptr_t)alias_probe_table & PAGE_MASK) |
        PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE |
        PROSENJIT_PAGE_USER;

    struct pros_address_space alias_probe_space = { 0 };
    int alias_create_rc = address_space_create(&alias_probe_space);
    uint64_t alias_copied_entry = alias_create_rc == 0 ?
        alias_probe_space.root[PROS_CPU_LOCAL_ALIAS_PML4_INDEX] : 0u;

    kernel_root[PROS_CPU_LOCAL_ALIAS_PML4_INDEX] = alias_saved_entry;
    int alias_destroy_rc = alias_create_rc == 0 ?
        address_space_destroy(&alias_probe_space) : 0;
    physical_page_free((uint64_t)(uintptr_t)alias_probe_table);

    if (alias_create_rc != 0 || alias_destroy_rc != 0 ||
        kernel_root[PROS_CPU_LOCAL_ALIAS_PML4_INDEX] != alias_saved_entry ||
        (alias_copied_entry & PAGE_MASK) !=
            ((uint64_t)(uintptr_t)alias_probe_table & PAGE_MASK) ||
        (alias_copied_entry &
            (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE)) !=
            (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE) ||
        (alias_copied_entry & PROSENJIT_PAGE_USER) != 0u)
        return -1;

    if (address_space_create(&space) != 0)
        return -1;
    if (alias_saved_entry != 0u &&
        (space.root[PROS_CPU_LOCAL_ALIAS_PML4_INDEX] != alias_saved_entry ||
         !address_space_cpu_local_alias_root_valid(&space))) {
        address_space_destroy(&space);
        return -1;
    }
    if (address_space_can_destroy(&space) != 0) {
        address_space_destroy(&space);
        return -1;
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

    /* Per-page usercopy pins protect only the pages covered by each token. */
    struct pros_usercopy_pin pin_read = {0};
    struct pros_usercopy_pin pin_write = {0};
    struct pros_usercopy_pin pin_two_pages = {0};
    if (address_space_usercopy_pin(&space, PROSENJIT_USER_TEST_VA,
                                   PROSENJIT_PAGE_SIZE, 0, &pin_read) != 0 ||
        address_space_usercopy_pin(&space, PROSENJIT_USER_TEST_VA,
                                   PROSENJIT_PAGE_SIZE, 1, &pin_write) != 0) {
        if (pin_read.active) (void)address_space_usercopy_unpin(&space, &pin_read);
        if (pin_write.active) (void)address_space_usercopy_unpin(&space, &pin_write);
        address_space_destroy(&space);
        return -5;
    }

    if (address_space_map_user_page(&space, PROSENJIT_USER_STACK_VA,
                                    physical, PROSENJIT_PAGE_WRITABLE |
                                    PROSENJIT_PAGE_NX) != 0 ||
        address_space_unmap_user_page(&space, PROSENJIT_USER_STACK_VA, 0) != 0 ||
        address_space_map_user_page(&space, PROSENJIT_USER_STACK_VA,
                                    physical, PROSENJIT_PAGE_WRITABLE |
                                    PROSENJIT_PAGE_NX) != 0 ||
        address_space_usercopy_pin(&space, PROSENJIT_USER_TEST_VA,
                                   2u * PROSENJIT_PAGE_SIZE, 0,
                                   &pin_two_pages) != 0 ||
        address_space_unmap_user_page(&space, PROSENJIT_USER_TEST_VA, 0) != -3 ||
        address_space_unmap_user_page(&space, PROSENJIT_USER_STACK_VA, 0) != -3 ||
        address_space_usercopy_unpin(&space, &pin_two_pages) != 0 ||
        address_space_unmap_user_page(&space, PROSENJIT_USER_STACK_VA, 0) != 0 ||
        address_space_destroy(&space) != -4 ||
        address_space_can_destroy(&space) != -4 ||
        address_space_usercopy_unpin(&space, &pin_read) != 0 ||
        address_space_unmap_user_page(&space, PROSENJIT_USER_TEST_VA, 0) != -3 ||
        address_space_usercopy_unpin(&space, &pin_write) != 0 ||
        address_space_usercopy_unpin(&space, &pin_write) == 0) {
        if (pin_two_pages.active) (void)address_space_usercopy_unpin(&space, &pin_two_pages);
        if (pin_read.active) (void)address_space_usercopy_unpin(&space, &pin_read);
        if (pin_write.active) (void)address_space_usercopy_unpin(&space, &pin_write);
        (void)address_space_unmap_user_page(&space, PROSENJIT_USER_STACK_VA, 0);
        (void)address_space_destroy(&space);
        return -5;
    }

    /* A failed range pin must not leave an earlier page partially pinned. */
    struct pros_usercopy_pin failed_range = {0};
    if (address_space_usercopy_pin(&space, PROSENJIT_USER_TEST_VA,
                                   3u * PROSENJIT_PAGE_SIZE, 0,
                                   &failed_range) == 0 ||
        failed_range.active != 0u) {
        (void)address_space_destroy(&space);
        return -5;
    }

    uint64_t owned_probe = physical_page_alloc_user();
    if (!owned_probe) {
        address_space_destroy(&space);
        return -5;
    }
    if (address_space_map_user_page_owned(
            &space, PROSENJIT_USER_STACK_VA, owned_probe,
            PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0) {
        physical_page_free(owned_probe);
        address_space_destroy(&space);
        return -5;
    }
    uint64_t returned_owned = 0u;
    if (address_space_unmap_user_page(&space, PROSENJIT_USER_STACK_VA,
                                      &returned_owned) != 0 ||
        returned_owned != owned_probe) {
        (void)address_space_destroy(&space);
        return -5;
    }
    physical_page_free(owned_probe);

    /* Every active CPU bit must be published by that CPU's own identity. */
    struct pros_cpu_local *residency_test_cpu = kernel_cpu_current_local();
    if (!residency_test_cpu || residency_test_cpu->logical_id >= 64u) {
        address_space_destroy(&space);
        return -5;
    }
    uint32_t simulated_cpu1_id = (residency_test_cpu->logical_id + 1u) % 64u;
    uint32_t simulated_cpu2_id = (simulated_cpu1_id + 1u) % 64u;
    struct pros_cpu_local simulated_cpu1 = {
        .logical_id = simulated_cpu1_id
    };
    struct pros_cpu_local simulated_cpu2 = {
        .logical_id = simulated_cpu2_id
    };
    if (address_space_cpu_enter(&space, simulated_cpu1_id) != -4 ||
        __atomic_load_n(&space.active_cpu_mask, __ATOMIC_ACQUIRE) != 0u ||
        address_space_cpu_enter_for_cpu(&space, simulated_cpu1_id,
                                        &simulated_cpu1) != 0) {
        address_space_destroy(&space);
        return -5;
    }
    if (address_space_cpu_enter_for_cpu(&space, simulated_cpu2_id,
                                        &simulated_cpu2) != 0) {
        (void)address_space_cpu_leave_for_cpu(
            &space, simulated_cpu1_id, &simulated_cpu1);
        address_space_destroy(&space);
        return -5;
    }
    if (address_space_map_user_page(&space, PROSENJIT_USER_STACK_VA,
                                     0u, 0u) != -2 ||
        address_space_unmap_user_page(&space, PROSENJIT_USER_TEST_VA,
                                      0) != -2 ||
        address_space_destroy(&space) != -3 ||
        address_space_can_destroy(&space) != -3 ||
        address_space_cpu_leave(&space, simulated_cpu1_id) != -4 ||
        (__atomic_load_n(&space.active_cpu_mask, __ATOMIC_ACQUIRE) &
         (1ULL << simulated_cpu1_id)) == 0u ||
        address_space_cpu_leave_for_cpu(
            &space, simulated_cpu1_id, &simulated_cpu1) != 0 ||
        address_space_destroy(&space) != -3 ||
        address_space_cpu_leave_for_cpu(
            &space, simulated_cpu2_id, &simulated_cpu2) != 0) {
        (void)address_space_cpu_leave_for_cpu(
            &space, simulated_cpu1_id, &simulated_cpu1);
        (void)address_space_cpu_leave_for_cpu(
            &space, simulated_cpu2_id, &simulated_cpu2);
        address_space_destroy(&space);
        return -5;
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

    /*
     * Exercise the real local-CPU residency protocol: an unregistered CR3
     * switch must fail, a registered switch must succeed, and the active CPU
     * must not be allowed to clear its own residency before switching away.
     */
    struct pros_cpu_local *current_cpu = kernel_cpu_current_local();
    if (!current_cpu || current_cpu->logical_id >= 64u ||
        address_space_switch(&space) == 0 ||
        address_space_cpu_enter(&space, current_cpu->logical_id) != 0 ||
        address_space_switch(&space) != 0 ||
        address_space_cpu_leave(&space, current_cpu->logical_id) != -3 ||
        address_space_can_destroy(&space) != -3) {
        if (current_cpu && current_cpu->logical_id < 64u)
            (void)address_space_cpu_leave(&space, current_cpu->logical_id);
        (void)paging_switch_kernel();
        address_space_destroy(&space);
        return -8;
    }
    if (paging_switch_kernel() != 0 ||
        address_space_cpu_leave(&space, current_cpu->logical_id) != 0 ||
        address_space_can_destroy(&space) != 0) {
        (void)paging_switch_kernel();
        (void)address_space_cpu_leave(&space, current_cpu->logical_id);
        address_space_destroy(&space);
        return -8;
    }

    if (address_space_destroy(&space) != 0 || space.root != 0 ||
        space.mappings != 0)
        return -9;

    /* The lock remains valid after destruction, and every public operation
     * must fail closed instead of touching reclaimed page-table memory. */
    if (address_space_map_user_page(&space, PROSENJIT_USER_TEST_VA,
                                    0x1000ULL, PROSENJIT_PAGE_NX) == 0 ||
        address_space_unmap_user_page(&space, PROSENJIT_USER_TEST_VA, 0) == 0 ||
        address_space_translate_user(&space, PROSENJIT_USER_TEST_VA,
                                     &translated, &flags) == 0 ||
        address_space_validate_user_range(&space, PROSENJIT_USER_TEST_VA,
                                          PROSENJIT_PAGE_SIZE, 0) == 0 ||
        address_space_switch(&space) == 0)
        return -10;

    return 0;
}
