#include "apic_interrupt.h"

int pros_apic_interrupt_controller_init(
    struct pros_apic_interrupt_controller *controller,
    volatile uint32_t *lapic_registers,
    pros_apic_timer_callback timer_callback)
{
    if (!controller || !lapic_registers || !timer_callback ||
        (((uintptr_t)lapic_registers) & 3u) != 0u)
        return PROS_APIC_EINVAL;

    controller->lapic_registers = lapic_registers;
    controller->timer_callback = timer_callback;
    controller->timer_interrupts = 0u;
    controller->error_interrupts = 0u;
    controller->spurious_interrupts = 0u;
    controller->unexpected_interrupts = 0u;
    controller->eoi_count = 0u;
    controller->initialized = 1u;
    return PROS_APIC_OK;
}

static void apic_dispatch_eoi(struct pros_apic_interrupt_controller *controller)
{
    pros_apic_lapic_eoi(controller->lapic_registers);
    ++controller->eoi_count;
}

int pros_apic_interrupt_dispatch(
    struct pros_apic_interrupt_controller *controller,
    uint64_t *frame)
{
    uint8_t vector;

    if (!controller || !frame || !controller->initialized ||
        !controller->lapic_registers || !controller->timer_callback)
        return PROS_APIC_EINVAL;

    /* Assembly supplies the synthetic vector/error pair before saved GPRs. */
    vector = (uint8_t)frame[0];

    /* A spurious APIC vector is not placed in the in-service register. */
    if (vector == PROS_APIC_VECTOR_SPURIOUS) {
        ++controller->spurious_interrupts;
        return PROS_APIC_OK;
    }

    if (vector == PROS_APIC_VECTOR_ERROR) {
        (void)pros_apic_lapic_read_clear_esr(controller->lapic_registers);
        ++controller->error_interrupts;
        apic_dispatch_eoi(controller);
        return PROS_APIC_OK;
    }

    if (vector == PROS_APIC_VECTOR_LAPIC_TIMER) {
        ++controller->timer_interrupts;
        /* Match the PIC timer callback ABI: pass saved GPRs, not vector/error. */
        controller->timer_callback(frame + 2);
        apic_dispatch_eoi(controller);
        return PROS_APIC_OK;
    }

    if (vector > PROS_APIC_VECTOR_LAPIC_TIMER &&
        vector <= PROS_APIC_VECTOR_LAST_EXTERNAL &&
        vector != PROS_APIC_VECTOR_SYSCALL) {
        ++controller->unexpected_interrupts;
        /* Every accepted non-spurious APIC vector must retire its ISR bit. */
        apic_dispatch_eoi(controller);
        return PROS_APIC_OK;
    }

    /* Do not EOI exceptions, PIC vectors, or unrecognized system vectors. */
    return PROS_APIC_EINVAL;
}
