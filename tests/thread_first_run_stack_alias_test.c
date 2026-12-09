#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "thread.h"

#define TEST_STACK_QWORDS 64u
#define TEST_STACK_GUARD 0x6A09E667F3BCC909ULL

int main(void)
{
    uint64_t stack[TEST_STACK_QWORDS];
    uint64_t cooperative_before[PROS_THREAD_COOPERATIVE_STARTUP_WORDS];
    const size_t top = TEST_STACK_QWORDS;
    const size_t interrupt_words =
        sizeof(struct pros_interrupt_frame) / sizeof(uint64_t);
    const size_t cooperative_words = PROS_THREAD_COOPERATIVE_STARTUP_WORDS;
    const size_t cooperative_begin = top - cooperative_words;
    const size_t interrupt_begin =
        top - interrupt_words - cooperative_words;
    const size_t interrupt_end = interrupt_begin + interrupt_words;
    const size_t guard_index = interrupt_begin - 1u;
    struct pros_interrupt_frame *frame =
        (struct pros_interrupt_frame *)&stack[interrupt_begin];

    _Static_assert(sizeof(struct pros_interrupt_frame) == 160u,
                   "interrupt frame ABI must remain 160 bytes");
    _Static_assert(PROS_THREAD_COOPERATIVE_STARTUP_WORDS == 7u,
                   "cooperative startup image must remain seven qwords");

    if (interrupt_words != 20u || interrupt_begin >= cooperative_begin ||
        interrupt_end != cooperative_begin || interrupt_end > top ||
        guard_index >= interrupt_begin)
        return 1;

    for (size_t i = 0; i < TEST_STACK_QWORDS; ++i)
        stack[i] = 0xC3C3C3C3C3C3C3C3ULL;

    stack[guard_index] = TEST_STACK_GUARD;

    /* Model thread_initialize()'s seven-qword cooperative startup image. */
    for (size_t i = 0; i < cooperative_words; ++i) {
        stack[cooperative_begin + i] = 0xA500000000000000ULL + i;
        cooperative_before[i] = stack[cooperative_begin + i];
    }

    /* Model the production IRET image immediately below the startup image. */
    memset(frame, 0x5A, sizeof(*frame));
    frame->rip = 0x12345678u;
    frame->cs = 0x08u;
    frame->rflags = 0x202u;
    frame->user_rsp = top;
    frame->user_ss = 0u;

    for (size_t i = 0; i < cooperative_words; ++i) {
        if (stack[cooperative_begin + i] != cooperative_before[i]) {
            fprintf(stderr,
                    "IRET synthesis corrupted cooperative startup qword %zu\n",
                    i);
            return 1;
        }
    }

    if (stack[guard_index] != TEST_STACK_GUARD ||
        frame->user_rsp != top || frame->rip != 0x12345678u ||
        frame->cs != 0x08u || frame->rflags != 0x202u) {
        fprintf(stderr, "IRET frame, stack guard, or target RSP validation failed\n");
        return 1;
    }

    printf("first-run stack images are disjoint: IRET=[%zu,%zu), "
           "cooperative=[%zu,%zu); lower guard intact; IRET RSP=%zu\n",
           interrupt_begin, interrupt_end, cooperative_begin, top,
           (size_t)frame->user_rsp);
    return 0;
}
