#ifndef PROSENJIT_ACPI_ECAM_H
#define PROSENJIT_ACPI_ECAM_H

#include "acpi_mcfg.h"

/* Calculate a 32-bit PCIe ECAM config-register physical address.
 * This is arithmetic only: it does not map or access device memory.
 * The allocation list must come from pros_acpi_mcfg_parse().
 * Output is unchanged on every failure. */
int pros_acpi_ecam_calculate_address(
    const struct pros_acpi_mcfg_allocation *allocations,
    size_t allocation_count, uint16_t segment, uint8_t bus,
    uint8_t device, uint8_t function, uint16_t register_offset,
    uint64_t *physical_address);

#endif
