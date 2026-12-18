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
    if (!madt || !max_redirection_entries ||
        madt->ioapic_count == 0u ||
        madt->ioapic_count > PROS_ACPI_MAX_IOAPICS ||
        entry_count != madt->ioapic_count)
        return PROS_ACPI_IRQ_EINVAL;

    for (uint32_t i = 0u; i < madt->ioapic_count; ++i) {
        const struct pros_acpi_ioapic *io = &madt->ioapics[i];
        uint32_t max_entry = max_redirection_entries[i];

        if (io->address == 0u || (io->address & 0xFFFu) != 0u)
            return PROS_ACPI_IRQ_EFORMAT;
        /* The version register exposes an 8-bit maximum index. Its
         * corresponding pin count is max_entry + 1 (1..256). */
        if (max_entry > UINT32_MAX - io->gsi_base)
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
