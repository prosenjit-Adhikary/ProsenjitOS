#include "acpi_ecam.h"

int pros_acpi_ecam_calculate_address(
    const struct pros_acpi_mcfg_allocation *allocations,
    size_t allocation_count, uint16_t segment, uint8_t bus,
    uint8_t device, uint8_t function, uint16_t register_offset,
    uint64_t *physical_address)
{
    const struct pros_acpi_mcfg_allocation *match = 0;
    uint64_t bus_offset;
    uint64_t device_offset;
    uint64_t function_offset;
    uint64_t offset;
    uint64_t address;

    if (!allocations || allocation_count == 0u ||
        allocation_count > PROS_ACPI_MCFG_MAX_ALLOCATIONS ||
        !physical_address)
        return PROS_ACPI_MCFG_EINVAL;
    if (device >= 32u || function >= 8u ||
        register_offset > 4092u || (register_offset & 3u) != 0u)
        return PROS_ACPI_MCFG_EFORMAT;

    for (size_t i = 0u; i < allocation_count; ++i) {
        const struct pros_acpi_mcfg_allocation *entry = &allocations[i];
        uint64_t bus_count;
        uint64_t extent;

        if (entry->base_address == 0u ||
            (entry->base_address & (PROS_ACPI_MCFG_ECAM_BUS_SIZE - 1u)) != 0u ||
            entry->start_bus > entry->end_bus)
            return PROS_ACPI_MCFG_EFORMAT;
        bus_count = (uint64_t)entry->end_bus - entry->start_bus + 1u;
        extent = bus_count * PROS_ACPI_MCFG_ECAM_BUS_SIZE;
        if (entry->base_address > UINT64_MAX - extent)
            return PROS_ACPI_MCFG_EOVERFLOW;

        if (entry->segment_group == segment &&
            bus >= entry->start_bus && bus <= entry->end_bus) {
            if (match)
                return PROS_ACPI_MCFG_EDUPLICATE;
            match = entry;
        }
    }

    if (!match)
        return PROS_ACPI_MCFG_ENOTFOUND;

    bus_offset = (uint64_t)(bus - match->start_bus) << 20;
    device_offset = (uint64_t)device << 15;
    function_offset = (uint64_t)function << 12;
    offset = bus_offset + device_offset + function_offset + register_offset;
    if (match->base_address > UINT64_MAX - offset)
        return PROS_ACPI_MCFG_EOVERFLOW;
    address = match->base_address + offset;
    *physical_address = address;
    return PROS_ACPI_MCFG_OK;
}
