#ifndef PROSENJIT_GRUB_BOOT_ADAPTER_H
#define PROSENJIT_GRUB_BOOT_ADAPTER_H

#include <stddef.h>
#include <stdint.h>
#include "abi/boot.h"

#define PROS_GRUB_BOOT_V1_STORAGE_SIZE \
    (PROSENJIT_BOOT_V1_HEADER_SIZE + \
     PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES * sizeof(struct pros_boot_v1_mmap_entry) + \
     PROSENJIT_BOOT_V1_MAX_MODULES * sizeof(struct pros_boot_v1_module_entry))

/*
 * Translate a validated-by-range Multiboot2 information block into the
 * loader-neutral Boot Protocol v1 format. The caller supplies the physical
 * addresses of the raw info block, kernel image, and output storage because
 * early x86 bootstrap mappings are identity mappings.
 *
 * The adapter reserves the kernel, output block, every module, and a separate
 * exact-length RSDP copy in the normalized memory map before asking the common
 * Boot v1 parser to validate the completed handoff. The adapter selects an
 * aligned early-accessible usable range; a non-NULL rsdp_storage is a host-test
 * copy sink, while NULL selects the identity-mapped physical destination.
 * No output view is published on failure.
 */
int pros_grub_boot_v1_build(const void *multiboot_info,
                            size_t available_bytes,
                            uint64_t multiboot_info_phys,
                            uint64_t kernel_start,
                            uint64_t kernel_end,
                            uint64_t storage_phys,
                            void *storage,
                            size_t storage_capacity,
                            void *rsdp_storage,
                            size_t rsdp_storage_capacity,
                            uint64_t physical_limit,
                            struct pros_boot_v1_view *out);

#endif
