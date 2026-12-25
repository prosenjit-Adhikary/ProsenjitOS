#include "address_space.h"
#include "memory.h"
#include "paging.h"
#include "heap.h"
#include "spinlock.h"

struct pros_owned_page {
    uint64_t virtual_address;
    uint64_t physical_address;
    uint32_t pin_count;
    uint32_t reserved;
    struct pros_owned_page *next;
};

/* Lock-protected registry of live, address-stable one-shot pin tokens. */
static struct pros_usercopy_pin *address_space_active_pins;

/*
 * Serialize owned page mappings and one-shot usercopy pin metadata across
 * CPUs. This coarse lock is intentionally separate from paging_lock; current
 * address-space code never takes paging_lock while holding its lock.
 *
 * It does not provide address-space CPU residency tracking or remote TLB
 * shootdown, so it is not by itself permission to schedule a process on APs.
 */
static struct pros_spinlock address_space_metadata_lock =
    PROS_SPINLOCK_INITIALIZER;

static uint64_t address_space_lock_irqsave(void)
{
    return pros_spin_lock_irqsave(&address_space_metadata_lock);
}

static void address_space_unlock_irqrestore(uint64_t flags)
{
    pros_spin_unlock_irqrestore(&address_space_metadata_lock, flags);
}

static struct pros_owned_page *address_space_find_owned_page(
    struct pros_address_space *space, uint64_t virtual_address)
{
    for (struct pros_owned_page *page = space ? space->owned_pages : 0;
         page; page = page->next) {
        if (page->virtual_address == virtual_address)
            return page;
    }
    return 0;
}

static int address_space_has_pins(const struct pros_address_space *space)
{
    if (!space)
        return 0;
    for (const struct pros_owned_page *page = space->owned_pages;
         page; page = page->next) {
        if (page->pin_count != 0u)
            return 1;
    }
    return 0;
}

#define PAGE_MASK 0x000FFFFFFFFFF000ULL
#define ENTRIES 512u
#define PT_INDEX(va) (((va) >> 12) & 0x1FFu)
#define PD_INDEX(va) (((va) >> 21) & 0x1FFu)
#define PDPT_INDEX(va) (((va) >> 30) & 0x1FFu)
#define PML4_INDEX(va) (((va) >> 39) & 0x1FFu)
#define LARGE_PAGE_FLAG (1ULL << 7)
#define USER_MIN_VA PROSENJIT_USER_CODE_VA

/* Non-locking walkers used only by callers already holding metadata_lock. */
static int address_space_translate_user_impl(
    const struct pros_address_space *space,
    uint64_t virtual_address,
    uint64_t *physical_address_out,
    uint64_t *flags_out);
static int address_space_validate_user_range_impl(
    const struct pros_address_space *space,
    uint64_t virtual_address,
    uint64_t size,
    int write_access);

extern uint64_t *paging_kernel_root(void);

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
    for (uint32_t i = 256; i < ENTRIES; ++i)
        root[i] = kernel_root[i];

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

int address_space_map_user_page(struct pros_address_space *space,
                                uint64_t virtual_address,
                                uint64_t physical_address,
                                uint64_t flags)
{
    uint64_t irq_flags = address_space_lock_irqsave();
    int rc = address_space_map_user_page_impl(
        space, virtual_address, physical_address, flags);
    address_space_unlock_irqrestore(irq_flags);
    return rc;
}

static int address_space_map_user_page_owned_impl(struct pros_address_space *space,
                                      uint64_t virtual_address,
                                      uint64_t physical_address,
                                      uint64_t flags) {
    if (!space || !space->root)
        return PROS_ADDRESS_SPACE_MAP_ESPACE;
    if (!user_va_valid(virtual_address))
        return PROS_ADDRESS_SPACE_MAP_EVA;
    if ((flags & ~(PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX)) != 0 ||
        ((flags & PROSENJIT_PAGE_WRITABLE) && !(flags & PROSENJIT_PAGE_NX)))
        return PROS_ADDRESS_SPACE_MAP_EFLAGS;
    if ((physical_address & 0xFFFULL) ||
        (physical_address & ~PAGE_MASK) != 0 ||
        physical_address == 0 ||
        physical_address >= PROSENJIT_PHYS_LIMIT ||
        paging_translate(physical_address) != physical_address ||
        !physical_page_is_user_mappable(physical_address))
        return PROS_ADDRESS_SPACE_MAP_EPHYS;
    if (physical_already_mapped(space, physical_address))
        return PROS_ADDRESS_SPACE_MAP_EALIAS;
    struct pros_owned_page *owned = (struct pros_owned_page *)kmalloc(sizeof(*owned));
    if (!owned)
        return PROS_ADDRESS_SPACE_MAP_ENOMEM;
    if (address_space_map_user_page_impl(
            space, virtual_address, physical_address, flags) != 0) {
        kfree(owned);
        return PROS_ADDRESS_SPACE_MAP_EPT;
    }
    owned->virtual_address = virtual_address;
    owned->physical_address = physical_address;
    owned->pin_count = 0u;
    owned->reserved = 0u;
    owned->next = space->owned_pages;
    space->owned_pages = owned;
    return 0;
}

int address_space_map_user_page_owned(struct pros_address_space *space,
                                      uint64_t virtual_address,
                                      uint64_t physical_address,
                                      uint64_t flags)
{
    uint64_t irq_flags = address_space_lock_irqsave();
    int rc = address_space_map_user_page_owned_impl(
        space, virtual_address, physical_address, flags);
    address_space_unlock_irqrestore(irq_flags);
    return rc;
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
                                               uint64_t *physical_address_out) {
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
    int was_owned = 0;
    struct pros_owned_page **link = &space->owned_pages;
    while (*link) {
        if ((*link)->virtual_address == virtual_address) {
            struct pros_owned_page *owned = *link;
            if (owned->physical_address != physical)
                return -1;
            if (owned->pin_count != 0u)
                return -3;
            *link = owned->next;
            kfree(owned);
            was_owned = 1;
            break;
        }
        link = &(*link)->next;
    }
    if (physical_address_out)
        *physical_address_out = physical;
    pt[PT_INDEX(virtual_address)] = 0;
    __asm__ volatile ("invlpg (%0)" : : "r"(virtual_address) : "memory");
    /* If an owned mapping is discarded without returning its physical page,
     * release it here rather than silently leaking the ownership transfer. */
    if (was_owned && !physical_address_out)
        physical_page_free(physical);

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
                                  uint64_t *physical_address_out)
{
    uint64_t irq_flags = address_space_lock_irqsave();
    int rc = address_space_unmap_user_page_impl(
        space, virtual_address, physical_address_out);
    address_space_unlock_irqrestore(irq_flags);
    return rc;
}

int address_space_usercopy_pin(const struct pros_address_space *space,
                               uint64_t virtual_address, uint64_t size,
                               int write_access,
                               struct pros_usercopy_pin *pin_out)
{
    if (!space || !pin_out || size == 0u ||
        (write_access != 0 && write_access != 1))
        return -1;

    /*
     * Read and publish the caller-owned token only with local preemption
     * disabled, so timer-driven re-entry cannot observe a half-updated node.
     */
    uint64_t irq_flags = address_space_lock_irqsave();
    int rc = -1;
    if (pin_out->owner != 0 || pin_out->next != 0 ||
        pin_out->active != 0u || pin_out->reserved != 0u ||
        pin_out->virtual_address != 0u || pin_out->size != 0u ||
        !space->root)
        goto out;
    if (address_space_validate_user_range_impl(space, virtual_address, size,
                                              write_access) != 0)
        goto out;

    uint64_t end = virtual_address + size - 1u;
    if (end < virtual_address)
        goto out;

    struct pros_address_space *mutable_space =
        (struct pros_address_space *)(uintptr_t)space;
    uint64_t page = virtual_address & PAGE_MASK;
    for (;;) {
        struct pros_owned_page *owned =
            address_space_find_owned_page(mutable_space, page);
        uint64_t physical = 0u;
        if (!owned || owned->pin_count == UINT32_MAX ||
            address_space_translate_user_impl(space, page, &physical, 0) != 0 ||
            (physical & PAGE_MASK) != owned->physical_address)
            goto out;
        if (page >= (end & PAGE_MASK))
            break;
        page += 0x1000u;
    }

    page = virtual_address & PAGE_MASK;
    for (;;) {
        struct pros_owned_page *owned =
            address_space_find_owned_page(mutable_space, page);
        if (!owned || owned->pin_count == UINT32_MAX)
            goto out;
        ++owned->pin_count;
        if (page >= (end & PAGE_MASK))
            break;
        page += 0x1000u;
    }

    pin_out->owner = space;
    pin_out->next = address_space_active_pins;
    address_space_active_pins = pin_out;
    pin_out->virtual_address = virtual_address;
    pin_out->size = size;
    pin_out->active = 1u;
    rc = 0;

out:
    address_space_unlock_irqrestore(irq_flags);
    return rc;
}

/*
 * Validate the exact registered token, not merely caller-visible token
 * fields. Teardown uses this read-only preflight before cancelling a batch of
 * thread-owned IPC reservations, so a stale/copied pin cannot cause a
 * partially completed process termination.
 */
int address_space_usercopy_pin_valid(
    const struct pros_address_space *space,
    const struct pros_usercopy_pin *pin)
{
    if (!space || !pin)
        return -1;

    uint64_t irq_flags = address_space_lock_irqsave();
    int rc = -1;
    struct pros_usercopy_pin **pin_link = &address_space_active_pins;
    while (*pin_link && *pin_link != pin)
        pin_link = &(*pin_link)->next;
    if (*pin_link != pin || pin->owner != space ||
        pin->active != 1u || pin->reserved != 0u || pin->size == 0u ||
        !space->root)
        goto out;

    uint64_t end = pin->virtual_address + pin->size - 1u;
    if (end < pin->virtual_address ||
        address_space_validate_user_range_impl(
            space, pin->virtual_address, pin->size, 1) != 0)
        goto out;

    struct pros_address_space *mutable_space =
        (struct pros_address_space *)(uintptr_t)space;
    uint64_t page = pin->virtual_address & PAGE_MASK;
    for (;;) {
        struct pros_owned_page *owned =
            address_space_find_owned_page(mutable_space, page);
        uint64_t physical = 0u;
        if (!owned || owned->pin_count == 0u ||
            address_space_translate_user_impl(space, page, &physical, 0) != 0 ||
            (physical & PAGE_MASK) != owned->physical_address)
            goto out;
        if (page >= (end & PAGE_MASK))
            break;
        page += 0x1000u;
    }
    rc = 0;

out:
    address_space_unlock_irqrestore(irq_flags);
    return rc;
}

int address_space_usercopy_unpin(const struct pros_address_space *space,
                                 struct pros_usercopy_pin *pin)
{
    if (!space || !pin)
        return -1;

    uint64_t irq_flags = address_space_lock_irqsave();
    int rc = -1;
    struct pros_usercopy_pin **pin_link = &address_space_active_pins;
    while (*pin_link && *pin_link != pin)
        pin_link = &(*pin_link)->next;
    if (*pin_link != pin || pin->owner != space ||
        pin->active != 1u || pin->reserved != 0u || pin->size == 0u)
        goto out;
    uint64_t end = pin->virtual_address + pin->size - 1u;
    if (!space->root || end < pin->virtual_address ||
        address_space_validate_user_range_impl(space, pin->virtual_address,
                                          pin->size, 0) != 0)
        goto out;

    struct pros_address_space *mutable_space =
        (struct pros_address_space *)(uintptr_t)space;
    uint64_t page = pin->virtual_address & PAGE_MASK;
    for (;;) {
        struct pros_owned_page *owned =
            address_space_find_owned_page(mutable_space, page);
        uint64_t physical = 0u;
        if (!owned || owned->pin_count == 0u ||
            address_space_translate_user_impl(space, page, &physical, 0) != 0 ||
            (physical & PAGE_MASK) != owned->physical_address)
            goto out;
        if (page >= (end & PAGE_MASK))
            break;
        page += 0x1000u;
    }

    page = pin->virtual_address & PAGE_MASK;
    for (;;) {
        struct pros_owned_page *owned =
            address_space_find_owned_page(mutable_space, page);
        if (!owned || owned->pin_count == 0u)
            goto out;
        --owned->pin_count;
        if (page >= (end & PAGE_MASK))
            break;
        page += 0x1000u;
    }

    *pin_link = pin->next;
    pin->owner = 0;
    pin->next = 0;
    pin->virtual_address = 0u;
    pin->size = 0u;
    pin->active = 0u;
    rc = 0;

out:
    address_space_unlock_irqrestore(irq_flags);
    return rc;
}

static int address_space_can_destroy_impl(
    const struct pros_address_space *space)
{
    if (!space || !space->root)
        return 0;

    int no_pins = !address_space_has_pins(space);
    uint64_t current_cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(current_cr3) : : "memory");
    int inactive = (current_cr3 & PAGE_MASK) !=
                   ((uint64_t)(uintptr_t)space->root & PAGE_MASK);
    return no_pins && inactive;
}

int address_space_can_destroy(const struct pros_address_space *space)
{
    if (!space)
        return 0;
    uint64_t lock_flags = address_space_lock_irqsave();
    int result = address_space_can_destroy_impl(space);
    address_space_unlock_irqrestore(lock_flags);
    return result;
}

static int address_space_destroy_impl(struct pros_address_space *space) {
    if (!space || !space->root) return -1;

    /*
     * Never free the page tables currently loaded in CR3. A caller must
     * switch to another address space before destroying the active one.
     */
    if (address_space_has_pins(space)) return -4;
    if (!address_space_can_destroy_impl(space)) return -2;

    /*
     * PML4[0] and PML4[256..511] reference shared kernel mappings and are
     * never owned by this address space. Only user-space PML4[1..255] is
     * recursively owned and released.
     */
    for (uint32_t i = 1; i < 256; ++i) {
        uint64_t entry = space->root[i];
        if (!(entry & PROSENJIT_PAGE_PRESENT) ||
            (entry & LARGE_PAGE_FLAG))
            continue;

        uint64_t *pdpt = (uint64_t *)(uintptr_t)(entry & PAGE_MASK);
        destroy_table(pdpt, 3);
        physical_page_free((uint64_t)(uintptr_t)pdpt);
    }

    struct pros_owned_page *owned = space->owned_pages;
    while (owned) {
        struct pros_owned_page *next = owned->next;
        /* Only still-mapped pages remain in the ownership list. */
        physical_page_free(owned->physical_address);
        kfree(owned);
        owned = next;
    }
    space->owned_pages = 0;
    uint64_t root = (uint64_t)(uintptr_t)space->root;
    space->root = 0;
    physical_page_free(root);
    return 0;
}

int address_space_destroy(struct pros_address_space *space)
{
    uint64_t irq_flags = address_space_lock_irqsave();
    int rc = address_space_destroy_impl(space);
    address_space_unlock_irqrestore(irq_flags);
    return rc;
}

int address_space_switch(struct pros_address_space *space)
{
    if (!space)
        return -1;
    uint64_t lock_flags = address_space_lock_irqsave();
    int rc = -1;
    if (space->root) {
        __asm__ volatile ("mov %0, %%cr3" :
                          : "r"((uint64_t)(uintptr_t)space->root) :
                          "memory");
        rc = 0;
    }
    address_space_unlock_irqrestore(lock_flags);
    return rc;
}

static int address_space_translate_user_impl(
    const struct pros_address_space *space,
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
                                 uint64_t *flags_out)
{
    if (!space)
        return -1;
    uint64_t lock_flags = address_space_lock_irqsave();
    int rc = address_space_translate_user_impl(
        space, virtual_address, physical_address_out, flags_out);
    address_space_unlock_irqrestore(lock_flags);
    return rc;
}

int address_space_validate_user_entry(const struct pros_address_space *space,
                                      uint64_t entry) {
    if (!space)
        return -1;
    uint64_t lock_flags = address_space_lock_irqsave();
    uint64_t physical = 0u;
    uint64_t flags = 0u;
    int rc = -1;
    if (entry >= USER_MIN_VA &&
        entry < 0x0000800000000000ULL &&
        address_space_translate_user_impl(
            space, entry, &physical, &flags) == 0)
        rc = (flags & PROSENJIT_PAGE_NX) == 0u ? 0 : -1;
    address_space_unlock_irqrestore(lock_flags);
    (void)physical;
    return rc;
}

int address_space_validate_user_stack(const struct pros_address_space *space,
                                      uint64_t stack_top) {
    if (!space)
        return -1;
    uint64_t lock_flags = address_space_lock_irqsave();
    uint64_t physical = 0u;
    uint64_t flags = 0u;
    int rc = -1;
    if (stack_top >= USER_MIN_VA + 1u &&
        stack_top < 0x0000800000000000ULL &&
        (stack_top & 0xFULL) == 0u &&
        address_space_translate_user_impl(
            space, stack_top - 1u, &physical, &flags) == 0 &&
        (flags & (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
                  PROSENJIT_PAGE_NX)) ==
            (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
             PROSENJIT_PAGE_NX))
        rc = address_space_validate_user_range_impl(
            space, stack_top - 1u, 1u, 1);
    address_space_unlock_irqrestore(lock_flags);
    (void)physical;
    return rc;
}

static int address_space_validate_user_range_impl(
    const struct pros_address_space *space,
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
                                      int write_access)
{
    if (!space)
        return -1;
    uint64_t lock_flags = address_space_lock_irqsave();
    int rc = address_space_validate_user_range_impl(
        space, virtual_address, size, write_access);
    address_space_unlock_irqrestore(lock_flags);
    return rc;
}

int address_space_selftest(void) {
    struct pros_address_space space = { 0, 0 };
    uint64_t physical = 0;
    uint64_t translated = 0;
    uint64_t flags = 0;
    int alias_map_rc;

    if (address_space_create(&space) != 0)
        return -1;

    /* Invalid mapper arguments must be distinguishable before allocation. */
    uint64_t argument_probe = physical_page_alloc_user();
    if (!argument_probe) {
        address_space_destroy(&space);
        return -10;
    }
    int null_space_rc = address_space_map_user_page_owned(
        0, PROSENJIT_USER_TEST_VA, argument_probe, PROSENJIT_PAGE_NX);
    int invalid_va_rc = address_space_map_user_page_owned(
        &space, PROSENJIT_USER_TEST_VA + 1u, argument_probe,
        PROSENJIT_PAGE_NX);
    int invalid_flags_rc = address_space_map_user_page_owned(
        &space, PROSENJIT_USER_TEST_VA + 0x5000ULL, argument_probe,
        PROSENJIT_PAGE_WRITABLE);
    if (null_space_rc != PROS_ADDRESS_SPACE_MAP_ESPACE ||
        invalid_va_rc != PROS_ADDRESS_SPACE_MAP_EVA ||
        invalid_flags_rc != PROS_ADDRESS_SPACE_MAP_EFLAGS) {
        physical_page_free(argument_probe);
        address_space_destroy(&space);
        return -10;
    }
    physical_page_free(argument_probe);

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

    alias_map_rc = address_space_map_user_page_owned(
        &space, PROSENJIT_USER_TEST_VA + 0x1000ULL, physical,
        PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX);
    if (address_space_map_user_page(&space, PROSENJIT_USER_TEST_VA,
                                    physical, PROSENJIT_PAGE_NX) == 0 ||
        alias_map_rc != PROS_ADDRESS_SPACE_MAP_EALIAS ||
        address_space_validate_user_range(&space, PROSENJIT_USER_TEST_VA,
                                          PROSENJIT_PAGE_SIZE, 0) != 0) {
        address_space_destroy(&space);
        return -5;
    }

    uint64_t second_range_physical = physical_page_alloc_user();
    uint64_t second_range_translated = 0u;
    struct pros_usercopy_pin range_pin = {0};
    struct pros_usercopy_pin range_pin_copy = {0};
    struct pros_usercopy_pin second_range_pin = {0};
    struct pros_address_space peer_space = {0, 0};
    struct pros_usercopy_pin peer_pin = {0};
    uint64_t peer_physical = 0u;
    if (!second_range_physical ||
        address_space_map_user_page_owned(
            &space, PROSENJIT_USER_TEST_VA + 0x1000ULL,
            second_range_physical,
            PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0 ||
        address_space_usercopy_pin(
            &space, PROSENJIT_USER_TEST_VA, 2u * PROSENJIT_PAGE_SIZE,
            1, &range_pin) != 0 ||
        address_space_usercopy_pin_valid(&space, &range_pin) != 0 ||
        ((range_pin_copy = range_pin).active != 1u) ||
        address_space_usercopy_pin_valid(&space, &range_pin_copy) == 0 ||
        address_space_usercopy_pin(
            &space, PROSENJIT_USER_TEST_VA, 2u * PROSENJIT_PAGE_SIZE,
            1, &second_range_pin) != 0 ||
        address_space_usercopy_unpin(&space, &range_pin_copy) == 0 ||
        address_space_create(&peer_space) != 0 ||
        !(peer_physical = physical_page_alloc_user()) ||
        address_space_map_user_page_owned(
            &peer_space, PROSENJIT_USER_TEST_VA, peer_physical,
            PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0 ||
        address_space_usercopy_pin(
            &peer_space, PROSENJIT_USER_TEST_VA, PROSENJIT_PAGE_SIZE,
            1, &peer_pin) != 0 ||
        address_space_usercopy_unpin(&peer_space, &range_pin) == 0 ||
        address_space_unmap_user_page(
            &peer_space, PROSENJIT_USER_TEST_VA, 0) != -3 ||
        address_space_usercopy_unpin(&peer_space, &peer_pin) != 0 ||
        address_space_destroy(&peer_space) != 0 ||
        address_space_unmap_user_page(
            &space, PROSENJIT_USER_TEST_VA, 0) != -3 ||
        address_space_unmap_user_page(
            &space, PROSENJIT_USER_TEST_VA + 0x1000ULL, 0) != -3 ||
        address_space_destroy(&space) != -4 ||
        address_space_can_destroy(&space) != 0 ||
        address_space_usercopy_unpin(&space, &range_pin) != 0 ||
        address_space_usercopy_pin_valid(&space, &range_pin) == 0 ||
        address_space_unmap_user_page(
            &space, PROSENJIT_USER_TEST_VA, 0) != -3 ||
        address_space_usercopy_unpin(&space, &second_range_pin) != 0 ||
        address_space_unmap_user_page(
            &space, PROSENJIT_USER_TEST_VA, &translated) != 0 ||
        translated != physical ||
        address_space_unmap_user_page(
            &space, PROSENJIT_USER_TEST_VA + 0x1000ULL,
            &second_range_translated) != 0 ||
        second_range_translated != second_range_physical ||
        address_space_translate_user(&space, PROSENJIT_USER_TEST_VA,
                                     &translated, &flags) == 0) {
        if (range_pin.active)
            (void)address_space_usercopy_unpin(&space, &range_pin);
        if (second_range_pin.active)
            (void)address_space_usercopy_unpin(&space, &second_range_pin);
        if (peer_pin.active)
            (void)address_space_usercopy_unpin(&peer_space, &peer_pin);
        if (peer_space.root) {
            if (!peer_space.owned_pages && peer_physical)
                physical_page_free(peer_physical);
            (void)address_space_destroy(&peer_space);
        }
        address_space_destroy(&space);
        return -11;
    }

    physical_page_free(physical);
    physical_page_free(second_range_physical);

    /* Generic kernel pages must never be accepted by the user mapper. */
    uint64_t kernel_physical = physical_page_alloc();
    int kernel_owned_rc = address_space_map_user_page_owned(
        &space, PROSENJIT_USER_TEST_VA, kernel_physical,
        PROSENJIT_PAGE_NX);
    if (!kernel_physical ||
        physical_page_is_user_mappable(kernel_physical) ||
        address_space_map_user_page(&space, PROSENJIT_USER_TEST_VA,
                                    kernel_physical, PROSENJIT_PAGE_NX) == 0 ||
        kernel_owned_rc != PROS_ADDRESS_SPACE_MAP_EPHYS) {
        if (kernel_physical) physical_page_free(kernel_physical);
        address_space_destroy(&space);
        return -7;
    }
    physical_page_free(kernel_physical);

    /* Ownership metadata allocation failure must leave the page available. */
    uint64_t metadata_probe = physical_page_alloc_user();
    if (!metadata_probe) {
        address_space_destroy(&space);
        return -8;
    }
    heap_test_fail_after(0u);
    int metadata_map_rc = address_space_map_user_page_owned(
        &space, PROSENJIT_USER_TEST_VA + 0x3000ULL, metadata_probe,
        PROSENJIT_PAGE_NX);
    int metadata_failure_injected = heap_test_fail_was_triggered();
    heap_test_fail_clear();
    if (metadata_map_rc != PROS_ADDRESS_SPACE_MAP_ENOMEM ||
        !metadata_failure_injected ||
        !physical_page_is_user_mappable(metadata_probe)) {
        if (metadata_map_rc == 0) {
            (void)address_space_destroy(&space);
        } else {
            physical_page_free(metadata_probe);
            (void)address_space_destroy(&space);
        }
        return -8;
    }
    physical_page_free(metadata_probe);

    /* Discarding an owned mapping without an output pointer frees its page. */
    uint64_t discard_probe = physical_page_alloc_user();
    if (!discard_probe) {
        address_space_destroy(&space);
        return -9;
    }
    if (address_space_map_user_page_owned(
            &space, PROSENJIT_USER_TEST_VA + 0x4000ULL,
            discard_probe, PROSENJIT_PAGE_NX) != 0) {
        physical_page_free(discard_probe);
        address_space_destroy(&space);
        return -9;
    }
    if (address_space_unmap_user_page(
            &space, PROSENJIT_USER_TEST_VA + 0x4000ULL, 0) != 0 ||
        physical_page_is_user_mappable(discard_probe)) {
        address_space_destroy(&space);
        return -9;
    }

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
