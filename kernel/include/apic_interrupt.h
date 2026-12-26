#ifndef PROSENJIT_APIC_INTERRUPT_H
#define PROSENJIT_APIC_INTERRUPT_H

#include <stdint.h>
#include "apic.h"

typedef void (*pros_apic_timer_callback)(uint64_t *interrupt_frame);

/*
 * BSP-only APIC interrupt dispatch state. The caller must install the
 * dedicated IDT gates and keep APIC delivery masked until this is initialized.
 * This structure is not an SMP synchronization primitive.
 */
struct pros_apic_interrupt_controller {
    volatile uint32_t *lapic_registers;
    pros_apic_timer_callback timer_callback;
    uint64_t timer_interrupts;
    uint64_t error_interrupts;
    uint64_t spurious_interrupts;
    uint64_t unexpected_interrupts;
    uint64_t eoi_count;
    uint8_t initialized;
};

int pros_apic_interrupt_controller_init(
    struct pros_apic_interrupt_controller *controller,
    volatile uint32_t *lapic_registers,
    pros_apic_timer_callback timer_callback);

/* frame points at the synthetic vector/error pair, followed by saved GPRs. */
int pros_apic_interrupt_dispatch(
    struct pros_apic_interrupt_controller *controller,
    uint64_t *frame);

/* Kernel entry points called by the dedicated APIC assembly stubs. */
int kernel_apic_interrupt_init(volatile uint32_t *lapic_registers);
volatile uint32_t *kernel_apic_lapic_registers(void);
void kernel_apic_interrupt_dispatch(uint64_t *frame);

#endif
