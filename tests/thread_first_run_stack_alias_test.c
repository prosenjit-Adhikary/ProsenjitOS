#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "thread.h"

#define TEST_STACK_QWORDS 64u
#define TEST_STACK_GUARD 0x6A09E667F3BCC909ULL
#define COOPERATIVE_WORDS 7u

int main(void)
{
    uint64_t stack[TEST_STACK_QWORDS];
    uint64_t cooperative_before[COOPERATIVE_WORDS];
    const size_t top = TEST_STACK_QWORDS;
    const size_t interrupt_words =
        sizeof(struct pros_interrupt_frame) / sizeof(uint64_t);
    const size_t cooperative_begin = top - COOPERATIVE_WORDS;
    const size_t interrupt_begin = top - interrupt_words;
    const size_t overlap_begin =
        cooperative_begin > interrupt_begin ? cooperative_begin : interrupt_begin;
    const size_t overlap_end = top;
    const size_t guard_index = interrupt_begin - 1u;

    _Static_assert(sizeof(struct pros_interrupt_frame) == 160u,
                   "interrupt frame ABI must remain 160 bytes");
    _Static_assert(COOPERATIVE_WORDS == 7u,
                   "cooperative startup image must remain seven qwords");

    if (interrupt_words != 20u || interrupt_begin >= cooperative_begin ||
        overlap_begin >= overlap_end ||
        overlap_end - overlap_begin != COOPERATIVE_WORDS ||
        guard_index >= interrupt_begin)
        return 1;

    for (size_t i = 0; i < TEST_STACK_QWORDS; ++i)
        stack[i] = 0xC3C3C3C3C3C3C3C3ULL;

    stack[guard_index] = TEST_STACK_GUARD;

    /* Model thread_initialize()'s seven-qword cooperative startup image. */
    for (size_t i = 0; i < COOPERATIVE_WORDS; ++i) {
        stack[cooperative_begin + i] = 0xA500000000000000ULL + i;
        cooperative_before[i] = stack[cooperative_begin + i];
    }

    /*
     * Model thread_schedule_interrupt() synthesizing its complete 20-qword
     * IRET image at stack_top - sizeof(struct pros_interrupt_frame).
     */
    memset(&stack[interrupt_begin], 0x5A,
           sizeof(struct pros_interrupt_frame));

    for (size_t i = 0; i < COOPERATIVE_WORDS; ++i) {
        if (stack[cooperative_begin + i] == cooperative_before[i]) {
            fprintf(stderr,
                    "expected IRET synthesis to overwrite cooperative qword %zu\n",
                    i);
            return 1;
        }
    }

    if (stack[guard_index] != TEST_STACK_GUARD) {
        fprintf(stderr, "lower stack guard was modified\n");
        return 1;
    }

    printf("first-run stack alias reproduced: cooperative=[%zu,%zu), "
           "IRET=[%zu,%zu), overlap=%zu qwords; lower guard intact\n",
           cooperative_begin, top, interrupt_begin, top,
           overlap_end - overlap_begin);
    return 0;
}
