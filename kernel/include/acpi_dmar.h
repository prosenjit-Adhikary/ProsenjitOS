#ifndef PROSENJIT_ACPI_DMAR_H
#define PROSENJIT_ACPI_DMAR_H

#include <stddef.h>
#include <stdint.h>

#define PROS_DMAR_OK 0
#define PROS_DMAR_EINVAL -1
#define PROS_DMAR_EFORMAT -2
#define PROS_DMAR_ECHECKSUM -3
#define PROS_DMAR_ENOSPC -4
#define PROS_DMAR_EDUPLICATE -5
#define PROS_DMAR_MAX_UNITS 32u
#define PROS_DMAR_MAX_SCOPES 128u
#define PROS_DMAR_MAX_RMRR 32u

typedef int (*pros_dmar_phys_reader)(void *context, uint64_t physical,
                                     size_t length, const uint8_t **mapped);

struct pros_dmar_scope {
    uint8_t type;
    uint8_t enumeration_id;
    uint8_t start_bus;
    uint8_t path_count;
    uint8_t path[16]; /* device,function pairs */
};

struct pros_dmar_unit {
    uint64_t register_base;
    uint16_t segment;
    uint8_t include_all;
    uint8_t scope_first;
    uint8_t scope_count;
};

struct pros_dmar_rmrr {
    uint64_t base;
    uint64_t limit; /* inclusive */
    uint16_t segment;
    uint8_t scope_first;
    uint8_t scope_count;
};

struct pros_dmar_info {
    uint8_t host_address_width; /* encoded as width - 1 */
    uint8_t interrupt_remapping;
    uint8_t x2apic_opt_out;
    uint8_t unit_count;
    uint8_t rmrr_count;
    uint16_t scope_count;
    struct pros_dmar_unit units[PROS_DMAR_MAX_UNITS];
    struct pros_dmar_rmrr rmrr[PROS_DMAR_MAX_RMRR];
    struct pros_dmar_scope scopes[PROS_DMAR_MAX_SCOPES];
};

/* Parse a complete, already-mapped ACPI DMAR table. Output is atomic. */
int pros_acpi_dmar_parse(const void *table, size_t available,
                         struct pros_dmar_info *out);
/* Read and parse DMAR using the same bounded physical-reader contract as ACPI root discovery. */
int pros_acpi_dmar_discover(uint64_t physical, pros_dmar_phys_reader reader,
                            void *reader_context, struct pros_dmar_info *out);

#endif
