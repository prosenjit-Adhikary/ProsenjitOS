#include "acpi.h"

static void clear_route(struct pros_acpi_isa_irq_route *route)
{
    route->gsi = 0u;
    route->active_low = 0u;
    route->level_triggered = 0u;
    route->overridden = 0u;
}

static int decode_isa_flags(uint16_t flags,
                            uint8_t *active_low,
                            uint8_t *level_triggered)
{
    uint16_t polarity = (uint16_t)(flags & 3u);
    uint16_t trigger = (uint16_t)((flags >> 2) & 3u);

    if (!active_low || !level_triggered || (flags & 0xFFF0u) != 0u ||
        polarity == 2u || trigger == 2u)
        return PROS_ACPI_IRQ_EFORMAT;

    /* ISA defaults are active-high and edge-triggered when conforming. */
    *active_low = (uint8_t)(polarity == 3u);
    *level_triggered = (uint8_t)(trigger == 3u);
    return PROS_ACPI_IRQ_OK;
}

int pros_acpi_resolve_isa_irq(const struct pros_acpi_madt *madt,
                              uint8_t irq,
                              struct pros_acpi_isa_irq_route *out)
{
    struct pros_acpi_isa_irq_route route = {0u, 0u, 0u, 0u};
    uint8_t found = 0u;

    if (!out)
        return PROS_ACPI_IRQ_EINVAL;
    clear_route(out);
    if (!madt || irq >= 16u ||
        madt->override_count > PROS_ACPI_MAX_OVERRIDES)
        return PROS_ACPI_IRQ_EINVAL;

    route.gsi = irq;
    for (uint32_t i = 0u; i < madt->override_count; ++i) {
        const struct pros_acpi_interrupt_override *entry =
            &madt->overrides[i];
        uint8_t active_low;
        uint8_t level_triggered;

        /* Reject impossible in-memory records instead of trusting a parser
         * or caller to have constructed this public structure correctly. */
        if (entry->bus != 0u || entry->source >= 16u ||
            decode_isa_flags(entry->flags, &active_low,
                             &level_triggered) != PROS_ACPI_IRQ_OK)
            return PROS_ACPI_IRQ_EFORMAT;

        for (uint32_t j = 0u; j < i; ++j) {
            if (madt->overrides[j].bus == entry->bus &&
                madt->overrides[j].source == entry->source)
                return PROS_ACPI_IRQ_EFORMAT;
        }

        if (entry->source != irq)
            continue;
        if (found)
            return PROS_ACPI_IRQ_EFORMAT;
        route.gsi = entry->gsi;
        route.active_low = active_low;
        route.level_triggered = level_triggered;
        route.overridden = 1u;
        found = 1u;
    }

    *out = route;
    return PROS_ACPI_IRQ_OK;
}
