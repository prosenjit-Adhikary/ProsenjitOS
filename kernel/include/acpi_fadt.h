#ifndef PROSENJIT_ACPI_FADT_H
#define PROSENJIT_ACPI_FADT_H

#include <stddef.h>
#include <stdint.h>

#define PROS_ACPI_FADT_OK 0
#define PROS_ACPI_FADT_EINVAL -1
#define PROS_ACPI_FADT_EFORMAT -2
#define PROS_ACPI_FADT_ECHECKSUM -3
#define PROS_ACPI_FADT_ENOTFOUND -4
#define PROS_ACPI_FADT_ERANGE -5
#define PROS_ACPI_FADT_EUNSUPPORTED -6

#define PROS_ACPI_GAS_SYSTEM_MEMORY 0u
#define PROS_ACPI_GAS_SYSTEM_IO 1u
#define PROS_ACPI_PM_TIMER_HZ 3579545u
#define PROS_ACPI_PM_TIMER_WIDTH_24 24u
#define PROS_ACPI_PM_TIMER_WIDTH_32 32u

struct pros_acpi_pm_timer {
    uint64_t address;
    uint32_t counter_mask;
    uint8_t address_space;
    uint8_t width_bits;
    uint8_t extended_gas;
};

/* Decode the optional FADT PM timer descriptor. The caller supplies the
 * complete FADT bytes; the decoder validates signature, declared length,
 * checksum, PM_TMR_LEN, GAS address space, and address range. It performs no
 * I/O and leaves output unchanged on failure. */
int pros_acpi_fadt_decode_pm_timer(const void *table, size_t available_bytes,
                                   struct pros_acpi_pm_timer *out);

#endif
