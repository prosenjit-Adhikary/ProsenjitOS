#include "paging.h"
#include "memory.h"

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
#define FIRMWARE_RAM_VIRTUAL_BASE  0xFFFFD00000000000ULL
#define FIRMWARE_RAM_VIRTUAL_LIMIT 0xFFFFE00000000000ULL

static uint64_t mmio_next_virtual;
#define FIRMWARE_RAM_MAPPING_MAX 128u
struct firmware_ram_mapping_record {
    uint64_t virtual_base;
    uint64_t virtual_address;
    uint64_t requested_length;
    uint64_t rounded_span;
    uint8_t active;
};
static struct firmware_ram_mapping_record
    firmware_ram_mappings[FIRMWARE_RAM_MAPPING_MAX];
/* Zero until the boot CPU's CPUID-derived physical limit is installed. */
static uint64_t paging_physical_limit;

static uint64_t *kernel_pml4;

static int canonical_address(uint64_t address) {
    uint64_t upper = address >> 48;
    uint64_t sign = (address >> 47) & 1ULL;
    return sign ? upper == 0xFFFFULL : upper == 0;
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

#define PAGING_MAP_NORMAL 0
#define PAGING_MAP_MMIO 1
#define PAGING_MAP_FIRMWARE_RAM 2

static int paging_map_page_internal(uint64_t virtual_address,
                                    uint64_t physical_address,
                                    uint64_t flags, int mode) {
    uint64_t allowed = PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_USER |
                       PROSENJIT_PAGE_NX;
    if (mode == PAGING_MAP_MMIO)
        allowed |= PROSENJIT_PAGE_WRITE_THROUGH |
                   PROSENJIT_PAGE_CACHE_DISABLE;
    else if (mode == PAGING_MAP_FIRMWARE_RAM)
        allowed = PROSENJIT_PAGE_NX;
    if (!kernel_pml4 ||
        (virtual_address & 0xFFFULL) != 0 ||
        (physical_address & 0xFFFULL) != 0)
        return -1;
    if (!canonical_address(virtual_address) ||
        (mode == PAGING_MAP_NORMAL &&
         physical_address >= PROSENJIT_PHYS_LIMIT) ||
        (mode != PAGING_MAP_NORMAL &&
         (paging_physical_limit == 0u ||
          physical_address >= paging_physical_limit ||
          physical_address >= PAGE_MASK + PROSENJIT_PAGE_SIZE)) ||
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

int paging_map_page(uint64_t virtual_address, uint64_t physical_address,
                    uint64_t flags) {
    return paging_map_page_internal(virtual_address, physical_address, flags,
                                     PAGING_MAP_NORMAL);
}

int paging_map_mmio_region(uint64_t physical_address, uint64_t length,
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
            PAGING_MAP_MMIO);
        if (rc != 0) {
            while (mapped != 0u) {
                --mapped;
                paging_unmap_page(virtual_base +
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


int paging_map_firmware_ram_region(uint64_t physical_address, uint64_t length,
                                   uint64_t *virtual_address) {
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

    uint32_t slot = FIRMWARE_RAM_MAPPING_MAX;
    for (uint32_t i = 0u; i < FIRMWARE_RAM_MAPPING_MAX; ++i) {
        if (!firmware_ram_mappings[i].active) {
            slot = i;
            break;
        }
    }
    if (slot == FIRMWARE_RAM_MAPPING_MAX)
        return -1;

    /* First-fit over live extents: released virtual ranges are reusable. */
    virtual_base = FIRMWARE_RAM_VIRTUAL_BASE;
    for (;;) {
        uint64_t candidate_end;
        uint64_t advance_to = virtual_base;
        int collision = 0;
        if (virtual_base < FIRMWARE_RAM_VIRTUAL_BASE ||
            virtual_base >= FIRMWARE_RAM_VIRTUAL_LIMIT ||
            rounded_span > FIRMWARE_RAM_VIRTUAL_LIMIT - virtual_base)
            return -1;
        candidate_end = virtual_base + rounded_span;
        for (uint32_t i = 0u; i < FIRMWARE_RAM_MAPPING_MAX; ++i) {
            const struct firmware_ram_mapping_record *live =
                &firmware_ram_mappings[i];
            uint64_t live_end;
            if (!live->active)
                continue;
            if (live->rounded_span == 0u ||
                live->virtual_base < FIRMWARE_RAM_VIRTUAL_BASE ||
                live->virtual_base >= FIRMWARE_RAM_VIRTUAL_LIMIT ||
                live->rounded_span >
                    FIRMWARE_RAM_VIRTUAL_LIMIT - live->virtual_base)
                return -1;
            live_end = live->virtual_base + live->rounded_span;
            if (virtual_base < live_end && live->virtual_base < candidate_end) {
                if (live_end > advance_to)
                    advance_to = live_end;
                collision = 1;
            }
        }
        if (!collision)
            break;
        if (advance_to <= virtual_base ||
            advance_to >= FIRMWARE_RAM_VIRTUAL_LIMIT)
            return -1;
        virtual_base = advance_to;
    }
    if (!canonical_address(virtual_base) ||
        !canonical_address(virtual_base + rounded_span - 1u))
        return -1;

    firmware_ram_mappings[slot].virtual_base = virtual_base;
    firmware_ram_mappings[slot].rounded_span = rounded_span;
    firmware_ram_mappings[slot].active = 1u;

    /* Firmware RAM is read-only, NX, and cacheable with the architectural
     * default WB type (PWT=0, PCD=0, PAT=0). It is not device MMIO. */
    while (mapped < pages) {
        int rc = paging_map_page_internal(
            virtual_base + mapped * PROSENJIT_PAGE_SIZE,
            aligned_physical + mapped * PROSENJIT_PAGE_SIZE,
            PROSENJIT_PAGE_NX, PAGING_MAP_FIRMWARE_RAM);
        if (rc != 0) {
            while (mapped != 0u) {
                --mapped;
                paging_unmap_page(virtual_base +
                                  mapped * PROSENJIT_PAGE_SIZE);
            }
            firmware_ram_mappings[slot] =
                (struct firmware_ram_mapping_record){0};
            return rc;
        }
        ++mapped;
    }

    *virtual_address = virtual_base + offset;
    firmware_ram_mappings[slot].virtual_address = *virtual_address;
    firmware_ram_mappings[slot].requested_length = length;
    return 0;
}

void paging_unmap_firmware_ram_region(uint64_t virtual_address,
                                      uint64_t length) {
    if (length == 0u || virtual_address < FIRMWARE_RAM_VIRTUAL_BASE ||
        virtual_address >= FIRMWARE_RAM_VIRTUAL_LIMIT)
        return;

    /* Only the exact live mapping handle and original length may release it. */
    for (uint32_t i = 0u; i < FIRMWARE_RAM_MAPPING_MAX; ++i) {
        struct firmware_ram_mapping_record *record =
            &firmware_ram_mappings[i];
        if (!record->active ||
            record->virtual_address != virtual_address ||
            record->requested_length != length)
            continue;
        if (record->rounded_span == 0u ||
            record->virtual_base < FIRMWARE_RAM_VIRTUAL_BASE ||
            record->virtual_base >= FIRMWARE_RAM_VIRTUAL_LIMIT ||
            record->rounded_span >
                FIRMWARE_RAM_VIRTUAL_LIMIT - record->virtual_base)
            return;
        for (uint64_t offset_pages = 0u;
             offset_pages < record->rounded_span;
             offset_pages += PROSENJIT_PAGE_SIZE)
            paging_unmap_page(record->virtual_base + offset_pages);
        *record = (struct firmware_ram_mapping_record){0};
        return;
    }
}

void paging_unmap_mmio_region(uint64_t virtual_address, uint64_t length) {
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
        paging_unmap_page(virtual_base + offset_pages);
}

void paging_unmap_page(uint64_t virtual_address) {
    if (!kernel_pml4 || (virtual_address & 0xFFFULL) ||
        !canonical_address(virtual_address)) return;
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

uint64_t paging_translate(uint64_t virtual_address) {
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

int paging_query_page(uint64_t virtual_address, uint64_t *flags_out) {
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
        paging_translate(stack_end - 1u) == 0 ||
        paging_translate(ist1_end - 1u) == 0 ||
        paging_translate(ist2_end - 1u) == 0) {
        paging_unmap_page(PROSENJIT_KERNEL_TEST_VA);
        physical_page_free(test_page);
        return -1;
    }

    __asm__ volatile ("mov %0, %%cr3" : : "r"((uint64_t)kernel_pml4) : "memory");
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

    /* ACPI/firmware RAM above 1 GiB is cacheable, read-only and NX. */
    uint64_t firmware_va = 0u;
    if (paging_map_firmware_ram_region(0x100000080ULL, 0x1800u,
                                       &firmware_va) != 0)
        return -16;
    if ((firmware_va & 0xFFFu) != 0x80u ||
        paging_translate(firmware_va) != 0x100000080ULL ||
        paging_query_page(firmware_va, &flags) != 0 ||
        !(flags & PROSENJIT_PAGE_NX) ||
        (flags & (PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_USER |
                  PROSENJIT_PAGE_WRITE_THROUGH |
                  PROSENJIT_PAGE_CACHE_DISABLE))) {
        paging_unmap_firmware_ram_region(firmware_va, 0x1800u);
        return -17;
    }
    if (paging_translate(firmware_va + 0x1000u) != 0x100001080ULL) {
        paging_unmap_firmware_ram_region(firmware_va, 0x1800u);
        return -17;
    }
    paging_unmap_firmware_ram_region(firmware_va, 0x1800u);
    if (paging_translate(firmware_va) != 0u ||
        paging_translate(firmware_va + 0x1000u) != 0u)
        return -18;

    /* A mismatched length must not release a live mapping. */
    uint64_t first_firmware_va = firmware_va;
    if (paging_map_firmware_ram_region(0x100000080ULL, 0x1800u,
                                       &firmware_va) != 0)
        return -20;
    paging_unmap_firmware_ram_region(firmware_va, 0x1801u);
    if (paging_translate(firmware_va) != 0x100000080ULL)
        return -21;
    paging_unmap_firmware_ram_region(firmware_va, 0x1800u);
    if (paging_translate(firmware_va) != 0u)
        return -22;

    /* Repeated map/unmap must reuse released VA instead of leaking the window. */
    for (uint32_t i = 0u; i < 200u; ++i) {
        if (paging_map_firmware_ram_region(0x100000080ULL, 0x1800u,
                                           &firmware_va) != 0)
            return -23;
        if (firmware_va != first_firmware_va)
            return -24;
        paging_unmap_firmware_ram_region(firmware_va, 0x1800u);
        if (paging_translate(firmware_va) != 0u ||
            paging_translate(firmware_va + 0x1000u) != 0u)
            return -25;
    }

    /* The bounded mapping-handle table must reject excess live mappings
     * without overwriting an existing handle, then recover after release. */
    uint64_t active_firmware_va[FIRMWARE_RAM_MAPPING_MAX];
    for (uint32_t i = 0u; i < FIRMWARE_RAM_MAPPING_MAX; ++i) {
        if (paging_map_firmware_ram_region(0x100000080ULL, 0x1800u,
                                           &active_firmware_va[i]) != 0) {
            while (i != 0u) {
                --i;
                paging_unmap_firmware_ram_region(active_firmware_va[i],
                                                  0x1800u);
            }
            return -26;
        }
        for (uint32_t j = 0u; j < i; ++j) {
            if (active_firmware_va[j] == active_firmware_va[i]) {
                for (uint32_t k = 0u; k <= i; ++k)
                    paging_unmap_firmware_ram_region(active_firmware_va[k],
                                                      0x1800u);
                return -27;
            }
        }
    }
    firmware_va = 0x12345000u;
    if (paging_map_firmware_ram_region(0x100000080ULL, 0x1800u,
                                       &firmware_va) == 0 ||
        firmware_va != 0x12345000u) {
        for (uint32_t i = 0u; i < FIRMWARE_RAM_MAPPING_MAX; ++i)
            paging_unmap_firmware_ram_region(active_firmware_va[i], 0x1800u);
        return -28;
    }
    for (uint32_t i = 0u; i < FIRMWARE_RAM_MAPPING_MAX; ++i) {
        paging_unmap_firmware_ram_region(active_firmware_va[i], 0x1800u);
        if (paging_translate(active_firmware_va[i]) != 0u)
            return -29;
    }

    /* Invalid high-RAM intervals must not modify the caller's output. */
    firmware_va = 0x12345000u;
    if (paging_map_firmware_ram_region(paging_physical_limit, 1u,
                                       &firmware_va) == 0 ||
        firmware_va != 0x12345000u ||
        paging_map_firmware_ram_region(0x100000000ULL, 0u,
                                       &firmware_va) == 0 ||
        paging_map_firmware_ram_region(paging_physical_limit - 1u, 2u,
                                       &firmware_va) == 0 ||
        paging_map_firmware_ram_region(PAGE_MASK + PROSENJIT_PAGE_SIZE, 1u,
                                       &firmware_va) == 0 ||
        paging_map_firmware_ram_region(UINT64_MAX - 1u, 4u,
                                       &firmware_va) == 0)
        return -19;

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

    return 0;
}
