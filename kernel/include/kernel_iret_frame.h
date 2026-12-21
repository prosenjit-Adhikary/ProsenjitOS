#ifndef PROSENJIT_KERNEL_IRET_FRAME_H
#define PROSENJIT_KERNEL_IRET_FRAME_H

#include <stdint.h>

#define PROS_KERNEL_IRET_FRAME_QWORDS 20u
#define PROS_KERNEL_IRET_FRAME_BYTES (PROS_KERNEL_IRET_FRAME_QWORDS * 8u)

/*
 * Seed the complete 64-bit-mode IRETQ frame for a first-run kernel thread.
 * IRETQ always consumes RIP, CS, RFLAGS, RSP and SS, including a same-CPL
 * return. The caller must place this 160-byte frame at stack_top - 160.
 */
static inline int pros_kernel_iret_frame_seed(
    uint64_t *words, uint64_t thread_pointer,
    uint64_t entry, uint64_t stack_top) {
    if (!words || !thread_pointer || !entry ||
        stack_top < PROS_KERNEL_IRET_FRAME_BYTES ||
        stack_top < 0xFFFF800000000000ULL ||
        (stack_top & 0xFULL) != 0u)
        return 0;

    for (uint32_t i = 0; i < PROS_KERNEL_IRET_FRAME_QWORDS; ++i)
        words[i] = 0u;

    /* GPR prefix: R12 carries the thread pointer to thread_start_trampoline. */
    words[11] = thread_pointer;
    words[15] = entry;
    words[16] = 0x08u;
    words[17] = 0x002u; /* IF remains clear until the trampoline installs RSP. */
    words[18] = stack_top;
    words[19] = 0x10u;
    return 1;
}

#endif
