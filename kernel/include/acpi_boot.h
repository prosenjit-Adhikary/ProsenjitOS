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

/* Extracts and validates Multiboot2 ACPI old/new RSDP tags (14/15).
 * The complete info structure is read-only; output is committed on success. */
int pros_acpi_rsdp_from_multiboot2(const void *info, size_t available_bytes,
                                   void *out, size_t out_capacity,
                                   size_t *out_size);

#endif
