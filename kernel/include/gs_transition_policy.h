#ifndef PROSENJIT_GS_TRANSITION_POLICY_H
#define PROSENJIT_GS_TRANSITION_POLICY_H

#include <stdint.h>

/*
 * Pure policy for a future paranoid NMI entry. This header performs no MSR
 * access and does not execute SWAPGS.
 *
 * FUTURE CONTRACT ONLY: the kernel GS base must be one exact, high-half
 * canonical per-CPU pointer, and the architectural user GS base must be
 * restricted to the lower canonical half on every path. user_segment_state.h
 * validates stored values only; it does not currently program or constrain
 * the live GS register. The kernel must also disable/unconditionally control
 * user FSGSBASE writes before this classifier can be trusted. Until those
 * hardware and entry-path invariants are implemented and tested, this helper
 * is only a host-side policy oracle, not a safe NMI ownership detector.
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
