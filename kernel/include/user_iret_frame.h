#ifndef PROSENJIT_USER_IRET_FRAME_H
#define PROSENJIT_USER_IRET_FRAME_H

#include <stdint.h>

/*
 * Validate the privilege-sensitive portion of a user IRETQ frame.
 * The current x86-64 address-space contract uses 48-bit lower-half user
 * addresses. This helper is deliberately pure: it never reads memory or
 * touches architectural segment-base state.
 */
static inline int pros_user_iret_frame_valid(
    uint64_t rip, uint64_t cs, uint64_t rflags,
    uint64_t user_rsp, uint64_t user_ss) {
    const uint64_t user_address_limit = 0x0000800000000000ULL;
    const uint64_t forbidden_rflags =
        (3ULL << 12) | (1ULL << 14) | (1ULL << 17);

    return rip != 0u && rip < user_address_limit &&
           cs == 0x1Bu &&
           user_rsp != 0u && user_rsp < user_address_limit &&
           user_ss == 0x23u &&
           (rflags & 0x2u) != 0u &&
           (rflags & forbidden_rflags) == 0u;
}

#endif
