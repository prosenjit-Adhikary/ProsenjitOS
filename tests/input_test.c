#include <stdio.h>
#include "driver_class.h"
#include "input.h"

_Static_assert(sizeof(struct pros_input_event) == 32u,
               "versioned userspace input event ABI changed");
_Static_assert(sizeof(struct pros_driver_input_event) == 8u,
               "driver-private input sample layout changed");

static int input_peek_commit_test(void)
{
    struct pros_input_event events[2];
    uint32_t count = 0u;

    pros_input_init();
    if (pros_input_consumer_begin() != PROS_INPUT_OK)
        return 1;
    if (pros_input_consumer_begin() != PROS_INPUT_EBUSY ||
        pros_input_read_events(events, 2u, &count) != PROS_INPUT_EBUSY) {
        pros_input_consumer_end();
        return 1;
    }
    pros_input_consumer_end();
    if (pros_input_peek_events(events, 2u, &count) != PROS_INPUT_ENOENT ||
        count != 0u)
        return 1;

    if (pros_input_submit_key(0x1Eu, 1u, 0x1234u) != PROS_INPUT_OK ||
        pros_input_peek_events(events, 2u, &count) != PROS_INPUT_OK ||
        count != 1u || events[0].type != PROS_INPUT_KEY ||
        events[0].value0 != 0x1Eu ||
        events[0].timestamp != 0x1234u ||
        events[0].flags != PROS_INPUT_FLAG_PRESS)
        return 1;

    /* Peeking is non-destructive, even after an invalid oversized consume. */
    if (pros_input_peek_events(events, 2u, &count) != PROS_INPUT_OK ||
        count != 1u || events[0].value0 != 0x1Eu ||
        pros_input_consume_events(2u) != PROS_INPUT_EINVAL ||
        pros_input_peek_events(events, 2u, &count) != PROS_INPUT_OK ||
        count != 1u || events[0].value0 != 0x1Eu)
        return 1;

    if (pros_input_consume_events(1u) != PROS_INPUT_OK ||
        pros_input_peek_events(events, 2u, &count) != PROS_INPUT_ENOENT ||
        count != 0u)
        return 1;

    /* The convenience reader commits only the event batch it returns. */
    if (pros_input_submit_key(0x1Eu, 0u, 0x5678u) != PROS_INPUT_OK ||
        pros_input_read_events(events, 2u, &count) != PROS_INPUT_OK ||
        count != 1u || events[0].value0 != 0x1Eu ||
        events[0].timestamp != 0x5678u ||
        events[0].flags != PROS_INPUT_FLAG_RELEASE ||
        pros_input_peek_events(events, 2u, &count) != PROS_INPUT_ENOENT ||
        count != 0u)
        return 1;

    return 0;
}

int main(void)
{
    if (pros_input_selftest() != PROS_INPUT_OK) {
        fputs("native input decoder/queue tests failed\n", stderr);
        return 1;
    }
    if (input_peek_commit_test() != 0) {
        fputs("native input peek/commit transaction tests failed\n", stderr);
        return 1;
    }
    puts("native input decoder/queue/peek-commit tests passed");
    return 0;
}
