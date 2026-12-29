#ifndef PROSENJIT_ACPI_MCFG_H
#define PROSENJIT_ACPI_MCFG_H

#include <stddef.h>
#include <stdint.h>

#define PROS_ACPI_MCFG_OK 0
#define PROS_ACPI_MCFG_EINVAL -1
#define PROS_ACPI_MCFG_EFORMAT -2
#define PROS_ACPI_MCFG_ECHECKSUM -3
#define PROS_ACPI_MCFG_EBOUNDS -4
#define PROS_ACPI_MCFG_ENOSPC -5
#define PROS_ACPI_MCFG_EDUPLICATE -6
#define PROS_ACPI_MCFG_EOVERFLOW -7
#define PROS_ACPI_MCFG_ENOTFOUND -8

#define PROS_ACPI_MCFG_HEADER_SIZE 44u
#define PROS_ACPI_MCFG_ALLOCATION_SIZE 16u
#define PROS_ACPI_MCFG_MAX_LENGTH (1024u * 1024u)
#define PROS_ACPI_MCFG_MAX_ALLOCATIONS 64u
#define PROS_ACPI_MCFG_ECAM_BUS_SIZE (1024u * 1024u)

struct pros_acpi_mcfg_allocation {
    uint64_t base_address;
    uint16_t segment_group;
    uint8_t start_bus;
    uint8_t end_bus;
};

/*
 * Parse a copied, bounded ACPI MCFG table. The caller must obtain the table
 * through the validated ACPI physical-memory reader. This parser performs no
 * MMIO mapping and does not authorize an ECAM access by itself.
 *
 * Every allocation is checked for reserved fields, 1 MiB ECAM alignment,
 * non-overflowing physical extent, overlapping bus ranges within a segment,
 * and overlapping physical ECAM windows. Output/count are committed only
 * after the complete table has passed validation.
 */
int pros_acpi_mcfg_parse(const void *table, size_t available_bytes,
                         struct pros_acpi_mcfg_allocation *out,
                         size_t capacity, size_t *out_count);

#endif
