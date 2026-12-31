#include "address_space.h"
#include "memory.h"
#include "paging.h"
#include "heap.h"
#include "ticket_lock.h"
#include "tlb_shootdown.h"

struct pros_cpu_local;
struct pros_cpu_local_registry;

#ifndef PROSENJIT_HOST_TEST
#include "kernel_cpu.h"
#include "cpu_local.h"
#endif

struct pros_owned_page {
    uint64_t virtual_address;
    uint64_t physical_address;
    struct pros_owned_page *next;
};

struct pros_tlb_pending_unmap {
    uint64_t virtual_address;
    uint64_t physical_address;
    uint64_t *free_pt;
    uint64_t *free_pd;
    uint64_t *free_pdpt;
    struct pros_owned_page *owned;
    struct pros_tlb_shootdown_ticket ticket;
    uint64_t active_cpu_mask;
    uint32_t initiator_cpu_id;
    uint32_t progress_busy;
    struct pros_tlb_pending_unmap *next;
};

#define PAGE_MASK 0x000FFFFFFFFFF000ULL
#define ENTRIES 512u
#define PT_INDEX(va) (((va) >> 12) & 0x1FFu)
#define PD_INDEX(va) (((va) >> 21) & 0x1FFu)
#define PDPT_INDEX(va) (((va) >> 30) & 0x1FFu)
#define PML4_INDEX(va) (((va) >> 39) & 0x1FFu)
#define LARGE_PAGE_FLAG (1ULL << 7)
#define USER_MIN_VA PROSENJIT_USER_CODE_VA
#define ADDRESS_SPACE_UNMAP_STAGED 1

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
 * User page-table mutation is serialized under space->lock. Mapping remains
 * single-resident until publication rollback is SMP-safe. Unmap may include
 * remote residents, but publishes a pending record and drops this lock before
 * waiting for remote TLB invalidation acknowledgements.
 */
static int address_space_mutation_allowed_locked(
    const struct pros_address_space *space, uint8_t allow_remote)
{
    uint64_t active;
    uint32_t cpu_id;
    uint64_t bit;

    if (!space ||
        __atomic_load_n(&space->destroying, __ATOMIC_ACQUIRE) != 0u)
        return 0;
    active = __atomic_load_n(&space->active_cpu_mask, __ATOMIC_ACQUIRE);
    if (active == 0u)
        return 1;
    if (address_space_current_cpu_id(&cpu_id) != 0)
        return 0;
    bit = 1ULL << cpu_id;
    if (!(active & bit))
        return 0;
    return allow_remote || active == bit;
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
    if (!space || space->root || space->owned_pages || space->pending_unmaps)
        return -1;

    /* Creation is single-owner before publication; never reinitialize a live lock. */
    space->lock = (struct pros_ticket_lock)PROS_TICKET_LOCK_INITIALIZER;
    __atomic_store_n(&space->active_cpu_mask, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&space->destroying, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&space->user_range_pins, 0u, __ATOMIC_RELAXED);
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
    space->pending_unmaps = 0;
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
    if (__atomic_load_n(&space->active_cpu_mask, __ATOMIC_ACQUIRE) != 0u)
        __asm__ volatile ("invlpg (%0)" : : "r"(virtual_address) : "memory");
    return 0;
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

#define ADDRESS_SPACE_TLB_POLL_LIMIT 100000u

#ifndef PROSENJIT_HOST_TEST
static int address_space_tlb_send_fixed_ipi(void *context,
                                            uint8_t destination_apic_id,
                                            uint8_t vector)
{
    const struct pros_apic_lapic_probe *probe = kernel_cpu_lapic_probe();
    (void)context;
    if (!probe || vector != PROS_APIC_VECTOR_TLB_SHOOTDOWN)
        return PROS_APIC_EUNSUPPORTED;
    return pros_apic_send_ipi(probe, destination_apic_id,
                              PROS_APIC_IPI_FIXED, vector, 1u, 0u);
}
static void address_space_tlb_pause(void *context)
{
    (void)context;
    __asm__ volatile ("pause" ::: "memory");
}

static void address_space_tlb_invalidate_page(void *context,
                                               uint64_t virtual_address)
{
    (void)context;
    __asm__ volatile ("invlpg (%0)" :
                      : "r"((void *)(uintptr_t)virtual_address) : "memory");
}

/*
 * A caller may be resumed on a CPU that was part of the original residency
 * snapshot. Never send a fixed IPI to ourselves with IF=0: consume that
 * target's already-published generation locally, then let the ordinary wait
 * retire its matching ACK. Any later hardware duplicate is EOI'd as stale.
 */
static int address_space_tlb_service_local_target(
    struct pros_cpu_local *current,
    struct pros_tlb_pending_unmap *pending)
{
    uint32_t cpu_id;
    uint64_t bit;
    uint64_t generation;
    uint64_t acknowledged;
    int rc;

    if (!current || !pending)
        return PROS_TLB_SHOOTDOWN_ESTATE;
    cpu_id = current->logical_id;
    if (cpu_id >= PROS_CPU_TOPOLOGY_MAX_CPUS)
        return PROS_TLB_SHOOTDOWN_ESTATE;
    bit = 1ULL << cpu_id;
    if ((pending->ticket.pending_mask & bit) == 0u)
        return PROS_TLB_SHOOTDOWN_OK;

    generation = pending->ticket.generation[cpu_id];
    if (generation == 0u)
        return PROS_TLB_SHOOTDOWN_ESTATE;
    acknowledged = __atomic_load_n(&current->tlb_ipi_ack_generation,
                                   __ATOMIC_ACQUIRE);
    if (acknowledged == generation)
        return PROS_TLB_SHOOTDOWN_OK;
    if (__atomic_load_n(&current->tlb_ipi_request_generation,
                        __ATOMIC_ACQUIRE) != generation)
        return PROS_TLB_SHOOTDOWN_ESTATE;

    rc = pros_cpu_local_tlb_request_handle(
        current, address_space_tlb_invalidate_page, 0);
    if (rc != PROS_CPU_LOCAL_OK &&
        __atomic_load_n(&current->tlb_ipi_ack_generation,
                        __ATOMIC_ACQUIRE) != generation)
        return PROS_TLB_SHOOTDOWN_ESTATE;
    return __atomic_load_n(&current->tlb_ipi_ack_generation,
                           __ATOMIC_ACQUIRE) == generation
        ? PROS_TLB_SHOOTDOWN_OK : PROS_TLB_SHOOTDOWN_ESTATE;
}
#endif

#ifndef PROSENJIT_HOST_TEST
static int address_space_tlb_shootdown_wait(
    const struct pros_cpu_local_registry *registry,
    struct pros_cpu_local *current,
    struct pros_tlb_pending_unmap *pending,
    const struct pros_tlb_shootdown_ops *ops)
{
    int rc;
    if (!registry || !current || !pending || !ops)
        return PROS_TLB_SHOOTDOWN_ESTATE;
    rc = address_space_tlb_service_local_target(current, pending);
    if (rc != PROS_TLB_SHOOTDOWN_OK)
        return rc;
    return pros_tlb_shootdown_wait(
        registry, &pending->ticket, ops, ADDRESS_SPACE_TLB_POLL_LIMIT);
}
#endif

static int address_space_tlb_shootdown_progress(
    const struct pros_address_space *space,
    struct pros_tlb_pending_unmap *pending)
{
#ifdef PROSENJIT_HOST_TEST
    (void)space;
    (void)pending;
    return PROS_TLB_SHOOTDOWN_ESTATE;
#else
    struct pros_cpu_local *current = kernel_cpu_current_local();
    struct pros_cpu_local_registry *registry = kernel_cpu_local_registry();
    struct pros_tlb_shootdown_ops ops;
    uint64_t active_mask;
    uint32_t initiator_id;
    int last_rc = PROS_TLB_SHOOTDOWN_EBUSY;

    if (!space || !pending || !current || !registry)
        return PROS_TLB_SHOOTDOWN_ESTATE;
    if (pending->ticket.magic == 0u) {
        active_mask = pending->active_cpu_mask;
        initiator_id = pending->initiator_cpu_id;
        if (active_mask == 0u)
            return PROS_TLB_SHOOTDOWN_OK;
        if (current->logical_id != initiator_id)
            return PROS_TLB_SHOOTDOWN_ESTATE;
        if (initiator_id >= 64u ||
            (active_mask & (1ULL << initiator_id)) == 0u)
            return PROS_TLB_SHOOTDOWN_ESTATE;
        if ((active_mask & ~(1ULL << initiator_id)) == 0u)
            return PROS_TLB_SHOOTDOWN_OK;
    } else {
        initiator_id = pending->ticket.initiator_cpu_id;
        /*
         * A retry may run on another CPU. Keep the original initiator and
         * target set from the ticket; if the retrying CPU is one of those
         * targets, address_space_tlb_shootdown_wait() handles its pending
         * generation locally instead of sending an IPI to itself.
         */
        if (initiator_id >= PROS_CPU_TOPOLOGY_MAX_CPUS)
            return PROS_TLB_SHOOTDOWN_ESTATE;
        active_mask = pending->ticket.target_mask | (1ULL << initiator_id);
    }
    ops.context = 0;
    ops.send_fixed_ipi = address_space_tlb_send_fixed_ipi;
    ops.pause = address_space_tlb_pause;
    for (uint32_t attempt = 0u; attempt < 4u; ++attempt) {
        int start_rc = pros_tlb_shootdown_start(
            registry, active_mask, initiator_id,
            pending->virtual_address, &pending->ticket);
        if (start_rc == PROS_TLB_SHOOTDOWN_OK)
            return address_space_tlb_shootdown_wait(
                registry, current, pending, &ops);
        if (pending->ticket.pending_mask != 0u) {
            int wait_rc = address_space_tlb_shootdown_wait(
                registry, current, pending, &ops);
            if (wait_rc == PROS_TLB_SHOOTDOWN_ETIMEOUT ||
                wait_rc == PROS_TLB_SHOOTDOWN_ETRANSPORT ||
                wait_rc == PROS_TLB_SHOOTDOWN_ESTATE)
                return wait_rc;
            if (pending->ticket.pending_mask != 0u)
                return wait_rc;
        }
        if (start_rc != PROS_TLB_SHOOTDOWN_EBUSY &&
            start_rc != PROS_TLB_SHOOTDOWN_ESTATE)
            return start_rc;
        last_rc = start_rc;
    }
    return last_rc;
#endif
}

static void address_space_release_pending_tables(
    struct pros_tlb_pending_unmap *pending)
{
    if (pending->free_pt)
        physical_page_free((uint64_t)(uintptr_t)pending->free_pt);
    if (pending->free_pd)
        physical_page_free((uint64_t)(uintptr_t)pending->free_pd);
    if (pending->free_pdpt)
        physical_page_free((uint64_t)(uintptr_t)pending->free_pdpt);
    pending->free_pt = 0;
    pending->free_pd = 0;
    pending->free_pdpt = 0;
}

static struct pros_tlb_pending_unmap **address_space_find_pending_unmap(
    struct pros_address_space *space, uint64_t virtual_address)
{
    struct pros_tlb_pending_unmap **link = &space->pending_unmaps;
    while (*link) {
        if ((*link)->virtual_address == virtual_address)
            return link;
        link = &(*link)->next;
    }
    return 0;
}
static int address_space_has_pending_unmap(
    struct pros_address_space *space, uint64_t virtual_address)
{
    return address_space_find_pending_unmap(space, virtual_address) != 0;
}

static int address_space_finish_pending_unmap_locked(
    struct pros_address_space *space,
    struct pros_tlb_pending_unmap **link,
    uint64_t *physical_address_out)
{
    struct pros_tlb_pending_unmap *pending;
    if (!space || !link || !*link)
        return -1;
    pending = *link;
    if (pending->progress_busy == 0u)
        return -1;
    *link = pending->next;
    address_space_release_pending_tables(pending);
    if (physical_address_out)
        *physical_address_out = pending->physical_address;
    else if (pending->owned)
        physical_page_free(pending->physical_address);
    if (pending->owned)
        kfree(pending->owned);
    kfree(pending);
    return 0;
}

/* Remote IPI/ACK waits are never performed while holding space->lock. */
static int address_space_progress_pending_unmap(
    struct pros_address_space *space,
    struct pros_tlb_pending_unmap *pending,
    uint64_t *physical_address_out)
{
    struct pros_tlb_pending_unmap **link;
    uint64_t irq;
    int rc;
    if (!space || !pending)
        return -1;

    rc = address_space_tlb_shootdown_progress(space, pending);
    irq = pros_ticket_lock_acquire(&space->lock);
    link = address_space_find_pending_unmap(space, pending->virtual_address);
    if (!link || *link != pending || pending->progress_busy == 0u) {
        pros_ticket_lock_release(&space->lock, irq);
        return -1;
    }
    if (rc == PROS_TLB_SHOOTDOWN_OK) {
        rc = address_space_finish_pending_unmap_locked(
            space, link, physical_address_out);
        pros_ticket_lock_release(&space->lock, irq);
        return rc;
    }

    pending->progress_busy = 0u;
    pros_ticket_lock_release(&space->lock, irq);
    return -6;
}

/*
 * Destroy closes new CPU residency, then advances each pending generation
 * outside space->lock. A pending operation already owned by an unmap caller
 * causes a fail-closed retry rather than a spin or double-free.
 */
static int address_space_reap_all_pending(struct pros_address_space *space)
{
    if (!space)
        return -1;

    for (;;) {
        struct pros_tlb_pending_unmap *pending;
        struct pros_tlb_pending_unmap **link;
        uint64_t irq = pros_ticket_lock_acquire(&space->lock);
        pending = space->pending_unmaps;
        if (!pending) {
            pros_ticket_lock_release(&space->lock, irq);
            return 0;
        }
        if (pending->progress_busy != 0u) {
            pros_ticket_lock_release(&space->lock, irq);
            return -1;
        }
        pending->progress_busy = 1u;
        pros_ticket_lock_release(&space->lock, irq);

        int rc = address_space_tlb_shootdown_progress(space, pending);

        irq = pros_ticket_lock_acquire(&space->lock);
        link = address_space_find_pending_unmap(space,
                                                pending->virtual_address);
        if (!link || *link != pending || pending->progress_busy == 0u) {
            pros_ticket_lock_release(&space->lock, irq);
            return -1;
        }
        if (rc != PROS_TLB_SHOOTDOWN_OK) {
            pending->progress_busy = 0u;
            pros_ticket_lock_release(&space->lock, irq);
            return -1;
        }
        *link = pending->next;
        address_space_release_pending_tables(pending);
        if (pending->owned) {
            physical_page_free(pending->physical_address);
            kfree(pending->owned);
        }
        kfree(pending);
        pros_ticket_lock_release(&space->lock, irq);
    }
}

static int address_space_unmap_user_page_impl(struct pros_address_space *space,
                                  uint64_t virtual_address) {
    struct pros_tlb_pending_unmap *pending;
    struct pros_owned_page **owned_link;
    uint64_t e;
    uint64_t *pdpt;
    uint64_t *pd;
    uint64_t *pt;
    uint32_t pml4i, pdpti, pdi, pti;

    if (!space || !space->root || !user_va_valid(virtual_address))
        return -1;
    pending = (struct pros_tlb_pending_unmap *)kmalloc(sizeof(*pending));
    if (!pending)
        return -5;
    pending->virtual_address = virtual_address;
    pending->physical_address = 0u;
    pending->free_pt = 0;
    pending->free_pd = 0;
    pending->free_pdpt = 0;
    pending->owned = 0;
    pending->active_cpu_mask = __atomic_load_n(
        &space->active_cpu_mask, __ATOMIC_ACQUIRE);
    pending->initiator_cpu_id = 0u;
    pending->progress_busy = 1u;
    if (pending->active_cpu_mask != 0u) {
        if (address_space_current_cpu_id(&pending->initiator_cpu_id) != 0 ||
            pending->initiator_cpu_id >= 64u ||
            (pending->active_cpu_mask &
             (1ULL << pending->initiator_cpu_id)) == 0u) {
            kfree(pending);
            return -4;
        }
    }
    pending->ticket.magic = 0u;
    pending->ticket.initiator_cpu_id = 0u;
    pending->ticket.virtual_address = 0u;
    pending->ticket.target_mask = 0u;
    pending->ticket.started_mask = 0u;
    pending->ticket.pending_mask = 0u;
    for (uint32_t i = 0u; i < PROS_CPU_TOPOLOGY_MAX_CPUS; ++i)
        pending->ticket.generation[i] = 0u;
    pending->next = 0;

    pml4i = PML4_INDEX(virtual_address);
    pdpti = PDPT_INDEX(virtual_address);
    pdi = PD_INDEX(virtual_address);
    pti = PT_INDEX(virtual_address);
    e = space->root[pml4i];
    if (!(e & PROSENJIT_PAGE_PRESENT) || !(e & PROSENJIT_PAGE_USER) ||
        (e & LARGE_PAGE_FLAG))
        goto not_mapped;
    pdpt = (uint64_t *)(uintptr_t)(e & PAGE_MASK);
    e = pdpt[pdpti];
    if (!(e & PROSENJIT_PAGE_PRESENT) || !(e & PROSENJIT_PAGE_USER) ||
        (e & LARGE_PAGE_FLAG))
        goto not_mapped;
    pd = (uint64_t *)(uintptr_t)(e & PAGE_MASK);
    e = pd[pdi];
    if (!(e & PROSENJIT_PAGE_PRESENT) || !(e & PROSENJIT_PAGE_USER) ||
        (e & LARGE_PAGE_FLAG))
        goto not_mapped;
    pt = (uint64_t *)(uintptr_t)(e & PAGE_MASK);
    e = pt[pti];
    if (!(e & PROSENJIT_PAGE_PRESENT) || !(e & PROSENJIT_PAGE_USER))
        goto not_mapped;
    pending->physical_address = e & PAGE_MASK;

    owned_link = &space->owned_pages;
    while (*owned_link) {
        if ((*owned_link)->virtual_address == virtual_address) {
            pending->owned = *owned_link;
            *owned_link = pending->owned->next;
            pending->owned->next = 0;
            break;
        }
        owned_link = &(*owned_link)->next;
    }

    /* Detach the leaf before shootdown; retain all backing resources for ACK. */
    pt[pti] = 0u;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    __asm__ volatile ("invlpg (%0)" : : "r"(virtual_address) : "memory");
    if (table_empty(pt)) {
        pd[pdi] = 0u;
        pending->free_pt = pt;
    }
    if (table_empty(pd)) {
        pdpt[pdpti] = 0u;
        pending->free_pd = pd;
    }
    if (table_empty(pdpt)) {
        space->root[pml4i] = 0u;
        pending->free_pdpt = pdpt;
    }

    /*
     * Publish the quarantined record while still holding space->lock. The
     * public wrapper releases the lock before progressing the remote barrier.
     */
    pending->next = space->pending_unmaps;
    space->pending_unmaps = pending;
    return ADDRESS_SPACE_UNMAP_STAGED;

not_mapped:
    kfree(pending);
    return -1;
}

static int address_space_destroy_impl(struct pros_address_space *space) {
    if (!space || !space->root)
        return -1;
    if (space->pending_unmaps)
        return -4;
    if (__atomic_load_n(&space->user_range_pins, __ATOMIC_ACQUIRE) != 0u)
        return -5;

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
    if (!space->root ||
        __atomic_load_n(&space->destroying, __ATOMIC_ACQUIRE) != 0u) {
        pros_ticket_lock_release(&space->lock, irq);
        return -1;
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
    __atomic_fetch_and(&space->active_cpu_mask, ~mask, __ATOMIC_RELEASE);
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
        __atomic_load_n(&space->destroying, __ATOMIC_ACQUIRE) != 0u ||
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
    if (space->root &&
        !address_space_has_pending_unmap(space, virtual_address) &&
        address_space_mutation_allowed_locked(space, 0u))
        rc = address_space_map_user_page_impl(
            space, virtual_address, physical_address, flags);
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
    if (space->root &&
        !address_space_has_pending_unmap(space, virtual_address) &&
        address_space_mutation_allowed_locked(space, 0u))
        rc = address_space_map_user_page_owned_impl(
            space, virtual_address, physical_address, flags);
    pros_ticket_lock_release(&space->lock, irq);
    return rc;
}

int address_space_unmap_user_page(struct pros_address_space *space,
                                  uint64_t virtual_address,
                                  uint64_t *physical_address_out)
{
    struct pros_tlb_pending_unmap **pending_link;
    struct pros_tlb_pending_unmap *pending = 0;
    int rc = -4;

    if (!space)
        return -1;
    if (physical_address_out)
        *physical_address_out = 0u;

    /*
     * Keep the coordinator on one CPU while it stages and waits for this
     * generation. The space lock is released before IPI waits, but IF remains
     * clear so the LAPIC ICR API is legal and the stack cannot migrate mid-wait.
     */
    uint64_t caller_irq = pros_irq_save_disable();
    uint64_t irq = pros_ticket_lock_acquire(&space->lock);
    if (__atomic_load_n(&space->destroying, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&space->user_range_pins, __ATOMIC_ACQUIRE) == 0u) {
        pending_link = address_space_find_pending_unmap(space,
                                                        virtual_address);
        if (pending_link) {
            pending = *pending_link;
            if (pending->progress_busy == 0u) {
                pending->progress_busy = 1u;
                rc = ADDRESS_SPACE_UNMAP_STAGED;
            } else {
                rc = -6;
            }
        } else if (space->root &&
                   address_space_mutation_allowed_locked(space, 1u)) {
            rc = address_space_unmap_user_page_impl(space, virtual_address);
            if (rc == ADDRESS_SPACE_UNMAP_STAGED)
                pending = space->pending_unmaps;
        }
    }
    if (__atomic_load_n(&space->user_range_pins, __ATOMIC_ACQUIRE) != 0u &&
        rc == -4)
        rc = -7;
    pros_ticket_lock_release(&space->lock, irq);

    if (pending)
        rc = address_space_progress_pending_unmap(
            space, pending, physical_address_out);
    pros_irq_restore(caller_irq);
    return rc;
}

int address_space_can_destroy(const struct pros_address_space *space)
{
    struct pros_address_space *mutable_space =
        (struct pros_address_space *)space;
    uint64_t caller_irq;
    uint64_t irq;
    int rc = 0;

    if (!space)
        return -1;
    caller_irq = pros_irq_save_disable();
    irq = pros_ticket_lock_acquire(&mutable_space->lock);
    if (!space->root)
        rc = -1;
    else if (__atomic_load_n(&space->destroying, __ATOMIC_ACQUIRE) != 0u)
        rc = -3;
    else if (space->pending_unmaps)
        rc = -4;
    else if (__atomic_load_n(&space->user_range_pins, __ATOMIC_ACQUIRE) != 0u)
        rc = -5;
    else if (__atomic_load_n(&space->active_cpu_mask, __ATOMIC_ACQUIRE) != 0u)
        rc = -3;
#ifndef PROSENJIT_HOST_TEST
    else {
        uint64_t current_cr3;
        __asm__ volatile ("mov %%cr3, %0" : "=r"(current_cr3) : : "memory");
        if ((current_cr3 & PAGE_MASK) ==
            ((uint64_t)(uintptr_t)space->root & PAGE_MASK))
            rc = -2;
    }
#endif
    pros_ticket_lock_release(&mutable_space->lock, irq);
    pros_irq_restore(caller_irq);
    return rc;
}

/*
 * Reserve teardown before releasing any process-owned resource. The gate is
 * published under the same lock used by map/unmap/pin/CPU-entry operations.
 * Pending unmaps are allowed: the reservation prevents new mutations while
 * the existing TLB acknowledgements are drained by the commit operation.
 */
/*
 * Read-only admission check for a future destroy reservation. Existing
 * pending unmaps are permitted because the reserved commit drains them; all
 * new map/pin/CPU-entry operations are blocked only once reserve succeeds.
 */
int address_space_can_reserve_destroy(const struct pros_address_space *space)
{
    struct pros_address_space *mutable_space =
        (struct pros_address_space *)space;
    uint64_t irq;
    uint64_t caller_irq;
    int rc = 0;

    if (!space)
        return -1;
    caller_irq = pros_irq_save_disable();
    irq = pros_ticket_lock_acquire(&mutable_space->lock);
    if (!space->root ||
        __atomic_load_n(&space->destroying, __ATOMIC_ACQUIRE) != 0u)
        rc = -1;
    else if (__atomic_load_n(&space->active_cpu_mask, __ATOMIC_ACQUIRE) != 0u ||
             __atomic_load_n(&space->user_range_pins, __ATOMIC_ACQUIRE) != 0u)
        rc = -3;
#ifndef PROSENJIT_HOST_TEST
    else {
        uint64_t current_cr3;
        __asm__ volatile ("mov %%cr3, %0" : "=r"(current_cr3) : : "memory");
        if ((current_cr3 & PAGE_MASK) ==
            ((uint64_t)(uintptr_t)space->root & PAGE_MASK))
            rc = -2;
    }
#endif
    pros_ticket_lock_release(&mutable_space->lock, irq);
    pros_irq_restore(caller_irq);
    return rc;
}

int address_space_destroy_reserve(struct pros_address_space *space)
{
    uint64_t irq;
    uint64_t caller_irq;
    int rc = 0;

    if (!space)
        return -1;

    caller_irq = pros_irq_save_disable();
    irq = pros_ticket_lock_acquire(&space->lock);
    if (!space->root ||
        __atomic_load_n(&space->destroying, __ATOMIC_ACQUIRE) != 0u)
        rc = -1;
    else if (__atomic_load_n(&space->active_cpu_mask, __ATOMIC_ACQUIRE) != 0u ||
             __atomic_load_n(&space->user_range_pins, __ATOMIC_ACQUIRE) != 0u)
        rc = -3;
#ifndef PROSENJIT_HOST_TEST
    else {
        uint64_t current_cr3;
        __asm__ volatile ("mov %%cr3, %0" : "=r"(current_cr3) : : "memory");
        if ((current_cr3 & PAGE_MASK) ==
            ((uint64_t)(uintptr_t)space->root & PAGE_MASK))
            rc = -2;
    }
#endif
    if (rc == 0)
        __atomic_store_n(&space->destroying, 1u, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&space->lock, irq);
    pros_irq_restore(caller_irq);
    return rc;
}

/*
 * Commit a previously reserved destroy. On failure the reservation remains
 * held so the owner can retry after a transient TLB-progress failure or
 * explicitly abort without losing the address-space object.
 */
int address_space_destroy_reserved(struct pros_address_space *space)
{
    int rc;
    uint64_t irq;
    uint64_t caller_irq;

    if (!space)
        return -1;

    caller_irq = pros_irq_save_disable();
    irq = pros_ticket_lock_acquire(&space->lock);
    if (!space->root ||
        __atomic_load_n(&space->destroying, __ATOMIC_ACQUIRE) == 0u) {
        pros_ticket_lock_release(&space->lock, irq);
        pros_irq_restore(caller_irq);
        return -1;
    }
    if (__atomic_load_n(&space->active_cpu_mask, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&space->user_range_pins, __ATOMIC_ACQUIRE) != 0u) {
        pros_ticket_lock_release(&space->lock, irq);
        pros_irq_restore(caller_irq);
        return -3;
    }
    pros_ticket_lock_release(&space->lock, irq);

    rc = address_space_reap_all_pending(space);

    irq = pros_ticket_lock_acquire(&space->lock);
    if (__atomic_load_n(&space->destroying, __ATOMIC_ACQUIRE) == 0u ||
        !space->root)
        rc = -1;
    else if (rc == 0)
        rc = address_space_destroy_impl(space);
    else
        rc = -4;
    /* Keep destroying set on both success and failure: a dead or reserved
     * object must never reopen admission to map/pin/CPU-entry operations. */
    pros_ticket_lock_release(&space->lock, irq);
    pros_irq_restore(caller_irq);
    return rc;
}

int address_space_destroy_abort(struct pros_address_space *space)
{
    uint64_t irq;
    uint64_t caller_irq;

    if (!space)
        return -1;
    caller_irq = pros_irq_save_disable();
    irq = pros_ticket_lock_acquire(&space->lock);
    if (!space->root ||
        __atomic_load_n(&space->destroying, __ATOMIC_ACQUIRE) == 0u) {
        pros_ticket_lock_release(&space->lock, irq);
        pros_irq_restore(caller_irq);
        return -1;
    }
    __atomic_store_n(&space->destroying, 0u, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&space->lock, irq);
    pros_irq_restore(caller_irq);
    return 0;
}

/* Compatibility wrapper for callers that do not need a staged reservation. */
int address_space_destroy(struct pros_address_space *space)
{
    int rc = address_space_destroy_reserve(space);
    if (rc != 0)
        return rc;
    rc = address_space_destroy_reserved(space);
    if (rc != 0)
        (void)address_space_destroy_abort(space);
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

int address_space_pin_user_range(struct pros_address_space *space,
                                 uint64_t virtual_address,
                                 uint64_t size,
                                 int write_access,
                                 struct pros_user_range_pin *pin)
{
    int rc = -1;
    if (!space || !pin)
        return -1;
    pin->space = 0;
    pin->active = 0u;
    uint64_t irq = pros_ticket_lock_acquire(&space->lock);
    uint32_t pins = __atomic_load_n(&space->user_range_pins, __ATOMIC_RELAXED);
    if (space->root &&
        __atomic_load_n(&space->destroying, __ATOMIC_ACQUIRE) == 0u &&
        pins != UINT32_MAX &&
        address_space_validate_user_range_impl(
            space, virtual_address, size, write_access) == 0) {
        __atomic_store_n(&space->user_range_pins, pins + 1u, __ATOMIC_RELEASE);
        pin->space = space;
        pin->active = 1u;
        rc = 0;
    }
    pros_ticket_lock_release(&space->lock, irq);
    return rc;
}

int address_space_unpin_user_range(struct pros_user_range_pin *pin)
{
    struct pros_address_space *space;
    int rc = -1;
    if (!pin || pin->active != 1u || !pin->space)
        return -1;
    space = pin->space;
    uint64_t irq = pros_ticket_lock_acquire(&space->lock);
    uint32_t pins = __atomic_load_n(&space->user_range_pins, __ATOMIC_ACQUIRE);
    if (pins != 0u) {
        __atomic_store_n(&space->user_range_pins, pins - 1u, __ATOMIC_RELEASE);
        pin->space = 0;
        pin->active = 0u;
        rc = 0;
    }
    pros_ticket_lock_release(&space->lock, irq);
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
    struct pros_user_range_pin pin_a = { 0 };
    struct pros_user_range_pin pin_b = { 0 };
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

    /*
     * A range pin is acquired under the same page-tree lock as unmap/destroy.
     * Multiple independent users must all retire before any frame can be
     * detached or the address space can be destroyed.
     */
    if (address_space_pin_user_range(&space, PROSENJIT_USER_TEST_VA,
                                     PROSENJIT_PAGE_SIZE, 0, &pin_a) != 0 ||
        address_space_pin_user_range(&space, PROSENJIT_USER_TEST_VA,
                                     PROSENJIT_PAGE_SIZE, 1, &pin_b) != 0 ||
        __atomic_load_n(&space.user_range_pins, __ATOMIC_ACQUIRE) != 2u ||
        address_space_unmap_user_page(&space, PROSENJIT_USER_TEST_VA,
                                      &translated) != -7 ||
        translated != 0u ||
        address_space_destroy(&space) != -3 ||
        address_space_unpin_user_range(&pin_a) != 0 ||
        address_space_unmap_user_page(&space, PROSENJIT_USER_TEST_VA,
                                      &translated) != -7 ||
        address_space_unpin_user_range(&pin_b) != 0 ||
        __atomic_load_n(&space.user_range_pins, __ATOMIC_ACQUIRE) != 0u ||
        address_space_unpin_user_range(&pin_b) == 0 ||
        address_space_unmap_user_page(&space, PROSENJIT_USER_TEST_VA,
                                      &translated) != 0 ||
        translated != physical ||
        address_space_translate_user(&space, PROSENJIT_USER_TEST_VA,
                                     &translated, &flags) == 0) {
        if (pin_a.active)
            (void)address_space_unpin_user_range(&pin_a);
        if (pin_b.active)
            (void)address_space_unpin_user_range(&pin_b);
        int still_owned = 0;
        for (struct pros_owned_page *it = space.owned_pages; it; it = it->next) {
            if (it->physical_address == physical) {
                still_owned = 1;
                break;
            }
        }
        if (!still_owned)
            physical_page_free(physical);
        (void)address_space_destroy(&space);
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
     * A reserved destroy must close every admission path atomically. Aborting
     * the reservation reopens the still-live address space without losing
     * mappings; a successful reserved commit leaves the dead object closed.
     */
    uint64_t reserve_physical = physical_page_alloc_user();
    if (!reserve_physical ||
        address_space_map_user_page(&space, PROSENJIT_USER_TEST_VA,
                                    reserve_physical, PROSENJIT_PAGE_NX) != 0 ||
        address_space_can_reserve_destroy(&space) != 0 ||
        address_space_destroy_reserve(&space) != 0 ||
        address_space_can_reserve_destroy(&space) == 0 ||
        address_space_map_user_page(&space, PROSENJIT_USER_TEST_VA + 0x1000ULL,
                                    reserve_physical, PROSENJIT_PAGE_NX) == 0 ||
        address_space_pin_user_range(&space, PROSENJIT_USER_TEST_VA,
                                     PROSENJIT_PAGE_SIZE, 0, &pin_a) == 0 ||
        address_space_destroy_abort(&space) != 0 ||
        address_space_unmap_user_page(&space, PROSENJIT_USER_TEST_VA,
                                      &translated) != 0 ||
        translated != reserve_physical) {
        if (pin_a.active)
            (void)address_space_unpin_user_range(&pin_a);
        (void)address_space_destroy_abort(&space);
        (void)address_space_destroy(&space);
        if (reserve_physical)
            physical_page_free(reserve_physical);
        return -9;
    }

    /* Reservation admission must reject pre-existing CPU residency. */
    __atomic_store_n(&space.active_cpu_mask, 1u, __ATOMIC_RELEASE);
    if (address_space_destroy_reserve(&space) != -3 ||
        __atomic_load_n(&space.destroying, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_store_n(&space.active_cpu_mask, 0u, __ATOMIC_RELEASE);
        (void)address_space_destroy(&space);
        physical_page_free(reserve_physical);
        return -9;
    }
    __atomic_store_n(&space.active_cpu_mask, 0u, __ATOMIC_RELEASE);
    physical_page_free(reserve_physical);

    uint64_t reserve_probe_physical = physical_page_alloc_user();
    if (!reserve_probe_physical) {
        (void)address_space_destroy(&space);
        return -10;
    }
    if (address_space_destroy_reserve(&space) != 0) {
        physical_page_free(reserve_probe_physical);
        (void)address_space_destroy(&space);
        return -10;
    }
    /* A late residency conflict must retain the reservation for retry. */
    __atomic_store_n(&space.active_cpu_mask, 1u, __ATOMIC_RELEASE);
    if (address_space_destroy_reserved(&space) != -3 ||
        __atomic_load_n(&space.destroying, __ATOMIC_ACQUIRE) != 1u ||
        address_space_map_user_page(&space, PROSENJIT_USER_TEST_VA,
                                    reserve_probe_physical, PROSENJIT_PAGE_NX) == 0) {
        __atomic_store_n(&space.active_cpu_mask, 0u, __ATOMIC_RELEASE);
        (void)address_space_destroy_abort(&space);
        physical_page_free(reserve_probe_physical);
        (void)address_space_destroy(&space);
        return -10;
    }
    __atomic_store_n(&space.active_cpu_mask, 0u, __ATOMIC_RELEASE);
    if (address_space_destroy_reserved(&space) != 0 ||
        space.root != 0 || space.owned_pages != 0 ||
        address_space_destroy_abort(&space) == 0) {
        physical_page_free(reserve_probe_physical);
        return -11;
    }
    physical_page_free(reserve_probe_physical);

    return 0;
}
