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

/* Install the boot CPU's validated exclusive MAXPHYADDR limit before MMIO maps. */
int paging_set_physical_limit(uint64_t exclusive_limit);
int paging_init(void);
int paging_map_page(uint64_t virtual_address, uint64_t physical_address, uint64_t flags);
/*
 * Permanently map validated, page-rounded kernel BSS pages into the reserved
 * supervisor-only CPU-local alias window. Generic map/unmap APIs reject it.
 */
int paging_map_cpu_local_alias(uint64_t physical_page_base,
                               uint64_t page_count,
                               uint64_t object_offset,
                               uint64_t object_address,
                               uint64_t object_size,
                               uint64_t bss_start,
                               uint64_t bss_end,
                               uint64_t *alias_address);
/* Exercise real partial-install rollback and verify exact PMM free-page balance. */
int paging_cpu_local_alias_rollback_selftest(uint64_t physical_page_base,
                                              uint64_t page_count,
                                              uint64_t object_offset,
                                              uint64_t object_address,
                                              uint64_t object_size,
                                              uint64_t bss_start,
                                              uint64_t bss_end);
/* Map device MMIO uncached in a reserved high-half virtual window. */
int paging_map_mmio_region(uint64_t physical_address, uint64_t length,
                           uint64_t *virtual_address);
void paging_unmap_mmio_region(uint64_t virtual_address, uint64_t length);
/*
 * Map firmware-owned ACPI RAM as supervisor read-only, NX, write-back memory.
 * Trusted kernel callers only: unmap validates the firmware VA window and
 * range arithmetic, but does not authenticate mapping provenance/ownership.
 * Keep callers restricted to the firmware mapping lifecycle; unmap is BSP-only
 * until a remote TLB shootdown/acknowledgement protocol exists.
 */
int paging_map_ram_region(uint64_t physical_address, uint64_t length,
                          uint64_t *virtual_address);
void paging_unmap_ram_region(uint64_t virtual_address, uint64_t length);
void paging_unmap_page(uint64_t virtual_address);
uint64_t paging_translate(uint64_t virtual_address);
int paging_query_page(uint64_t virtual_address, uint64_t *flags_out);
uint64_t *paging_kernel_root(void);
int paging_switch_kernel(void);
int paging_selftest(void);

#endif
