#ifndef PROSENJIT_USER_SEGMENT_STATE_H
#define PROSENJIT_USER_SEGMENT_STATE_H

#include <stdint.h>

/*
 * Per-thread user segment bases are stored here before any privileged
 * FS_BASE/GS_BASE switching is enabled. This module never executes RDMSR,
 * WRMSR, or SWAPGS. A future scheduler/entry implementation must serialize
 * access while the owning thread is not running, or with its CPU interrupts
 * disabled and CPU ownership held.
 */
#define PROS_USER_SEGMENT_BASE_MAX 0x00007FFFFFFFFFFFULL

struct pros_user_segment_state {
    uint64_t fs_base;
    uint64_t gs_base;
};

static inline int pros_user_segment_base_valid(uint64_t base) {
    return base <= PROS_USER_SEGMENT_BASE_MAX;
}

static inline void pros_user_segment_state_init(
    struct pros_user_segment_state *state) {
    if (!state) return;
    state->fs_base = 0;
    state->gs_base = 0;
}

/* Validate both inputs before mutation; failures preserve the old state. */
static inline int pros_user_segment_state_set(
    struct pros_user_segment_state *state,
    uint64_t fs_base, uint64_t gs_base) {
    if (!state || !pros_user_segment_base_valid(fs_base) ||
        !pros_user_segment_base_valid(gs_base))
        return -1;
    state->fs_base = fs_base;
    state->gs_base = gs_base;
    return 0;
}

static inline int pros_user_segment_state_validate(
    const struct pros_user_segment_state *state) {
    return state && pros_user_segment_base_valid(state->fs_base) &&
           pros_user_segment_base_valid(state->gs_base);
}

#endif
