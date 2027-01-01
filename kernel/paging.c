#include "paging.h"
#include "memory.h"
#include "ticket_lock.h"

extern char __kernel_start[];
extern char __kernel_end[];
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

static uint64_t mmio_next_virtual;
static uint64_t firmware_next_virtual;
/* Zero until the boot CPU's CPUID-derived physical limit is installed. */
static uint64_t paging_physical_limit;
static struct pros_ticket_lock paging_lock = PROS_TICKET_LOCK_INITIALIZER;

/* Internal helper used by region rollback while paging_lock is already held. */
static int paging_unmap_page_internal(uint64_t virtual_address);

static uint64_t *kernel_pml4;

static int canonical_address(uint64_t address) {
    uint64_t upper = address >> 48;
    uint64_t sign = (address >> 47) & 1ULL;
    return sign ? upper == 0xFFFFULL : upper == 0;
}

static int paging_set_physical_limit_impl(uint64_t exclusive_limit) {
    if (exclusive_limit < (1ULL << 32) ||
        exclusive_limit > (1ULL << 52) ||
        (exclusive_limit & (exclusive_limit - 1u)) != 0u)
        return -1;
    paging_physical_limit = exclusive_limit;
    return 0;
}

int paging_switch_kernel(void) {
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    if (!kernel_pml4) {
        pros_ticket_lock_release(&paging_lock, irq);
        return -1;
    }
    __asm__ volatile ("mov %0, %%cr3"
                      : : "r"((uint64_t)kernel_pml4) : "memory");
    pros_ticket_lock_release(&paging_lock, irq);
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
                                      uint64_t flags, int allow_mmio) {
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
    return paging_map_page_internal(virtual_address, physical_address, flags, 0);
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
            1);
        if (rc != 0) {
            while (mapped != 0u) {
                --mapped;
                paging_unmap_page_internal(virtual_base +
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
    const uint64_t pte_physical_limit = PAGE_MASK + PROSENJIT_PAGE_SIZE;

    if (!kernel_pml4 || !virtual_address || length == 0u ||
        paging_physical_limit == 0u ||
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

    if (firmware_next_virtual == 0u)
        firmware_next_virtual = FIRMWARE_VIRTUAL_BASE;
    virtual_base = (firmware_next_virtual + 0xFFFu) & ~0xFFFULL;
    if (virtual_base >= FIRMWARE_VIRTUAL_LIMIT ||
        rounded_span > FIRMWARE_VIRTUAL_LIMIT - virtual_base)
        return -1;

    while (mapped < pages) {
        /* ACPI reclaim/NVS is RAM: map WB, read-only, and NX. */
        int rc = paging_map_page_internal(
            virtual_base + mapped * PROSENJIT_PAGE_SIZE,
            aligned_physical + mapped * PROSENJIT_PAGE_SIZE,
            PROSENJIT_PAGE_NX, 1);
        if (rc != 0) {
            while (mapped != 0u) {
                --mapped;
                paging_unmap_page_internal(virtual_base +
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
        paging_unmap_page_internal(virtual_base + offset_pages);
}

/*
 * This mapper deliberately does not authorize a physical range. A caller
 * must independently establish that the complete span is safe RAM before
 * using this read-only, NX, uncached alias. No E820 type-2 exception calls it.
 */
static int paging_map_firmware_reserved_region_impl(uint64_t physical_address,
                                                      uint64_t length,
                                                      uint64_t *virtual_address)
{
    uint64_t offset, aligned_physical, span, rounded_span;
    uint64_t virtual_base, pages, mapped = 0u;
    const uint64_t pte_physical_limit = PAGE_MASK + PROSENJIT_PAGE_SIZE;

    if (!kernel_pml4 || !virtual_address || length == 0u ||
        length > PROSENJIT_FIRMWARE_RESERVED_REGION_MAX ||
        paging_physical_limit == 0u ||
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

    if (firmware_next_virtual == 0u)
        firmware_next_virtual = FIRMWARE_VIRTUAL_BASE;
    virtual_base = (firmware_next_virtual + 0xFFFu) & ~0xFFFULL;
    if (virtual_base >= FIRMWARE_VIRTUAL_LIMIT ||
        rounded_span > FIRMWARE_VIRTUAL_LIMIT - virtual_base)
        return -1;

    while (mapped < pages) {
        int rc = paging_map_page_internal(
            virtual_base + mapped * PROSENJIT_PAGE_SIZE,
            aligned_physical + mapped * PROSENJIT_PAGE_SIZE,
            PROSENJIT_PAGE_NX | PROSENJIT_PAGE_WRITE_THROUGH |
                PROSENJIT_PAGE_CACHE_DISABLE,
            1);
        if (rc != 0) {
            while (mapped != 0u) {
                --mapped;
                paging_unmap_page_internal(virtual_base +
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
        paging_unmap_page_internal(virtual_base + offset_pages);
}

static int paging_unmap_page_internal(uint64_t virtual_address) {
    if (!kernel_pml4 || (virtual_address & 0xFFFULL) ||
        !canonical_address(virtual_address)) return -1;
    uint64_t pml4e = kernel_pml4[PML4_INDEX(virtual_address)];
    if (!(pml4e & PROSENJIT_PAGE_PRESENT) || (pml4e & LARGE_PAGE_FLAG)) return -1;
    uint64_t *pdpt = (uint64_t *)(pml4e & PAGE_MASK);
    uint64_t pdpte = pdpt[PDPT_INDEX(virtual_address)];
    if (!(pdpte & PROSENJIT_PAGE_PRESENT) || (pdpte & LARGE_PAGE_FLAG)) return -1;
    uint64_t *pd = (uint64_t *)(pdpte & PAGE_MASK);
    uint64_t pde = pd[PD_INDEX(virtual_address)];
    if (!(pde & PROSENJIT_PAGE_PRESENT) || (pde & LARGE_PAGE_FLAG)) return -1;
    uint64_t *pt = (uint64_t *)(pde & PAGE_MASK);
    if (!(pt[PT_INDEX(virtual_address)] & PROSENJIT_PAGE_PRESENT)) return -1;
    pt[PT_INDEX(virtual_address)] = 0;
    __asm__ volatile ("invlpg (%0)" : : "r"(virtual_address) : "memory");
    return 0;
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


/*
 * Public paging APIs serialize the shared kernel page-table tree. The only
 * nested lock order is paging_lock -> pmm_lock: page-table growth allocates
 * table pages, and PMM never calls back into paging. Local INVLPG is not a
 * remote shootdown; APs must remain offline until the later IPI/ack protocol.
 */
int paging_set_physical_limit(uint64_t exclusive_limit)
{
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    int rc = paging_set_physical_limit_impl(exclusive_limit);
    pros_ticket_lock_release(&paging_lock, irq);
    return rc;
}

int paging_map_page(uint64_t virtual_address, uint64_t physical_address,
                    uint64_t flags)
{
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    int rc = paging_map_page_impl(virtual_address, physical_address, flags);
    pros_ticket_lock_release(&paging_lock, irq);
    return rc;
}

int paging_map_mmio_region(uint64_t physical_address, uint64_t length,
                           uint64_t *virtual_address)
{
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    int rc = paging_map_mmio_region_impl(physical_address, length,
                                         virtual_address);
    pros_ticket_lock_release(&paging_lock, irq);
    return rc;
}

int paging_map_ram_region(uint64_t physical_address, uint64_t length,
                          uint64_t *virtual_address)
{
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    int rc = paging_map_ram_region_impl(physical_address, length,
                                        virtual_address);
    pros_ticket_lock_release(&paging_lock, irq);
    return rc;
}

void paging_unmap_ram_region(uint64_t virtual_address, uint64_t length)
{
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    paging_unmap_ram_region_impl(virtual_address, length);
    pros_ticket_lock_release(&paging_lock, irq);
}

int paging_map_firmware_reserved_region(uint64_t physical_address,
                                        uint64_t length,
                                        uint64_t *virtual_address)
{
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    int rc = paging_map_firmware_reserved_region_impl(
        physical_address, length, virtual_address);
    pros_ticket_lock_release(&paging_lock, irq);
    return rc;
}

void paging_unmap_mmio_region(uint64_t virtual_address, uint64_t length)
{
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    paging_unmap_mmio_region_impl(virtual_address, length);
    pros_ticket_lock_release(&paging_lock, irq);
}

int paging_unmap_page_checked(uint64_t virtual_address)
{
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    int rc = paging_unmap_page_internal(virtual_address);
    pros_ticket_lock_release(&paging_lock, irq);
    return rc;
}

void paging_unmap_page(uint64_t virtual_address)
{
    (void)paging_unmap_page_checked(virtual_address);
}

uint64_t paging_translate(uint64_t virtual_address)
{
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    uint64_t result = paging_translate_impl(virtual_address);
    pros_ticket_lock_release(&paging_lock, irq);
    return result;
}

int paging_query_page(uint64_t virtual_address, uint64_t *flags_out)
{
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    int rc = paging_query_page_impl(virtual_address, flags_out);
    pros_ticket_lock_release(&paging_lock, irq);
    return rc;
}

/*
 * Copy the kernel-owned PML4 template while holding the tree lock. Returning
 * the raw root pointer would let address-space creation race root mutation.
 * User slots [1,255] remain private. All kernel-half slots used by the kernel
 * test/stack, MMIO, and firmware windows already have permanent PDPT pages;
 * address spaces copy those pointers once and later leaf mappings remain
 * visible through every copied root.
 */
int paging_copy_kernel_root_entries(uint64_t *destination)
{
    if (!destination)
        return -1;
    uint64_t irq = pros_ticket_lock_acquire(&paging_lock);
    if (!kernel_pml4) {
        pros_ticket_lock_release(&paging_lock, irq);
        return -1;
    }

    destination[0] = kernel_pml4[0] & ~PROSENJIT_PAGE_USER;
    for (uint32_t i = 256u; i < ENTRIES; ++i)
        destination[i] = kernel_pml4[i];

    pros_ticket_lock_release(&paging_lock, irq);
    return 0;
}

/*
 * Address spaces copy the kernel PML4 template once. Reserve every PML4 slot
 * used by kernel-owned virtual windows before that first copy, so later leaf
 * mappings are installed below PDPT pages already shared by all roots.
 *
 * Keep this list in sync with the kernel test/stack, MMIO, and firmware
 * windows. A new kernel-half window must reserve its PML4 slot here.
 */
static int paging_reserve_shared_kernel_pml4_slots(void)
{
    static const uint32_t shared_slots[] = {
        PML4_INDEX(PROSENJIT_KERNEL_TEST_VA),
        PML4_INDEX(MMIO_VIRTUAL_BASE),
        PML4_INDEX(FIRMWARE_VIRTUAL_BASE)
    };

    for (uint32_t i = 0u;
         i < sizeof(shared_slots) / sizeof(shared_slots[0]); ++i) {
        const uint32_t index = shared_slots[i];
        if (index < 256u || index >= ENTRIES)
            return -1;
        uint64_t *pdpt = ensure_table(kernel_pml4, index,
                                      PROSENJIT_PAGE_WRITABLE);
        if (!pdpt ||
            (kernel_pml4[index] & PROSENJIT_PAGE_USER) != 0u)
            return -1;
    }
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
                                              PROSENJIT_PAGE_NX |
                                              PROSENJIT_PAGE_WRITE_THROUGH |
                                              PROSENJIT_PAGE_CACHE_DISABLE));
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

/*
 * Build the physical==virtual RAM direct map from the PMM's normalized page
 * ownership bitmap. Fully usable 2-MiB extents use huge pages; edge extents
 * containing a reserved page or a memory hole use 4-KiB leaves so no
 * non-usable physical page is accidentally exposed by the direct map.
 *
 * The bootstrap allocator remains capped below 1 GiB while these page tables
 * are built, so every table page is addressable through the old bootstrap map.
 */
static int map_ram_direct_map(void) {
    const uint64_t huge_size = 2ULL * 1024ULL * 1024ULL;
    const uint64_t pages_per_huge = huge_size / PROSENJIT_PAGE_SIZE;
    uint64_t limit = PROSENJIT_PHYS_LIMIT;
    if (paging_physical_limit != 0u && paging_physical_limit < limit)
        limit = paging_physical_limit;
    limit &= ~(huge_size - 1u);

    uint64_t *pdpt = ensure_table(kernel_pml4, 0u, PROSENJIT_PAGE_WRITABLE);
    if (!pdpt) return -1;

    for (uint64_t base = 0u; base < limit; base += huge_size) {
        uint64_t managed = 0u;
        if (physical_memory_extent_managed_pages(base, huge_size, &managed) != 0)
            return -1;
        if (managed == 0u) continue;

        uint32_t pdpt_index = PDPT_INDEX(base);
        uint32_t pd_index = PD_INDEX(base);
        uint64_t *pd = ensure_table(pdpt, pdpt_index,
                                    PROSENJIT_PAGE_WRITABLE);
        if (!pd) return -1;

        if (managed == pages_per_huge) {
            if (pd[pd_index] & PROSENJIT_PAGE_PRESENT) return -1;
            pd[pd_index] = base | PROSENJIT_PAGE_PRESENT |
                           PROSENJIT_PAGE_WRITABLE |
                           PROSENJIT_PAGE_NX | LARGE_PAGE_FLAG;
            continue;
        }

        uint64_t *pt = ensure_table(pd, pd_index,
                                    PROSENJIT_PAGE_WRITABLE);
        if (!pt) return -1;
        for (uint64_t page = 0u; page < pages_per_huge; ++page) {
            uint64_t physical = base + page * PROSENJIT_PAGE_SIZE;
            if (!physical_page_is_managed(physical)) continue;
            uint32_t pti = PT_INDEX(physical);
            if (pt[pti] & PROSENJIT_PAGE_PRESENT) return -1;
            pt[pti] = physical | PROSENJIT_PAGE_PRESENT |
                      PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX;
        }
    }
    return 0;
}

/* Boot-only: construct the shared kernel page tables before AP online publication. */
int paging_init(void) {
    kernel_pml4 = alloc_table();
    if (!kernel_pml4) return -1;

    uint64_t *pdpt = alloc_table();
    if (!pdpt) return -1;
    kernel_pml4[0] = ((uint64_t)pdpt & PAGE_MASK) |
                     PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE;

    /*
     * Replace the broad bootstrap identity map with a RAM-only direct map.
     * Reserved ranges and firmware memory holes are omitted. Kernel image
     * pages are added explicitly below because the image itself is reserved
     * from PMM; the legacy VGA text aperture is mapped as a separate device
     * exception rather than being treated as ordinary RAM.
     */
    if (map_ram_direct_map() != 0)
        return -1;
    if (paging_reserve_shared_kernel_pml4_slots() != 0)
        return -1;
    uint64_t kernel_start = (uint64_t)(uintptr_t)__kernel_start;
    uint64_t kernel_end = (uint64_t)(uintptr_t)__kernel_end;
    if (map_identity_range(kernel_start, kernel_end,
                           PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0 ||
        map_identity_range(0xB8000u, 0xB9000u,
                           PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX |
                               PROSENJIT_PAGE_WRITE_THROUGH |
                               PROSENJIT_PAGE_CACHE_DISABLE) != 0)
        return -1;

    /*
     * Establish the thread-stack PDPT[32] hierarchy beneath the already
     * reserved, supervisor-only PML4[256] slot. Address spaces will copy the
     * stable PML4/PDPT pointer, so later stack leaf mappings are shared.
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
        paging_translate(stack_end - 1u) == 0 ||
        paging_translate(ist1_end - 1u) == 0 ||
        paging_translate(ist2_end - 1u) == 0) {
        paging_unmap_page(PROSENJIT_KERNEL_TEST_VA);
        physical_page_free(test_page);
        return -1;
    }

    __asm__ volatile ("mov %0, %%cr3" : : "r"((uint64_t)kernel_pml4) : "memory");
    /* Reserved low pages must be absent; VGA is a separate explicit mapping. */
    if (paging_translate(0x1000u) != 0u ||
        paging_translate(0xB8000u) != 0xB8000u) {
        paging_unmap_page(PROSENJIT_KERNEL_TEST_VA);
        physical_page_free(test_page);
        return -1;
    }
    /* High pages become allocatable only after the RAM-only direct map is live. */
    if (physical_memory_enable_high_allocations() != 0) {
        paging_unmap_page(PROSENJIT_KERNEL_TEST_VA);
        physical_page_free(test_page);
        return -1;
    }
    paging_unmap_page(PROSENJIT_KERNEL_TEST_VA);
    if (paging_translate(PROSENJIT_KERNEL_TEST_VA) != 0) {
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
    if (paging_map_ram_region(0x40000080ULL, 0x800u, &firmware_va) != 0)
        return -16;
    if ((firmware_va & 0xFFFu) != 0x80u ||
        paging_translate(firmware_va) != 0x40000080ULL ||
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

    /*
     * Verify the dormant, provenance-gated firmware-reserved mapping
     * primitive retains RO/NX/UC attributes. This self-test does not authorize
     * any firmware range or add a caller to the ACPI reader path.
     */
    uint64_t reserved_firmware_va = 0u;
    if (paging_map_firmware_reserved_region(
            0x40000080ULL, 0x800u, &reserved_firmware_va) != 0)
        return -19;
    if ((reserved_firmware_va & 0xFFFu) != 0x80u ||
        paging_translate(reserved_firmware_va) != 0x40000080ULL ||
        paging_query_page(reserved_firmware_va, &flags) != 0 ||
        !(flags & PROSENJIT_PAGE_NX) ||
        !(flags & PROSENJIT_PAGE_CACHE_DISABLE) ||
        !(flags & PROSENJIT_PAGE_WRITE_THROUGH) ||
        (flags & PROSENJIT_PAGE_WRITABLE) != 0u) {
        paging_unmap_ram_region(reserved_firmware_va, 0x800u);
        return -20;
    }
    paging_unmap_ram_region(reserved_firmware_va, 0x800u);
    if (paging_translate(reserved_firmware_va) != 0u)
        return -21;
    if (paging_map_firmware_reserved_region(
            0x40000000ULL, PROSENJIT_FIRMWARE_RESERVED_REGION_MAX + 1u,
            &reserved_firmware_va) == 0)
        return -22;

    /* PCI MMIO BARs commonly live above the allocator's 1-GiB RAM window. */
    if (paging_map_mmio_region(0x40000080ULL, 0x800u, &mmio_va) != 0)
        return -11;
    if (paging_translate(mmio_va) != 0x40000080ULL) {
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

    return 0;
}
