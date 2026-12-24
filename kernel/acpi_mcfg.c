#include "acpi_mcfg.h"

#define ACPI_LENGTH_OFFSET 4u
#define ACPI_REVISION_OFFSET 8u
#define ACPI_CHECKSUM_OFFSET 9u
#define MCFG_RESERVED_OFFSET 36u
#define MCFG_ALLOCATION_OFFSET 44u
#define MCFG_BASE_OFFSET 0u
#define MCFG_SEGMENT_OFFSET 8u
#define MCFG_START_BUS_OFFSET 10u
#define MCFG_END_BUS_OFFSET 11u
#define MCFG_ENTRY_RESERVED_OFFSET 12u

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t *p)
{
    return (uint64_t)read_le32(p) |
           ((uint64_t)read_le32(p + 4u) << 32);
}

static int checksum_valid(const uint8_t *bytes, size_t length)
{
    uint8_t sum = 0u;
    for (size_t i = 0u; i < length; ++i)
        sum = (uint8_t)(sum + bytes[i]);
    return sum == 0u;
}

static int bytes_are_zero(const uint8_t *bytes, size_t length)
{
    for (size_t i = 0u; i < length; ++i) {
        if (bytes[i] != 0u)
            return 0;
    }
    return 1;
}

/*
 * MCFG Base Address is the ECAM base for bus zero. Each bus owns 1 MiB, so
 * the advertised aperture begins at Base + StartBus * 1 MiB.
 */
static int decode_allocation(const uint8_t *entry, uint64_t physical_limit,
                             struct pros_acpi_mcfg_allocation *out)
{
    struct pros_acpi_mcfg_allocation result = {0};
    uint64_t bus_offset;
    uint64_t bus_count;
    uint64_t aperture_size;

    result.ecam_base = read_le64(entry + MCFG_BASE_OFFSET);
    result.segment_group = read_le16(entry + MCFG_SEGMENT_OFFSET);
    result.start_bus = entry[MCFG_START_BUS_OFFSET];
    result.end_bus = entry[MCFG_END_BUS_OFFSET];

    if (!bytes_are_zero(entry + MCFG_ENTRY_RESERVED_OFFSET, 4u) ||
        result.start_bus > result.end_bus || result.ecam_base == 0u ||
        (result.ecam_base & (PROS_ACPI_MCFG_BUS_BYTES - 1u)) != 0u)
        return PROS_ACPI_MCFG_EFORMAT;

    bus_offset = (uint64_t)result.start_bus * PROS_ACPI_MCFG_BUS_BYTES;
    if (result.ecam_base > UINT64_MAX - bus_offset)
        return PROS_ACPI_MCFG_ERANGE;
    result.aperture_start = result.ecam_base + bus_offset;

    bus_count = (uint64_t)result.end_bus -
                (uint64_t)result.start_bus + 1u;
    aperture_size = bus_count * PROS_ACPI_MCFG_BUS_BYTES;
    if (aperture_size == 0u ||
        result.aperture_start > UINT64_MAX - aperture_size)
        return PROS_ACPI_MCFG_ERANGE;
    result.aperture_size = aperture_size;
    result.aperture_end = result.aperture_start + aperture_size;

    if (physical_limit == 0u ||
        result.aperture_start >= physical_limit ||
        aperture_size > physical_limit - result.aperture_start)
        return PROS_ACPI_MCFG_ERANGE;

    *out = result;
    return PROS_ACPI_MCFG_OK;
}

static int allocation_overlaps(
    const struct pros_acpi_mcfg_allocation *a,
    const struct pros_acpi_mcfg_allocation *b)
{
    int bus_overlap = a->segment_group == b->segment_group &&
                      a->start_bus <= b->end_bus &&
                      b->start_bus <= a->end_bus;
    int physical_overlap = a->aperture_start < b->aperture_end &&
                           b->aperture_start < a->aperture_end;
    return bus_overlap || physical_overlap;
}

int pros_acpi_mcfg_parse_table(
    const void *table, size_t available_bytes, uint64_t physical_limit,
    struct pros_acpi_mcfg_allocation *allocations, uint32_t capacity,
    uint32_t *allocation_count)
{
    const uint8_t *bytes = (const uint8_t *)table;
    uint32_t table_length;
    uint32_t entry_count;
    struct pros_acpi_mcfg_allocation current;

    if (!allocation_count)
        return PROS_ACPI_MCFG_EINVAL;
    *allocation_count = 0u;
    if (!bytes || available_bytes < PROS_ACPI_MCFG_FIXED_SIZE ||
        physical_limit == 0u || (capacity != 0u && !allocations))
        return PROS_ACPI_MCFG_EINVAL;

    if (bytes[0] != 'M' || bytes[1] != 'C' ||
        bytes[2] != 'F' || bytes[3] != 'G')
        return PROS_ACPI_MCFG_EFORMAT;

    table_length = read_le32(bytes + ACPI_LENGTH_OFFSET);
    if (table_length < PROS_ACPI_MCFG_FIXED_SIZE ||
        table_length > PROS_ACPI_MCFG_MAX_LENGTH ||
        table_length > available_bytes ||
        ((table_length - PROS_ACPI_MCFG_FIXED_SIZE) %
         PROS_ACPI_MCFG_ALLOCATION_SIZE) != 0u)
        return table_length > available_bytes ? PROS_ACPI_MCFG_ERANGE :
                                                PROS_ACPI_MCFG_EFORMAT;
    if (bytes[ACPI_REVISION_OFFSET] != 1u)
        return PROS_ACPI_MCFG_EUNSUPPORTED;
    if (!bytes_are_zero(bytes + MCFG_RESERVED_OFFSET, 8u))
        return PROS_ACPI_MCFG_EFORMAT;
    if (!checksum_valid(bytes, table_length))
        return PROS_ACPI_MCFG_ECHECKSUM;

    entry_count = (table_length - PROS_ACPI_MCFG_FIXED_SIZE) /
                  PROS_ACPI_MCFG_ALLOCATION_SIZE;
    if (entry_count > PROS_ACPI_MCFG_MAX_ALLOCATIONS ||
        entry_count > capacity)
        return PROS_ACPI_MCFG_ENOSPC;
    if (entry_count != 0u && !allocations)
        return PROS_ACPI_MCFG_EINVAL;

    /*
     * Validate every record and reject overlaps before publishing any output.
     * The fixed maximum bounds the pairwise overlap check to a finite amount
     * of work while avoiding a large temporary stack allocation.
     */
    for (uint32_t i = 0u; i < entry_count; ++i) {
        const uint8_t *entry = bytes + MCFG_ALLOCATION_OFFSET +
                               (size_t)i * PROS_ACPI_MCFG_ALLOCATION_SIZE;
        int rc = decode_allocation(entry, physical_limit, &current);
        if (rc != PROS_ACPI_MCFG_OK)
            return rc;

        for (uint32_t j = 0u; j < i; ++j) {
            const uint8_t *previous_entry =
                bytes + MCFG_ALLOCATION_OFFSET +
                (size_t)j * PROS_ACPI_MCFG_ALLOCATION_SIZE;
            struct pros_acpi_mcfg_allocation previous;
            rc = decode_allocation(previous_entry, physical_limit, &previous);
            if (rc != PROS_ACPI_MCFG_OK)
                return rc;
            if (allocation_overlaps(&current, &previous))
                return PROS_ACPI_MCFG_EOVERLAP;
        }
    }

    for (uint32_t i = 0u; i < entry_count; ++i) {
        const uint8_t *entry = bytes + MCFG_ALLOCATION_OFFSET +
                               (size_t)i * PROS_ACPI_MCFG_ALLOCATION_SIZE;
        int rc = decode_allocation(entry, physical_limit, &allocations[i]);
        if (rc != PROS_ACPI_MCFG_OK)
            return rc;
    }

    *allocation_count = entry_count;
    return PROS_ACPI_MCFG_OK;
}
