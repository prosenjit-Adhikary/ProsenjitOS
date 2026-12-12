#include "apic.h"

#define APIC_PAGE_SIZE 4096ULL
#define APIC_IOAPIC_WINDOW_SIZE APIC_PAGE_SIZE

static int range_valid(uint64_t base, uint64_t length, uint64_t limit)
{
    return base != 0u && length != 0u && base < limit &&
           length <= limit - base;
}

int pros_apic_decode_base_msr(uint64_t value, uint8_t has_msr,
                              uint8_t has_apic, uint8_t physical_address_bits,
                              struct pros_apic_base_info *out)
{
    struct pros_apic_base_info decoded;
    uint64_t physical_limit;

    if (!out)
        return PROS_APIC_EINVAL;
    if (!has_msr || !has_apic)
        return PROS_APIC_EUNSUPPORTED;
    if (physical_address_bits < 32u || physical_address_bits > 52u)
        return PROS_APIC_EFORMAT;

    physical_limit = 1ULL << physical_address_bits;
    decoded.physical_base = value & PROS_APIC_BASE_ADDRESS_MASK;
    decoded.globally_enabled =
        (value & PROS_APIC_BASE_ENABLE) != 0u;
    decoded.x2apic_enabled =
        (value & PROS_APIC_BASE_X2APIC) != 0u;
    decoded.is_bsp = (value & PROS_APIC_BASE_BSP) != 0u;

    if (decoded.physical_base == 0u ||
        (decoded.physical_base & (APIC_PAGE_SIZE - 1u)) != 0u ||
        !range_valid(decoded.physical_base, APIC_PAGE_SIZE, physical_limit))
        return PROS_APIC_ERANGE;

    *out = decoded;
    return PROS_APIC_OK;
}

int pros_apic_validate_madt_topology(const struct pros_acpi_madt_info *madt,
                                     uint8_t physical_address_bits)
{
    uint64_t physical_limit;

    if (!madt)
        return PROS_APIC_EINVAL;
    if (physical_address_bits < 32u || physical_address_bits > 52u)
        return PROS_APIC_EFORMAT;
    physical_limit = 1ULL << physical_address_bits;

    if (madt->local_apic_address == 0u ||
        (madt->local_apic_address & (APIC_PAGE_SIZE - 1u)) != 0u ||
        !range_valid(madt->local_apic_address, APIC_PAGE_SIZE,
                     physical_limit))
        return PROS_APIC_ERANGE;

    if (madt->ioapic_count > PROS_ACPI_MADT_MAX_IOAPICS ||
        madt->iso_count > PROS_ACPI_MADT_MAX_ISO ||
        madt->cpu_count > PROS_ACPI_MADT_MAX_CPUS)
        return PROS_APIC_EFORMAT;

    for (uint32_t i = 0u; i < madt->ioapic_count; ++i) {
        uint64_t address = madt->ioapics[i].address;
        if (address == 0u || (address & (APIC_PAGE_SIZE - 1u)) != 0u ||
            !range_valid(address, APIC_IOAPIC_WINDOW_SIZE, physical_limit))
            return PROS_APIC_ERANGE;
        if (address < madt->local_apic_address + APIC_PAGE_SIZE &&
            madt->local_apic_address < address + APIC_IOAPIC_WINDOW_SIZE)
            return PROS_APIC_EOVERLAP;
        for (uint32_t j = 0u; j < i; ++j) {
            uint64_t previous = madt->ioapics[j].address;
            if (address < previous + APIC_IOAPIC_WINDOW_SIZE &&
                previous < address + APIC_IOAPIC_WINDOW_SIZE)
                return PROS_APIC_EOVERLAP;
        }
    }

    for (uint32_t i = 0u; i < madt->iso_count; ++i) {
        if (madt->isos[i].bus != 0u || madt->isos[i].source >= 16u)
            return PROS_APIC_EFORMAT;
        for (uint32_t j = 0u; j < i; ++j)
            if (madt->isos[i].source == madt->isos[j].source)
                return PROS_APIC_EFORMAT;
    }

    return PROS_APIC_OK;
}
