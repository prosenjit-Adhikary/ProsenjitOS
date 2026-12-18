#ifndef PROSENJIT_APIC_IRQ_H
#define PROSENJIT_APIC_IRQ_H

#include <stdint.h>

/*
 * Reserve a small, explicit xAPIC external-interrupt vector window.
 * 0x20-0x2F remain legacy PIC vectors and 0x80 remains the CPL3 syscall.
 * 0xFF is the architectural local-APIC spurious vector and never receives EOI.
 */
#define PROS_APIC_VECTOR_TIMER       0x40u
#define PROS_APIC_VECTOR_KEYBOARD    0x41u
#define PROS_APIC_VECTOR_ERROR       0x4Fu
#define PROS_APIC_VECTOR_DEVICE_MIN  0x42u
#define PROS_APIC_VECTOR_DEVICE_MAX  0x7Eu
#define PROS_APIC_VECTOR_SPURIOUS    0xFFu

#define PROS_APIC_IRQ_OK      0
#define PROS_APIC_IRQ_EINVAL -1

enum pros_apic_vector_kind {
    PROS_APIC_VECTOR_INVALID = 0,
    PROS_APIC_VECTOR_TIMER_KIND,
    PROS_APIC_VECTOR_KEYBOARD_KIND,
    PROS_APIC_VECTOR_DEVICE_KIND,
    PROS_APIC_VECTOR_ERROR_KIND,
    PROS_APIC_VECTOR_SPURIOUS_KIND
};

/*
 * Decode only vectors explicitly owned by the APIC interrupt contract.
 * eoi_required is false only for the architectural spurious vector.
 * This is a policy helper; it does not install IDT gates or enable routing.
 */
int pros_apic_vector_decode(uint8_t vector,
                            enum pros_apic_vector_kind *kind,
                            uint8_t *eoi_required);

#endif
