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

    if (failures) return 1;
    puts("per-thread user FS/GS state validation test passed");
    return 0;
}
