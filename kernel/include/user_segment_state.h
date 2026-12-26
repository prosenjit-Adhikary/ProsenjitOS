#ifndef PROSENJIT_USER_SEGMENT_STATE_H
#define PROSENJIT_USER_SEGMENT_STATE_H

#include <stdint.h>

/*
 * The kernel is currently identity-linked below 1 GiB. Reserving that lower
 * range for supervisor mappings lets the paranoid SWAPGS path distinguish a
 * kernel GS base from an untrusted user GS base without dereferencing GS.
 * Zero remains the disabled/default user base.
 */
#define PROS_KERNEL_SEGMENT_BASE_MIN  0x0000000000100000ULL
#define PROS_KERNEL_SEGMENT_BASE_HIGH 0xFFFF800000000000ULL
#define PROS_USER_SEGMENT_BASE_MIN   0x0000000040000000ULL
#define PROS_USER_SEGMENT_BASE_MAX   0x00007FFFFFFFFFFFULL
#define PROS_USER_SEGMENT_BASE_LIMIT 0x0000800000000000ULL

struct pros_user_segment_state {
    uint64_t fs_base;
    uint64_t gs_base;
};

static inline int pros_user_segment_base_valid(uint64_t base) {
    return base == 0u ||
           (base >= PROS_USER_SEGMENT_BASE_MIN &&
            base <= PROS_USER_SEGMENT_BASE_MAX);
}

static inline int pros_kernel_segment_base_valid(uint64_t base) {
    return (base >= PROS_KERNEL_SEGMENT_BASE_MIN &&
            base < PROS_USER_SEGMENT_BASE_MIN) ||
           base >= PROS_KERNEL_SEGMENT_BASE_HIGH;
}

static inline void pros_user_segment_state_init(
    struct pros_user_segment_state *state) {
    if (!state) return;
    state->fs_base = 0u;
    state->gs_base = 0u;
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
