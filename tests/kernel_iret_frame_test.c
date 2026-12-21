#include <stdint.h>
#include <stdio.h>
#include "kernel_iret_frame.h"

#define KERNEL_BASE 0xFFFF800000000000ULL

static int expect(int condition, const char *name) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", name);
        return 1;
    }
    return 0;
}

int main(void) {
    uint64_t frame[PROS_KERNEL_IRET_FRAME_QWORDS];
    for (uint32_t i = 0; i < PROS_KERNEL_IRET_FRAME_QWORDS; ++i)
        frame[i] = 0xA5A5A5A5A5A5A5A5ULL;

    const uint64_t thread = KERNEL_BASE + 0x2000u;
    const uint64_t entry = KERNEL_BASE + 0x3000u;
    const uint64_t stack_top = KERNEL_BASE + 0x8000u;
    int failures = 0;

    failures += expect(pros_kernel_iret_frame_seed(
        frame, thread, entry, stack_top), "valid first-run frame seed");
    for (uint32_t i = 0; i < PROS_KERNEL_IRET_FRAME_QWORDS; ++i) {
        if (i == 11u || i == 15u || i == 16u || i == 17u ||
            i == 18u || i == 19u)
            continue;
        failures += expect(frame[i] == 0u, "unused GPR slot cleared");
    }
    failures += expect(frame[11] == thread, "R12 thread argument");
    failures += expect(frame[15] == entry, "kernel trampoline RIP");
    failures += expect(frame[16] == 0x08u, "kernel CS");
    failures += expect(frame[17] == 0x002u, "interrupts remain disabled");
    failures += expect(frame[18] == stack_top, "IRETQ restores valid stack top");
    failures += expect(frame[19] == 0x10u, "kernel SS");
    failures += expect(PROS_KERNEL_IRET_FRAME_BYTES == 160u,
                       "complete five-qword IRETQ frame size");

    for (uint32_t i = 0; i < PROS_KERNEL_IRET_FRAME_QWORDS; ++i)
        frame[i] = 0x5A5A5A5A5A5A5A5AULL;
    failures += expect(!pros_kernel_iret_frame_seed(
        frame, thread, entry, stack_top + 8u), "misaligned stack top rejected");
    for (uint32_t i = 0; i < PROS_KERNEL_IRET_FRAME_QWORDS; ++i)
        failures += expect(frame[i] == 0x5A5A5A5A5A5A5A5AULL,
                           "invalid input leaves frame unchanged");
    failures += expect(!pros_kernel_iret_frame_seed(
        frame, 0u, entry, stack_top), "null thread pointer rejected");
    failures += expect(!pros_kernel_iret_frame_seed(
        frame, thread, 0u, stack_top), "null entry rejected");
    failures += expect(!pros_kernel_iret_frame_seed(
        frame, thread, entry, 0x1000u), "non-kernel stack rejected");

    if (failures != 0) return 1;
    puts("kernel IRETQ frame construction tests passed");
    return 0;
}
