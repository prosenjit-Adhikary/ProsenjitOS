#include <assert.h>
#include <stdint.h>
#include "gs_transition_policy.h"

int main(void) {
    const uint64_t kernel_gs = 0xFFFF900000123000ULL;

    assert(pros_gs_base_is_kernel_pointer(kernel_gs));
    assert(!pros_gs_base_is_kernel_pointer(kernel_gs + 8u));
    assert(!pros_gs_base_is_user_value(kernel_gs));
    assert(pros_gs_base_is_user_value(0));
    assert(pros_gs_base_is_user_value(PROS_GS_TRANSITION_USER_MAX));
    assert(!pros_gs_base_is_user_value(PROS_GS_TRANSITION_USER_MAX + 1u));

    /* NMI arrived after user->kernel SWAPGS: leave kernel GS untouched. */
    assert(pros_gs_paranoid_nmi_action(kernel_gs, kernel_gs) ==
           PROS_GS_NMI_KEEP_KERNEL_GS);

    /* NMI arrived before user->kernel SWAPGS or after kernel->user SWAPGS. */
    assert(pros_gs_paranoid_nmi_action(0, kernel_gs) ==
           PROS_GS_NMI_SWAP_TO_KERNEL_GS);
    assert(pros_gs_paranoid_nmi_action(0x0000123456789000ULL, kernel_gs) ==
           PROS_GS_NMI_SWAP_TO_KERNEL_GS);
    assert(pros_gs_paranoid_nmi_action(PROS_GS_TRANSITION_USER_MAX,
                                       kernel_gs) ==
           PROS_GS_NMI_SWAP_TO_KERNEL_GS);

    /* A different high-half pointer and noncanonical values are not guessed. */
    assert(pros_gs_paranoid_nmi_action(0xFFFF900000124000ULL, kernel_gs) ==
           PROS_GS_NMI_INVALID);
    assert(pros_gs_paranoid_nmi_action(0x0000800000000000ULL, kernel_gs) ==
           PROS_GS_NMI_INVALID);
    assert(pros_gs_paranoid_nmi_action(kernel_gs, 0x0000000000100000ULL) ==
           PROS_GS_NMI_INVALID);
    assert(pros_gs_paranoid_nmi_action(kernel_gs, 0x0000800000000000ULL) ==
           PROS_GS_NMI_INVALID);

    return 0;
}
