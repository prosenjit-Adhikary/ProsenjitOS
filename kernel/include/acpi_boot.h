#ifndef PROSENJIT_ACPI_BOOT_H
#define PROSENJIT_ACPI_BOOT_H

#include <stddef.h>
#include <stdint.h>

#define PROS_ACPI_MB2_OK 0
#define PROS_ACPI_MB2_EINVAL -1
#define PROS_ACPI_MB2_EFORMAT -2
#define PROS_ACPI_MB2_ECHECKSUM -3
#define PROS_ACPI_MB2_ENOSPC -4
#define PROS_ACPI_MB2_ENOTFOUND -5
#define PROS_ACPI_MB2_MAX_INFO_SIZE (1024u * 1024u)
#define PROS_ACPI_MB2_MAX_TAGS 4096u
#define PROS_ACPI_MB2_MAX_RSDP_SIZE 4096u

/* True only when a non-empty interval is fully covered by validated,
 * non-available Multiboot2 memory-map entries (tag type 6). */
int pros_acpi_multiboot2_range_reserved(const void *info,
                                        size_t available_bytes,
                                        uint64_t base, uint64_t length);
/* High physical ACPI RAM mapping excludes generic reserved/MMIO type 2. */
int pros_acpi_multiboot2_range_acpi_ram(const void *info,
                                        size_t available_bytes,
                                        uint64_t base, uint64_t length);

/* Extracts and validates Multiboot2 ACPI old/new RSDP tags (14/15).
 * The complete info structure is read-only; output is committed on success. */
int pros_acpi_rsdp_from_multiboot2(const void *info, size_t available_bytes,
                                   void *out, size_t out_capacity,
                                   size_t *out_size);

#define PROS_ACPI_BOOT_OK 0
#define PROS_ACPI_BOOT_EINVAL -1
#define PROS_ACPI_BOOT_ENOTFOUND -2
#define PROS_ACPI_BOOT_ESTATE -3

/* Kernel-only accessor; call after paging_init(). Outputs are cleared on error. */
int pros_acpi_get_boot_rsdp(uint64_t *physical_address, size_t *length);

#endif
