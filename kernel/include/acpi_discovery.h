#ifndef PROSENJIT_ACPI_DISCOVERY_H
#define PROSENJIT_ACPI_DISCOVERY_H

#include "acpi.h"

#include <stdint.h>

#define PROS_ACPI_DISCOVERY_OK 0
#define PROS_ACPI_DISCOVERY_EINVAL -1
#define PROS_ACPI_DISCOVERY_ERESERVED -2
#define PROS_ACPI_DISCOVERY_EMAP -3
#define PROS_ACPI_DISCOVERY_EFORMAT -4
#define PROS_ACPI_DISCOVERY_EBOUNDS -5
#define PROS_ACPI_DISCOVERY_EDUPLICATE -6

#define PROS_ACPI_MAX_SDT_LENGTH (1024u * 1024u)
#define PROS_ACPI_MAX_MADT_LENGTH (64u * 1024u)

struct pros_acpi_physical_ops {
    void *context;
    int (*is_reserved)(void *context, uint64_t physical, uint64_t length);
    int (*map_readonly)(void *context, uint64_t physical, uint64_t length,
                        const void **mapped);
    void (*unmap_readonly)(void *context, const void *mapped,
                           uint64_t length);
};

struct pros_acpi_discovery {
    uint8_t is_xsdt;
    uint8_t has_madt;
    uint32_t root_entry_count;
    uint64_t root_physical;
    uint64_t madt_physical;
    uint32_t madt_length;
    struct pros_acpi_madt madt;
};

/*
 * Discover ACPI tables only through caller-supplied, reserved-range-checked
 * read-only mappings. Firmware addresses are treated as integers until the
 * mapping callback succeeds. This routine never enables or programs an APIC.
 */
int pros_acpi_discover(uint64_t rsdp_physical, uint32_t rsdp_length,
                       const struct pros_acpi_physical_ops *ops,
                       struct pros_acpi_discovery *out);

#endif
