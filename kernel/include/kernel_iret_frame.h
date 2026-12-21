#ifndef PROSENJIT_KERNEL_IRET_FRAME_H
#define PROSENJIT_KERNEL_IRET_FRAME_H

#include <stdint.h>

#define PROS_KERNEL_IRET_FRAME_QWORDS 20u
#define PROS_KERNEL_IRET_FRAME_BYTES (PROS_KERNEL_IRET_FRAME_QWORDS * 8u)

/*
 * Validate a saved kernel-mode 64-bit IRETQ frame. Kernel text is linked in
 * the low identity-mapped region during this boot stage, while thread stacks
 * are supervisor high-half mappings. Also accept a high-half kernel RIP for
 * future higher-half text mappings. The caller separately validates that
 * kernel_rsp belongs to the active thread's guarded stack.
 *
 * SS may be the ordinary kernel data selector or NULL: long-mode privilege
 * stack switches force a NULL SS for the new inner-level stack.
 */
static inline int pros_kernel_iret_frame_valid(
    uint64_t rip, uint64_t cs, uint64_t rflags,
    uint64_t kernel_rsp, uint64_t kernel_ss,
    uint64_t kernel_text_start, uint64_t kernel_text_end) {
    const uint64_t kernel_address_base = 0xFFFF800000000000ULL;
    const uint64_t forbidden_rflags =
        (3ULL << 12) | (1ULL << 14) | (1ULL << 17);
    const int rip_in_kernel_text =
        kernel_text_start < kernel_text_end &&
        rip >= kernel_text_start && rip < kernel_text_end;

    return (rip >= kernel_address_base || rip_in_kernel_text) &&
           cs == 0x08u &&
           kernel_rsp >= kernel_address_base &&
           (kernel_ss == 0u || kernel_ss == 0x10u) &&
           (rflags & 0x2u) != 0u &&
           (rflags & forbidden_rflags) == 0u;
}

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
