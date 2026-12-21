#include <assert.h>
#include <stdint.h>
#include "gs_transition_policy.h"

int main(void) {
    const uint64_t kernel_gs = 0xFFFF900000123000ULL;
    const uint64_t user_gs_a = 0x0000123456789000ULL;

    assert(pros_gs_base_is_kernel_pointer(kernel_gs));
    assert(!pros_gs_base_is_kernel_pointer(kernel_gs + 8u));
    assert(!pros_gs_base_is_user_value(kernel_gs));
    assert(pros_gs_base_is_user_value(0));
    assert(pros_gs_base_is_user_value(PROS_GS_TRANSITION_USER_MAX));
    assert(!pros_gs_base_is_user_value(PROS_GS_TRANSITION_USER_MAX + 1u));

    /* Legacy one-register model is retained but is not an entry-path API. */
    assert(pros_gs_paranoid_nmi_action(kernel_gs, kernel_gs) ==
           PROS_GS_NMI_KEEP_KERNEL_GS);
    assert(pros_gs_paranoid_nmi_action(0, kernel_gs) ==
           PROS_GS_NMI_SWAP_TO_KERNEL_GS);
    assert(pros_gs_paranoid_nmi_action(0x0000800000000000ULL, kernel_gs) ==
           PROS_GS_NMI_INVALID);

    /* NMI after user->kernel SWAPGS: kernel pointer is active. */
    assert(pros_gs_paranoid_nmi_pair_action(
               kernel_gs, user_gs_a, kernel_gs) ==
           PROS_GS_NMI_KEEP_KERNEL_GS);

    /* NMI before user->kernel SWAPGS / after kernel->user SWAPGS:
     * kernel pointer is inactive, so the NMI must swap exactly once. */
    assert(pros_gs_paranoid_nmi_pair_action(
               user_gs_a, kernel_gs, kernel_gs) ==
           PROS_GS_NMI_SWAP_TO_KERNEL_GS);
    assert(pros_gs_paranoid_nmi_pair_action(
               0, kernel_gs, kernel_gs) ==
           PROS_GS_NMI_SWAP_TO_KERNEL_GS);
    assert(pros_gs_paranoid_nmi_pair_action(
               PROS_GS_TRANSITION_USER_MAX, kernel_gs, kernel_gs) ==
           PROS_GS_NMI_SWAP_TO_KERNEL_GS);

    /* Both slots must not look like kernel pointers or both user values. */
    assert(pros_gs_paranoid_nmi_pair_action(
               kernel_gs, 0xFFFF900000124000ULL, kernel_gs) ==
           PROS_GS_NMI_INVALID);
    assert(pros_gs_paranoid_nmi_pair_action(
               kernel_gs, kernel_gs, kernel_gs) ==
           PROS_GS_NMI_INVALID);
    assert(pros_gs_paranoid_nmi_pair_action(
               user_gs_a, 0x0000234567890000ULL, kernel_gs) ==
           PROS_GS_NMI_INVALID);

    /* Mismatched high-half and noncanonical values fail closed. */
    assert(pros_gs_paranoid_nmi_pair_action(
               0xFFFF900000124000ULL, user_gs_a, kernel_gs) ==
           PROS_GS_NMI_INVALID);
    assert(pros_gs_paranoid_nmi_pair_action(
               0x0000800000000000ULL, kernel_gs, kernel_gs) ==
           PROS_GS_NMI_INVALID);
    assert(pros_gs_paranoid_nmi_pair_action(
               user_gs_a, 0x0000800000000000ULL, kernel_gs) ==
           PROS_GS_NMI_INVALID);
    assert(pros_gs_paranoid_nmi_pair_action(
               kernel_gs, user_gs_a, 0x0000000000100000ULL) ==
           PROS_GS_NMI_INVALID);

    return 0;
}
