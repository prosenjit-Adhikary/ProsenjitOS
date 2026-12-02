#include "va_registry.h"
#include "memory.h"
#include "paging.h"

#define VA_PAGE_SIZE PROSENJIT_PAGE_SIZE
#define VA_PML4_ENTRIES 512u
#define VA_MODULE_PML4_FIRST 257u
#define VA_MODULE_PML4_LIMIT 384u
#define VA_FIRMWARE_PML4_INDEX 416u
#define VA_FIRMWARE_START 0xFFFFD00000000000ULL
#define VA_FIRMWARE_END   0xFFFFE00000000000ULL

#define VA_HEAP_START 0xFFFF800000100000ULL
#define VA_HEAP_END   0xFFFF800001100000ULL
#define VA_STACK_START 0xFFFF800800000000ULL
#define VA_STACK_END   0xFFFF800800180000ULL
#define VA_MMIO_START  0xFFFFC00000000000ULL
#define VA_MMIO_END    0xFFFFD00000000000ULL
#define VA_MODULE_START 0xFFFF808000000000ULL
#define VA_MODULE_END   0xFFFFC00000000000ULL

enum va_owner_class {
    VA_OWNER_HEAP = 1u,
    VA_OWNER_THREAD_STACK = 2u,
    VA_OWNER_PCI_MMIO = 3u,
    VA_OWNER_MODULE_ARENA = 4u,
    VA_OWNER_FIRMWARE_RAM = 5u
};

struct va_region_record {
    uint64_t start;
    uint64_t end;
    uint32_t owner;
    uint32_t generation;
    uint8_t active;
};

static struct va_region_record va_regions[5];
static uint32_t va_registry_initialized;

static uint32_t va_pml4_index(uint64_t address)
{
    return (uint32_t)((address >> 39) & 0x1FFu);
}

static int va_range_well_formed(uint64_t start, uint64_t length)
{
    if (length == 0u || (start & (VA_PAGE_SIZE - 1u)) != 0u ||
        (length & (VA_PAGE_SIZE - 1u)) != 0u ||
        start > UINT64_MAX - length)
        return 0;

    uint64_t end = start + length;
    uint64_t upper_start = start >> 48;
    uint64_t upper_end = (end - 1u) >> 48;
    uint64_t sign_start = (start >> 47) & 1u;
    uint64_t sign_end = ((end - 1u) >> 47) & 1u;
    return sign_start == sign_end &&
           (sign_start ? (upper_start == 0xFFFFu && upper_end == 0xFFFFu) :
                         (upper_start == 0u && upper_end == 0u));
}

static int va_root_admission(const uint64_t *root)
{
    if (!root)
        return -1;

    /* The module arena and firmware window must be free; MMIO may retain empty tables. */
    for (uint32_t i = VA_MODULE_PML4_FIRST;
         i < VA_MODULE_PML4_LIMIT; ++i) {
        if (root[i] != 0u)
            return -1;
    }
    if (root[VA_FIRMWARE_PML4_INDEX] != 0u)
        return -1;
    return 0;
}

static int va_regions_valid(void)
{
    const uint64_t starts[5] = {
        VA_HEAP_START, VA_STACK_START, VA_MMIO_START, VA_MODULE_START,
        VA_FIRMWARE_START
    };
    const uint64_t ends[5] = {
        VA_HEAP_END, VA_STACK_END, VA_MMIO_END, VA_MODULE_END,
        VA_FIRMWARE_END
    };

    for (uint32_t i = 0u; i < 5u; ++i) {
        if (starts[i] >= ends[i] ||
            !va_range_well_formed(starts[i], ends[i] - starts[i]))
            return 0;
        for (uint32_t j = 0u; j < i; ++j)
            if (starts[i] < ends[j] && starts[j] < ends[i])
                return 0;
    }

    if (va_pml4_index(VA_HEAP_START) != 256u ||
        va_pml4_index(VA_STACK_START) != 256u ||
        va_pml4_index(VA_MMIO_START) != 384u ||
        va_pml4_index(VA_MODULE_START) != VA_MODULE_PML4_FIRST ||
        va_pml4_index(VA_MODULE_END - 1u) != VA_MODULE_PML4_LIMIT - 1u ||
        va_pml4_index(VA_MMIO_END - 1u) != 415u ||
        va_pml4_index(VA_FIRMWARE_START) != VA_FIRMWARE_PML4_INDEX ||
        va_pml4_index(VA_FIRMWARE_END - 1u) != 447u)
        return 0;
    return 1;
}

static int va_range_inside(uint64_t start, uint64_t length,
                           uint64_t region_start, uint64_t region_end)
{
    if (!va_range_well_formed(start, length))
        return 0;
    uint64_t end = start + length;
    return start >= region_start && end <= region_end;
}

int va_registry_init(const uint64_t *kernel_pml4)
{
    if (va_registry_initialized || !va_regions_valid() || !kernel_pml4 ||
        ((uint64_t)(uintptr_t)kernel_pml4 & (VA_PAGE_SIZE - 1u)) != 0u ||
        !physical_page_is_page_table((uint64_t)(uintptr_t)kernel_pml4) ||
        va_root_admission(kernel_pml4) != 0)
        return -1;

    /*
     * paging_selftest() has already completed. Confirm the fixed heap and
     * stack windows contain no live leaves before registering their owners.
     * The sparse walk accepts empty intermediate tables but rejects live leaves.
     */
    if (paging_range_is_unmapped(VA_HEAP_START, VA_HEAP_END) != 0 ||
        paging_range_is_unmapped(VA_STACK_START, VA_STACK_END) != 0 ||
        paging_range_is_unmapped(VA_MMIO_START, VA_MMIO_END) != 0 ||
        paging_range_is_unmapped(VA_FIRMWARE_START, VA_FIRMWARE_END) != 0)
        return -1;

    va_regions[0] = (struct va_region_record) {
        VA_HEAP_START, VA_HEAP_END, VA_OWNER_HEAP, 1u, 1u
    };
    va_regions[1] = (struct va_region_record) {
        VA_STACK_START, VA_STACK_END, VA_OWNER_THREAD_STACK, 1u, 1u
    };
    va_regions[2] = (struct va_region_record) {
        VA_MMIO_START, VA_MMIO_END, VA_OWNER_PCI_MMIO, 1u, 1u
    };
    va_regions[3] = (struct va_region_record) {
        VA_MODULE_START, VA_MODULE_END, VA_OWNER_MODULE_ARENA, 1u, 1u
    };
    va_regions[4] = (struct va_region_record) {
        VA_FIRMWARE_START, VA_FIRMWARE_END, VA_OWNER_FIRMWARE_RAM, 1u, 1u
    };
    va_registry_initialized = 1u;
    return 0;
}

int va_registry_ready(void)
{
    return va_registry_initialized != 0u;
}

int va_registry_heap_range_valid(uint64_t start, uint64_t length)
{
    return va_registry_ready() &&
           va_range_inside(start, length, VA_HEAP_START, VA_HEAP_END);
}

int va_registry_stack_range_valid(uint64_t start, uint64_t length)
{
    return va_registry_ready() &&
           va_range_inside(start, length, VA_STACK_START, VA_STACK_END);
}

int va_registry_mmio_range_valid(uint64_t start, uint64_t length)
{
    return va_registry_ready() &&
           va_range_inside(start, length, VA_MMIO_START, VA_MMIO_END);
}

int va_registry_module_range_valid(uint64_t start, uint64_t length)
{
    return va_registry_ready() &&
           va_range_inside(start, length, VA_MODULE_START, VA_MODULE_END);
}

int va_registry_firmware_range_valid(uint64_t start, uint64_t length)
{
    return va_registry_ready() &&
           va_range_inside(start, length, VA_FIRMWARE_START, VA_FIRMWARE_END);
}

int va_registry_selftest(void)
{
    uint64_t synthetic_root[VA_PML4_ENTRIES] = {0};

    if (!va_regions_valid() ||
        !va_range_inside(VA_HEAP_START, VA_PAGE_SIZE,
                         VA_HEAP_START, VA_HEAP_END) ||
        !va_range_inside(VA_STACK_END - VA_PAGE_SIZE, VA_PAGE_SIZE,
                         VA_STACK_START, VA_STACK_END) ||
        !va_range_inside(VA_MMIO_START, VA_PAGE_SIZE,
                         VA_MMIO_START, VA_MMIO_END) ||
        !va_range_inside(VA_MODULE_START, VA_PAGE_SIZE,
                         VA_MODULE_START, VA_MODULE_END) ||
        !va_range_inside(VA_FIRMWARE_START, VA_PAGE_SIZE,
                         VA_FIRMWARE_START, VA_FIRMWARE_END))
        return -1;

    if (va_range_inside(VA_HEAP_START - VA_PAGE_SIZE, VA_PAGE_SIZE,
                        VA_HEAP_START, VA_HEAP_END) ||
        va_range_inside(VA_HEAP_END, VA_PAGE_SIZE,
                        VA_HEAP_START, VA_HEAP_END) ||
        va_range_inside(VA_MODULE_END, VA_PAGE_SIZE,
                        VA_MODULE_START, VA_MODULE_END) ||
        va_range_inside(VA_FIRMWARE_START - VA_PAGE_SIZE, VA_PAGE_SIZE,
                        VA_FIRMWARE_START, VA_FIRMWARE_END) ||
        va_range_inside(VA_FIRMWARE_END, VA_PAGE_SIZE,
                        VA_FIRMWARE_START, VA_FIRMWARE_END) ||
        va_range_inside(UINT64_MAX - VA_PAGE_SIZE + 1u, VA_PAGE_SIZE * 2u,
                        VA_MODULE_START, VA_MODULE_END))
        return -1;

    if (va_root_admission(synthetic_root) != 0)
        return -1;
    synthetic_root[VA_MODULE_PML4_FIRST] = PROSENJIT_PAGE_PRESENT;
    if (va_root_admission(synthetic_root) == 0)
        return -1;
    synthetic_root[VA_MODULE_PML4_FIRST] = 0u;
    synthetic_root[VA_FIRMWARE_PML4_INDEX] = PROSENJIT_PAGE_PRESENT;
    if (va_root_admission(synthetic_root) == 0)
        return -1;

    return 0;
}
