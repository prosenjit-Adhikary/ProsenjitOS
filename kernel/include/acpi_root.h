#ifndef PROSENJIT_ACPI_ROOT_H
#define PROSENJIT_ACPI_ROOT_H

#include <stddef.h>
#include <stdint.h>

#define PROS_ACPI_ROOT_OK 0
#define PROS_ACPI_ROOT_EINVAL -1
#define PROS_ACPI_ROOT_ERANGE -2
#define PROS_ACPI_ROOT_EFORMAT -3
#define PROS_ACPI_ROOT_ECHECKSUM -4
#define PROS_ACPI_ROOT_ENOTFOUND -5
#define PROS_ACPI_ROOT_ENOSPC -6

#define PROS_ACPI_ROOT_HEADER_SIZE 36u
#define PROS_ACPI_ROOT_MAX_LENGTH (1024u * 1024u)
#define PROS_ACPI_ROOT_MAX_ENTRIES 4096u

/* The platform supplies a bounded physical-memory reader. It must not return
 * a pointer unless the entire requested physical range is safely accessible.
 * The parser never casts a firmware physical address to a virtual pointer. */
typedef int (*pros_acpi_phys_reader)(void *context, uint64_t physical,
                                     size_t length, const uint8_t **mapped);

struct pros_acpi_table_result {
    uint64_t root_table_phys;
    uint64_t table_phys;
    uint32_t root_table_length;
    uint32_t table_length;
    uint8_t used_xsdt;
};

struct pros_acpi_root_result {
    uint64_t root_table_phys;
    uint64_t madt_phys;
    uint32_t root_table_length;
    uint32_t madt_length;
    uint8_t used_xsdt;
};

/* Find exactly one matching SDT signature through the validated RSDT/XSDT.
 * Both root and candidate checksums/bounds are checked. Duplicate signatures
 * are rejected as ambiguous; output remains unchanged on every failure. */
int pros_acpi_find_table(const void *rsdp, size_t rsdp_bytes,
                         pros_acpi_phys_reader reader, void *reader_context,
                         const uint8_t signature[4],
                         struct pros_acpi_table_result *out);

/* Compatibility wrapper for MADT discovery. */
int pros_acpi_find_madt(const void *rsdp, size_t rsdp_bytes,
                        pros_acpi_phys_reader reader, void *reader_context,
                        struct pros_acpi_root_result *out);

#endif
