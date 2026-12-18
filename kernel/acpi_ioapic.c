#include "acpi.h"

static void clear_route(struct pros_acpi_gsi_route *route)
{
    route->gsi = 0u;
    route->pin = 0u;
    route->ioapic_index = 0u;
}

int pros_acpi_resolve_gsi(const struct pros_acpi_madt *madt,
                          const uint8_t *max_redirection_entries,
                          uint32_t entry_count, uint32_t gsi,
                          struct pros_acpi_gsi_route *out)
{
    uint32_t match = UINT32_MAX;
    uint32_t match_pin = 0u;
    uint32_t last[PROS_ACPI_MAX_IOAPICS];

    if (!out)
        return PROS_ACPI_IRQ_EINVAL;
    clear_route(out);
    if (!madt || !max_redirection_entries || madt->ioapic_count == 0u ||
        madt->ioapic_count > PROS_ACPI_MAX_IOAPICS ||
        entry_count != madt->ioapic_count)
        return PROS_ACPI_IRQ_EINVAL;

    for (uint32_t i = 0u; i < madt->ioapic_count; ++i) {
        const struct pros_acpi_ioapic *io = &madt->ioapics[i];
        uint32_t max_entry = max_redirection_entries[i];

        if (io->address == 0u || (io->address & 0xFFFu) != 0u ||
            max_entry > UINT32_MAX - io->gsi_base)
            return PROS_ACPI_IRQ_EFORMAT;
        last[i] = io->gsi_base + max_entry;

        for (uint32_t j = 0u; j < i; ++j) {
            const struct pros_acpi_ioapic *old = &madt->ioapics[j];
            if (io->id == old->id || io->address == old->address ||
                (io->gsi_base <= last[j] && old->gsi_base <= last[i]))
                return PROS_ACPI_IRQ_EFORMAT;
        }

        if (gsi >= io->gsi_base && gsi <= last[i]) {
            if (match != UINT32_MAX)
                return PROS_ACPI_IRQ_EFORMAT;
            match = i;
            match_pin = gsi - io->gsi_base;
        }
    }

    if (match == UINT32_MAX)
        return PROS_ACPI_GSI_ENOTFOUND;
    out->gsi = gsi;
    out->pin = (uint16_t)match_pin;
    out->ioapic_index = (uint8_t)match;
    return PROS_ACPI_IRQ_OK;
}

int pros_acpi_ioapic_build_redirection(uint8_t vector,
                                       uint8_t destination_apic_id,
                                       uint8_t active_low,
                                       uint8_t level_triggered,
                                       uint8_t masked,
                                       uint64_t *entry)
{
    uint32_t low;

    if (!entry)
        return PROS_ACPI_IOAPIC_EINVAL;
    *entry = 0u;
    if (vector < PROS_ACPI_IOAPIC_REDIR_VECTOR_MIN ||
        vector > PROS_ACPI_IOAPIC_REDIR_VECTOR_MAX ||
        active_low > 1u || level_triggered > 1u || masked > 1u)
        return PROS_ACPI_IOAPIC_EFORMAT;

    low = vector;
    if (active_low)
        low |= PROS_ACPI_IOAPIC_REDIR_POLARITY_LOW;
    if (level_triggered)
        low |= PROS_ACPI_IOAPIC_REDIR_TRIGGER_LEVEL;
    if (masked)
        low |= PROS_ACPI_IOAPIC_REDIR_MASKED;

    *entry = (uint64_t)low | ((uint64_t)destination_apic_id << 56);
    return PROS_ACPI_IOAPIC_OK;
}

int pros_acpi_ioapic_decode_version(uint32_t version_register,
                                    uint8_t *max_redirection_entry)
{
    if (!max_redirection_entry)
        return PROS_ACPI_IOAPIC_EINVAL;
    *max_redirection_entry = 0u;
    if ((version_register & PROS_ACPI_IOAPIC_VERSION_RESERVED_MASK) != 0u)
        return PROS_ACPI_IOAPIC_EFORMAT;
    *max_redirection_entry = (uint8_t)((version_register >> 16) & 0xFFu);
    return PROS_ACPI_IOAPIC_OK;
}

int pros_acpi_ioapic_read_version(
    const struct pros_acpi_ioapic *ioapic,
    const struct pros_acpi_ioapic_mmio_ops *ops,
    uint32_t *version_register)
{
    volatile uint32_t *registers = 0;
    int rc;

    if (!version_register)
        return PROS_ACPI_IOAPIC_EINVAL;
    *version_register = 0u;
    if (!ioapic || !ops || !ops->is_reserved || !ops->map_uncached ||
        !ops->unmap || ioapic->address == 0u ||
        (ioapic->address & 0xFFFu) != 0u)
        return PROS_ACPI_IOAPIC_EINVAL;
    if (!ops->is_reserved(ops->context, ioapic->address,
                          PROS_ACPI_IOAPIC_MMIO_PAGE_SIZE))
        return PROS_ACPI_IOAPIC_ERESERVED;

    rc = ops->map_uncached(ops->context, ioapic->address,
                           PROS_ACPI_IOAPIC_REGISTER_WINDOW_SIZE,
                           &registers);
    if (rc != 0 || !registers)
        return PROS_ACPI_IOAPIC_EMAP;

    registers[0] = PROS_ACPI_IOAPIC_REG_VERSION;
    __asm__ volatile ("" : : : "memory");
    *version_register = registers[4];
    __asm__ volatile ("" : : : "memory");
    ops->unmap(ops->context, registers,
               PROS_ACPI_IOAPIC_REGISTER_WINDOW_SIZE);
    return PROS_ACPI_IOAPIC_OK;
}

int pros_acpi_lapic_read_metadata(
    uint64_t physical_address,
    const struct pros_acpi_ioapic_mmio_ops *ops,
    struct pros_acpi_lapic_metadata *metadata)
{
    volatile uint32_t *registers = 0;
    uint32_t id_register;
    uint32_t version_register;
    int rc;

    if (!metadata)
        return PROS_ACPI_LAPIC_EINVAL;
    metadata->apic_id = 0u;
    metadata->version = 0u;
    metadata->max_lvt = 0u;
    if (!ops || !ops->is_reserved || !ops->map_uncached || !ops->unmap ||
        physical_address == 0u || (physical_address & 0xFFFu) != 0u)
        return PROS_ACPI_LAPIC_EINVAL;
    if (!ops->is_reserved(ops->context, physical_address,
                          PROS_ACPI_IOAPIC_MMIO_PAGE_SIZE))
        return PROS_ACPI_LAPIC_ERESERVED;

    rc = ops->map_uncached(ops->context, physical_address,
                           PROS_ACPI_LAPIC_REGISTER_WINDOW_SIZE,
                           &registers);
    if (rc != 0 || !registers)
        return PROS_ACPI_LAPIC_EMAP;

    __asm__ volatile ("" : : : "memory");
    id_register = registers[8];
    version_register = registers[12];
    __asm__ volatile ("" : : : "memory");
    ops->unmap(ops->context, registers,
               PROS_ACPI_LAPIC_REGISTER_WINDOW_SIZE);

    /*
     * Local APIC ID and Version registers have architecturally reserved bits.
     * Reject unexpected values rather than publishing partially trusted
     * firmware/MMIO metadata to later interrupt-routing code.
     */
    if ((id_register & 0x00FFFFFFu) != 0u ||
        (version_register & 0xFF00FF00u) != 0u)
        return PROS_ACPI_LAPIC_ERESERVED;

    metadata->apic_id = (uint8_t)(id_register >> 24);
    metadata->version = (uint8_t)(version_register & 0xFFu);
    metadata->max_lvt = (uint8_t)((version_register >> 16) & 0xFFu);
    return PROS_ACPI_LAPIC_OK;
}
