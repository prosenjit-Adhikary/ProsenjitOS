#include "acpi_mcfg.h"

#define ACPI_MCFG_CHECKSUM_OFFSET 9u
#define ACPI_MCFG_RESERVED_OFFSET 36u
#define ACPI_MCFG_RESERVED_SIZE 8u
#define ACPI_MCFG_ENTRY_RESERVED_OFFSET 12u
#define ACPI_MCFG_ENTRY_RESERVED_SIZE 4u

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t *p)
{
    return (uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4u) << 32);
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

static int allocation_validate(const struct pros_acpi_mcfg_allocation *entry)
{
    uint64_t bus_count;
    uint64_t extent;
    if (!entry || entry->base_address == 0u ||
        (entry->base_address & (PROS_ACPI_MCFG_ECAM_BUS_SIZE - 1u)) != 0u ||
        entry->start_bus > entry->end_bus)
        return PROS_ACPI_MCFG_EFORMAT;

    bus_count = (uint64_t)entry->end_bus - entry->start_bus + 1u;
    extent = bus_count * PROS_ACPI_MCFG_ECAM_BUS_SIZE;
    if (entry->base_address > UINT64_MAX - extent)
        return PROS_ACPI_MCFG_EOVERFLOW;
    return PROS_ACPI_MCFG_OK;
}

static int allocations_overlap(
    const struct pros_acpi_mcfg_allocation *a,
    const struct pros_acpi_mcfg_allocation *b)
{
    uint64_t a_size = ((uint64_t)a->end_bus - a->start_bus + 1u) *
                      PROS_ACPI_MCFG_ECAM_BUS_SIZE;
    uint64_t b_size = ((uint64_t)b->end_bus - b->start_bus + 1u) *
                      PROS_ACPI_MCFG_ECAM_BUS_SIZE;
    uint64_t a_end = a->base_address + a_size;
    uint64_t b_end = b->base_address + b_size;

    if (a->segment_group == b->segment_group &&
        a->start_bus <= b->end_bus && b->start_bus <= a->end_bus)
        return 1;
    return a->base_address < b_end && b->base_address < a_end;
}

int pros_acpi_mcfg_parse(const void *table, size_t available_bytes,
                         struct pros_acpi_mcfg_allocation *out,
                         size_t capacity, size_t *out_count)
{
    const uint8_t *bytes = (const uint8_t *)table;
    struct pros_acpi_mcfg_allocation parsed[PROS_ACPI_MCFG_MAX_ALLOCATIONS];
    size_t count;
    uint32_t length;

    if (!bytes || !out || !out_count || capacity == 0u)
        return PROS_ACPI_MCFG_EINVAL;
    if (available_bytes < PROS_ACPI_MCFG_HEADER_SIZE)
        return PROS_ACPI_MCFG_EBOUNDS;
    if (bytes[0] != 'M' || bytes[1] != 'C' ||
        bytes[2] != 'F' || bytes[3] != 'G' || bytes[8] != 1u)
        return PROS_ACPI_MCFG_EFORMAT;

    length = read_le32(bytes + 4u);
    if (length < PROS_ACPI_MCFG_HEADER_SIZE ||
        length > PROS_ACPI_MCFG_MAX_LENGTH ||
        (size_t)length > available_bytes)
        return PROS_ACPI_MCFG_EBOUNDS;
    if ((length - PROS_ACPI_MCFG_HEADER_SIZE) %
            PROS_ACPI_MCFG_ALLOCATION_SIZE != 0u)
        return PROS_ACPI_MCFG_EFORMAT;
    if (!bytes_are_zero(bytes + ACPI_MCFG_RESERVED_OFFSET,
                        ACPI_MCFG_RESERVED_SIZE))
        return PROS_ACPI_MCFG_EFORMAT;
    if (!checksum_valid(bytes, length))
        return PROS_ACPI_MCFG_ECHECKSUM;

    count = (length - PROS_ACPI_MCFG_HEADER_SIZE) /
            PROS_ACPI_MCFG_ALLOCATION_SIZE;
    if (count == 0u)
        return PROS_ACPI_MCFG_EFORMAT;
    if (count > PROS_ACPI_MCFG_MAX_ALLOCATIONS || count > capacity)
        return PROS_ACPI_MCFG_ENOSPC;

    for (size_t i = 0u; i < count; ++i) {
        const uint8_t *raw = bytes + PROS_ACPI_MCFG_HEADER_SIZE +
                             i * PROS_ACPI_MCFG_ALLOCATION_SIZE;
        struct pros_acpi_mcfg_allocation entry = {
            .base_address = read_le64(raw),
            .segment_group = (uint16_t)((uint16_t)raw[8] |
                                        ((uint16_t)raw[9] << 8)),
            .start_bus = raw[10],
            .end_bus = raw[11]
        };
        if (!bytes_are_zero(raw + ACPI_MCFG_ENTRY_RESERVED_OFFSET,
                            ACPI_MCFG_ENTRY_RESERVED_SIZE))
            return PROS_ACPI_MCFG_EFORMAT;
        {
            int rc = allocation_validate(&entry);
            if (rc != PROS_ACPI_MCFG_OK)
                return rc;
        }
        for (size_t j = 0u; j < i; ++j) {
            if (allocations_overlap(&entry, &parsed[j]))
                return PROS_ACPI_MCFG_EDUPLICATE;
        }
        parsed[i] = entry;
    }

    for (size_t i = 0u; i < count; ++i)
        out[i] = parsed[i];
    *out_count = count;
    return PROS_ACPI_MCFG_OK;
}
