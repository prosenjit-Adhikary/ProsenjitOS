#ifndef PROSENJIT_ACPI_MCFG_H
#define PROSENJIT_ACPI_MCFG_H

#include <stddef.h>
#include <stdint.h>

#define PROS_ACPI_MCFG_OK 0
#define PROS_ACPI_MCFG_EINVAL -1
#define PROS_ACPI_MCFG_EFORMAT -2
#define PROS_ACPI_MCFG_ECHECKSUM -3
#define PROS_ACPI_MCFG_ERANGE -4
#define PROS_ACPI_MCFG_EOVERLAP -5
#define PROS_ACPI_MCFG_ENOSPC -6
#define PROS_ACPI_MCFG_EUNSUPPORTED -7

#define PROS_ACPI_MCFG_HEADER_SIZE 36u
#define PROS_ACPI_MCFG_FIXED_SIZE 44u
#define PROS_ACPI_MCFG_ALLOCATION_SIZE 16u
#define PROS_ACPI_MCFG_MAX_LENGTH (1024u * 1024u)
#define PROS_ACPI_MCFG_MAX_ALLOCATIONS 4096u
#define PROS_ACPI_MCFG_BUS_BYTES (1ULL << 20)

/*
 * A validated firmware-reported ECAM aperture candidate.
 *
 * ecam_base is the MCFG base for bus zero. aperture_start/end describe only
 * the bus range in this allocation. This parser does not map, reserve, or
 * authorize the aperture: the caller must still reconcile it with the
 * platform memory map and MMIO ownership policy before any access.
 */
struct pros_acpi_mcfg_allocation {
    uint64_t ecam_base;
    uint64_t aperture_start;
    uint64_t aperture_size;
    uint64_t aperture_end; /* Exclusive. */
    uint16_t segment_group;
    uint8_t start_bus;
    uint8_t end_bus;
};

/*
 * Parse a complete, already mapped ACPI MCFG table.
 *
 * The parser validates the ACPI header/checksum, fixed reserved bytes,
 * allocation records, bus ranges, ECAM arithmetic, physical-width bound and
 * overlap. It writes output entries only after the entire table succeeds.
 *
 * physical_limit is an exclusive processor physical-address limit. It does
 * not prove that the aperture is reserved from RAM or safe to map.
 */
int pros_acpi_mcfg_parse_table(
    const void *table, size_t available_bytes, uint64_t physical_limit,
    struct pros_acpi_mcfg_allocation *allocations, uint32_t capacity,
    uint32_t *allocation_count);

#endif
