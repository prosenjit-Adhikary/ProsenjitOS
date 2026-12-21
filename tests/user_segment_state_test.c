#include <stdint.h>
#include <stdio.h>
#include "user_segment_state.h"

static int expect(int condition, const char *message) {
    if (condition) return 0;
    fprintf(stderr, "user segment state test failed: %s\n", message);
    return 1;
}

int main(void) {
    struct pros_user_segment_state state = {
        .fs_base = 0x1234u,
        .gs_base = 0x5678u,
    };
    int failures = 0;

    pros_user_segment_state_init(&state);
    failures += expect(state.fs_base == 0 && state.gs_base == 0,
                       "initialization clears both bases");
    failures += expect(pros_user_segment_state_validate(&state),
                       "zero bases are valid");
    failures += expect(pros_user_segment_state_set(
                           &state, 0x1000u, 0x7FFFFFFFFFFFULL) == 0,
                       "accept lower-half canonical user bases");
    failures += expect(state.fs_base == 0x1000u &&
                       state.gs_base == 0x7FFFFFFFFFFFULL,
                       "valid update stores both bases");
    failures += expect(pros_user_segment_state_set(
                           &state, 0x2000u, 0x0000800000000000ULL) != 0,
                       "reject first non-canonical upper boundary");
    failures += expect(state.fs_base == 0x1000u &&
                       state.gs_base == 0x7FFFFFFFFFFFULL,
                       "invalid update leaves previous state unchanged");
    failures += expect(pros_user_segment_state_set(
                           &state, 0xFFFF800000000000ULL, 0) != 0,
                       "reject kernel-half canonical address");
    failures += expect(pros_user_segment_state_set(
                           &state, 0, 0xFFFFFFFFFFFFFFFFULL) != 0,
                       "reject non-canonical all-ones address");
    failures += expect(!pros_user_segment_state_validate(0),
                       "reject null state");
    failures += expect(pros_user_segment_state_set(0, 0, 0) != 0,
                       "reject null update target");
    pros_user_segment_state_init(0);

    /* Two independently owned threads must never alias segment state. */
    struct pros_user_segment_state thread_a;
    struct pros_user_segment_state thread_b;
    pros_user_segment_state_init(&thread_a);
    pros_user_segment_state_init(&thread_b);
    failures += expect(pros_user_segment_state_set(
                           &thread_a, 0x11110000u, 0x22220000u) == 0,
                       "initialize thread A segment bases");
    failures += expect(pros_user_segment_state_set(
                           &thread_b, 0x33330000u, 0x44440000u) == 0,
                       "initialize thread B segment bases");
    failures += expect(thread_a.fs_base == 0x11110000u &&
                       thread_a.gs_base == 0x22220000u &&
                       thread_b.fs_base == 0x33330000u &&
                       thread_b.gs_base == 0x44440000u,
                       "distinct threads retain independent FS/GS values");
    failures += expect(pros_user_segment_state_set(
                           &thread_a, 0x55550000u, 0x66660000u) == 0,
                       "update only thread A segment bases");
    failures += expect(thread_a.fs_base == 0x55550000u &&
                       thread_a.gs_base == 0x66660000u &&
                       thread_b.fs_base == 0x33330000u &&
                       thread_b.gs_base == 0x44440000u,
                       "updating one thread cannot mutate another thread");
    failures += expect(pros_user_segment_state_validate(&thread_a) &&
                       pros_user_segment_state_validate(&thread_b),
                       "both independent thread states remain valid");

    if (failures) return 1;
    puts("per-thread user FS/GS state validation test passed");
    return 0;
}
