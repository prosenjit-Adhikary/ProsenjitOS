#ifndef PROSENJIT_APIC_VECTORS_H
#define PROSENJIT_APIC_VECTORS_H

/*
 * Canonical xAPIC vector namespace.
 *
 * 0x40 is the fixed local timer, 0x41 is reserved for a future local
 * keyboard path, 0x4F is the LAPIC error vector, 0x7F is a fixed SMP IPI,
 * and 0x80/0xFF are syscall/spurious. Only the documented device range
 * excluding these fixed vectors may be allocated or routed through IOAPIC.
 */
#define PROS_APIC_VECTOR_FIRST_EXTERNAL 0x40u
#define PROS_APIC_VECTOR_LAST_EXTERNAL  0x7Eu
#define PROS_APIC_VECTOR_TIMER          0x40u
#define PROS_APIC_VECTOR_KEYBOARD       0x41u
#define PROS_APIC_VECTOR_DEVICE_FIRST   0x42u
#define PROS_APIC_VECTOR_DEVICE_LAST   0x7Eu
#define PROS_APIC_VECTOR_ERROR          0x4Fu
#define PROS_APIC_VECTOR_SMP_IPI        0x7Fu
#define PROS_APIC_VECTOR_SYSCALL        0x80u
#define PROS_APIC_VECTOR_SPURIOUS       0xFFu
#define PROS_APIC_VECTOR_OWNER_RESERVED 0xFFu

#endif
