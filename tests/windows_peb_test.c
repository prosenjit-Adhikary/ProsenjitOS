#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "abi/windows_peb.h"

static int fail(const char *message)
{
    fprintf(stderr, "windows_peb_test: %s\n", message);
    return 1;
}

int main(void)
{
    struct pros_win64_peb peb;
    memset(&peb, 0xA5, sizeof(peb));
    if (pros_win_peb_validate_user_address(0x0000008000000000ULL) != 0 ||
        pros_win_peb_validate_user_address(0x0000008000000001ULL) == 0 ||
        pros_win_peb_validate_user_address(0u) == 0 ||
        pros_win_peb_validate_user_address(PROS_WIN_PEB_USER_LIMIT -
                                           PROS_WIN_PEB_PAGE_SIZE) != 0 ||
        pros_win_peb_validate_user_address(PROS_WIN_PEB_USER_LIMIT) == 0)
        return fail("PEB user-address boundary validation failed");

    if (pros_win_peb_initialize(&peb, 0x0000008000000000ULL,
                                0x0000008000010000ULL,
                                0x0000008000020000ULL,
                                0x0000008000030000ULL,
                                0x0000008000040000ULL, 4u) != 0)
        return fail("valid PEB initialization failed");
    if (peb.image_base_address != 0x0000008000010000ULL ||
        peb.ldr != 0x0000008000020000ULL ||
        peb.process_parameters != 0x0000008000030000ULL ||
        peb.process_heap != 0x0000008000040000ULL || peb.number_of_processors != 4u)
        return fail("PEB initialization fields mismatch");
    if (peb.inherited_address_space || peb.read_image_file_exec_options ||
        peb.being_debugged || peb.bit_field || peb.tls_bitmap ||
        peb.tls_bitmap_bits[0] || peb.tls_bitmap_bits[1])
        return fail("PEB reserved/default state was not zeroed");

    if (pros_win_peb_initialize(&peb, 0x0000008000000000ULL,
                                0x0000800000000000ULL, 0u, 0u, 0u, 1u) == 0 ||
        pros_win_peb_initialize(&peb, 0x0000008000000000ULL,
                                0u, 0u, 0u, 0u, 0u) == 0)
        return fail("invalid PEB initialization arguments accepted");

    puts("Windows x64 PEB ABI and initialization tests passed.");
    return 0;
}
