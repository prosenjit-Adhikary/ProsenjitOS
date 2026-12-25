#ifndef PROSENJIT_APIC_VECTORS_H
#define PROSENJIT_APIC_VECTORS_H

/* Canonical xAPIC fixed/system/device vector namespace. */
#define PROS_APIC_VECTOR_FIRST_EXTERNAL 0x40u
#define PROS_APIC_VECTOR_LAST_EXTERNAL  0x7Eu
#define PROS_APIC_VECTOR_TIMER          0x40u
#define PROS_APIC_VECTOR_KEYBOARD       0x41u
#define PROS_APIC_VECTOR_DEVICE_FIRST   0x42u
#define PROS_APIC_VECTOR_DEVICE_LAST    0x7Eu
#define PROS_APIC_VECTOR_ERROR          0x4Fu
/* Fixed physical-destination IPI; never handed to the device allocator. */
#define PROS_APIC_VECTOR_SMP_IPI        0x7Fu
#define PROS_APIC_VECTOR_SYSCALL        0x80u
#define PROS_APIC_VECTOR_SPURIOUS       0xFFu

/* Internal ownership sentinels are not valid device-owner values. */
#define PROS_APIC_VECTOR_OWNER_LAPIC_TIMER 0xA8u
#define PROS_APIC_VECTOR_OWNER_RESERVED    0xFFu

#endif
