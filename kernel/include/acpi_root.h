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
#define PROS_ACPI_ROOT_EDUPLICATE -7

#define PROS_ACPI_ROOT_HEADER_SIZE 36u
#define PROS_ACPI_ROOT_MAX_LENGTH (1024u * 1024u)
#define PROS_ACPI_ROOT_MAX_ENTRIES 4096u
/* Root header + full root table + candidate header/full mapping budget. */
/* Includes one attempted XSDT root pair, RSDT fallback root pair,
 * and the worst-case candidate-header/full-MADT mapping sequence. */
#define PROS_ACPI_ROOT_MAX_READER_MAPPINGS (PROS_ACPI_ROOT_MAX_ENTRIES + 5u)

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

/* Locate exactly one table with the requested four-byte signature.
 * The table header, declared length and checksum are validated. A duplicate
 * signature is rejected rather than selecting an arbitrary firmware table.
 * Output is unchanged unless the complete discovery succeeds. */
int pros_acpi_find_table(const void *rsdp, size_t rsdp_bytes,
                         pros_acpi_phys_reader reader, void *reader_context,
                         const char signature[4],
                         struct pros_acpi_table_result *out);

/* RSDP bytes must already have been copied into trusted kernel memory.
 * The selected RSDT/XSDT and MADT are validated through the reader callback.
 * Output is unchanged unless the complete discovery succeeds. */
int pros_acpi_find_madt(const void *rsdp, size_t rsdp_bytes,
                        pros_acpi_phys_reader reader, void *reader_context,
                        struct pros_acpi_root_result *out);

#endif
