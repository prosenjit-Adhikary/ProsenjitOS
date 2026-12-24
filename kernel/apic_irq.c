#include "apic_irq.h"

int pros_apic_vector_decode(uint8_t vector,
                            enum pros_apic_vector_kind *kind,
                            uint8_t *eoi_required)
{
    enum pros_apic_vector_kind decoded = PROS_APIC_VECTOR_INVALID;
    uint8_t acknowledge = 0u;

    if (!kind || !eoi_required)
        return PROS_APIC_IRQ_EINVAL;

    *kind = PROS_APIC_VECTOR_INVALID;
    *eoi_required = 0u;

    switch (vector) {
    case PROS_APIC_VECTOR_TIMER:
        decoded = PROS_APIC_VECTOR_TIMER_KIND;
        acknowledge = 1u;
        break;
    case PROS_APIC_VECTOR_KEYBOARD:
        decoded = PROS_APIC_VECTOR_KEYBOARD_KIND;
        acknowledge = 1u;
        break;
    case PROS_APIC_VECTOR_ERROR:
        decoded = PROS_APIC_VECTOR_ERROR_KIND;
        acknowledge = 1u;
        break;
    case PROS_APIC_VECTOR_SPURIOUS:
        decoded = PROS_APIC_VECTOR_SPURIOUS_KIND;
        /* APIC spurious interrupts must not be EOI'd. */
        break;
    default:
        if ((vector >= PROS_APIC_VECTOR_DEVICE_MIN &&
             vector <= 0x4Eu) ||
            (vector >= 0x50u &&
             vector <= PROS_APIC_VECTOR_DEVICE_MAX)) {
            decoded = PROS_APIC_VECTOR_DEVICE_KIND;
            acknowledge = 1u;
        } else {
            return PROS_APIC_IRQ_EINVAL;
        }
        break;
    }

    *kind = decoded;
    *eoi_required = acknowledge;
    return PROS_APIC_IRQ_OK;
}
