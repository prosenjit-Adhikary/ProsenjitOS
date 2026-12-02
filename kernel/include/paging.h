#ifndef PROSENJIT_PAGING_H
#define PROSENJIT_PAGING_H

#include <stdint.h>

#define PROSENJIT_PAGE_PRESENT  (1ULL << 0)
#define PROSENJIT_PAGE_WRITABLE (1ULL << 1)
#define PROSENJIT_PAGE_USER     (1ULL << 2)
#define PROSENJIT_PAGE_WRITE_THROUGH (1ULL << 3)
#define PROSENJIT_PAGE_CACHE_DISABLE (1ULL << 4)
#define PROSENJIT_PAGE_NX       (1ULL << 63)

#define PROSENJIT_KERNEL_TEST_VA 0xFFFF800000000000ULL

struct paging_mmio_handle {
    uint64_t virtual_address;
    uint64_t length;
    uint64_t generation;
    uint32_t slot;
};

struct paging_firmware_ram_handle {
    uint64_t virtual_address;
    uint64_t length;
    uint64_t generation;
    uint32_t slot;
};

/* Install the boot CPU's validated exclusive MAXPHYADDR limit before MMIO maps. */
int paging_set_physical_limit(uint64_t exclusive_limit);
int paging_init(void);
/* One-shot page-table allocation failure injection for kernel self-tests. */
void paging_test_table_alloc_fail_after(uint32_t successful_allocations);
void paging_test_table_alloc_fail_clear(void);
/* One-shot mapping failure injection for stack-allocation rollback tests. */
void paging_test_map_fail_after(uint32_t successful_mappings);
void paging_test_map_fail_clear(void);
/* Controlled page-table permission mutation for kernel self-tests only. */
int paging_test_modify_level_flags(uint64_t virtual_address, uint32_t level,
                                   uint64_t clear_flags, uint64_t set_flags);
/* Owner-scoped kernel mapping entry points. Generic mapping remains private. */
int paging_map_heap_page(uint64_t virtual_address, uint64_t physical_address,
                         uint64_t flags);
int paging_map_stack_page(uint64_t virtual_address, uint64_t physical_address,
                          uint64_t flags);
/* Narrow self-test mapping for the fixed kernel descriptor fixture only. */
int paging_test_map_page(uint64_t virtual_address, uint64_t physical_address,
                         uint64_t flags);
int paging_test_unmap_page(uint64_t virtual_address, uint64_t expected_physical);
int paging_test_unmap_pages_expected_and_free(
    const uint64_t *virtual_addresses, const uint64_t *expected_physical,
    uint64_t mapped_count, const uint64_t *allocated_physical,
    uint64_t allocated_count);
/* Map device MMIO uncached in a reserved high-half virtual window. */
int paging_map_mmio_region(uint64_t physical_address, uint64_t length,
                           struct paging_mmio_handle *handle);
/* Exact generation-bearing release; stale or altered handles are rejected. */
int paging_unmap_mmio_region(struct paging_mmio_handle *handle);
/* Caller must prove the complete page-rounded range is ACPI reclaim/NVS RAM. */
int paging_map_firmware_ram_region(uint64_t physical_address, uint64_t length,
                                   struct paging_firmware_ram_handle *handle);
int paging_unmap_firmware_ram_region(struct paging_firmware_ram_handle *handle);
int paging_firmware_ram_selftest(void);
/* Generic single-page unmap is private to paging self-tests. */
/* Verify a canonical page range has no live leaves; sparse hierarchies are skipped safely. */
int paging_range_is_unmapped(uint64_t start, uint64_t end);
/* Atomically unmap up to 64 unique kernel VA->expected-PA mappings. */
/* Checked kernel translation; returns PA 0 for an absent leaf. */
int paging_query_physical_checked(uint64_t virtual_address,
                                  uint64_t *physical_address_out);
int paging_stack_unmap_pages_expected(const uint64_t *virtual_addresses,
                                      const uint64_t *expected_physical,
                                      uint64_t page_count);
/* Read-only preflight for a later unmap/free commit; no PTE or PMM state changes. */
int paging_stack_unmap_pages_expected_and_free_preflight(
    const uint64_t *virtual_addresses,
    const uint64_t *expected_physical,
    uint64_t mapped_count,
    const uint64_t *allocated_physical,
    uint64_t allocated_count);
/* Preflight and atomically unmap mappings plus free their complete owned page set. */
int paging_stack_unmap_pages_expected_and_free(
    const uint64_t *virtual_addresses,
    const uint64_t *expected_physical,
    uint64_t mapped_count,
    const uint64_t *allocated_physical,
    uint64_t allocated_count);

int paging_heap_unmap_pages_expected_and_free_preflight(
    const uint64_t *virtual_addresses, const uint64_t *expected_physical,
    uint64_t mapped_count, const uint64_t *allocated_physical,
    uint64_t allocated_count);
int paging_heap_unmap_pages_expected_and_free(
    const uint64_t *virtual_addresses, const uint64_t *expected_physical,
    uint64_t mapped_count, const uint64_t *allocated_physical,
    uint64_t allocated_count);
int paging_heap_free_unmapped_pages(uint64_t heap_virtual_address,
                                    const uint64_t *allocated_physical,
                                    uint64_t allocated_count);
int paging_stack_free_unmapped_pages(uint64_t stack_virtual_address,
                                     const uint64_t *allocated_physical,
                                     uint64_t allocated_count);
uint64_t paging_translate(uint64_t virtual_address);
int paging_query_page(uint64_t virtual_address, uint64_t *flags_out);
/* Effective permissions for a 4-KiB mapping; rejects large pages. */
int paging_query_effective_page(uint64_t virtual_address, uint64_t *flags_out);
uint64_t *paging_kernel_root(void);
int paging_switch_kernel(void);
int paging_selftest(void);

#endif
