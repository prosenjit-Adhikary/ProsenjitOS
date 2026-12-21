#ifndef PROSENJIT_GS_TRANSITION_POLICY_H
#define PROSENJIT_GS_TRANSITION_POLICY_H

#include <stdint.h>

/*
 * Pure policy for a future paranoid NMI entry. This header performs no MSR
 * access and does not execute SWAPGS.
 *
 * The kernel GS base must be one exact, high-half canonical per-CPU pointer.
 * User GS bases are restricted to the lower canonical half by
 * user_segment_state.h. An NMI may therefore distinguish the expected
 * kernel pointer from a user GS value even when it interrupted the narrow
 * SWAPGS transition window.
 */
#define PROS_GS_TRANSITION_KERNEL_MIN 0xFFFF800000000000ULL
#define PROS_GS_TRANSITION_USER_MAX  0x00007FFFFFFFFFFFULL

enum pros_gs_nmi_action {
    PROS_GS_NMI_INVALID = -1,
    PROS_GS_NMI_KEEP_KERNEL_GS = 0,
    PROS_GS_NMI_SWAP_TO_KERNEL_GS = 1,
};

static inline int pros_gs_base_is_kernel_pointer(uint64_t base) {
    return base >= PROS_GS_TRANSITION_KERNEL_MIN && (base & 63u) == 0u;
}

static inline int pros_gs_base_is_user_value(uint64_t base) {
    return base <= PROS_GS_TRANSITION_USER_MAX;
}

/*
 * Decide whether paranoid NMI entry must swap the active GS base.
 * - Exact expected per-CPU kernel pointer: already in kernel GS state.
 * - Lower-half canonical value (including zero): interrupted before SWAPGS
 *   or after the inverse SWAPGS; swap temporarily for the NMI handler.
 * - Any other high-half pointer or noncanonical value: fail closed.
 *
 * The caller must remember whether SWAPGS was performed and reverse only
 * that operation on NMI exit. This helper is a policy oracle for host tests,
 * not an implementation of the architectural entry/exit sequence.
 */
static inline enum pros_gs_nmi_action pros_gs_paranoid_nmi_action(
    uint64_t active_gs_base, uint64_t expected_kernel_gs_base) {
    if (!pros_gs_base_is_kernel_pointer(expected_kernel_gs_base))
        return PROS_GS_NMI_INVALID;

    if (active_gs_base == expected_kernel_gs_base)
        return PROS_GS_NMI_KEEP_KERNEL_GS;

    if (pros_gs_base_is_user_value(active_gs_base))
        return PROS_GS_NMI_SWAP_TO_KERNEL_GS;

    return PROS_GS_NMI_INVALID;
}

#endif
