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
/* Map device MMIO uncached in a reserved high-half virtual window. */
int paging_map_mmio_region(uint64_t physical_address, uint64_t length,
                           uint64_t *virtual_address);
void paging_unmap_mmio_region(uint64_t virtual_address, uint64_t length);
/* Map firmware-owned ACPI RAM read-only, NX, and write-back in a bounded window. */
int paging_map_ram_region(uint64_t physical_address, uint64_t length,
                          uint64_t *virtual_address);
void paging_unmap_ram_region(uint64_t virtual_address, uint64_t length);
/*
 * Reserved firmware memory remains unmappable by default. This primitive is
 * only for a future caller with independently validated RAM provenance.
 * It creates a read-only, NX, uncached alias; it does not prove provenance.
 */
#define PROSENJIT_FIRMWARE_RESERVED_REGION_MAX (256u * 1024u)
int paging_map_firmware_reserved_region(uint64_t physical_address,
                                         uint64_t length,
                                         uint64_t *virtual_address);
void paging_unmap_page(uint64_t virtual_address);
/* Checked variant for ownership teardown; returns nonzero if no PTE was detached. */
int paging_unmap_page_checked(uint64_t virtual_address);
uint64_t paging_translate(uint64_t virtual_address);
int paging_query_page(uint64_t virtual_address, uint64_t *flags_out);
/* Copy the kernel PML4 template atomically under the paging-tree lock. */
int paging_copy_kernel_root_entries(uint64_t *destination);
int paging_switch_kernel(void);
int paging_selftest(void);

#endif
