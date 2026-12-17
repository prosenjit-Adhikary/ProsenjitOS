#include <stdio.h>
#include "driver_class.h"
#include "input.h"

_Static_assert(sizeof(struct pros_input_event) == 32u,
               "versioned userspace input event ABI changed");
_Static_assert(sizeof(struct pros_driver_input_event) == 8u,
               "driver-private input sample layout changed");

int main(void)
{
    for (uint32_t status = 0u; status <= 0xFFu; ++status) {
        int expected = (status & 0x01u) != 0u &&
                       (status & 0xE0u) == 0u;
        if (pros_ps2_status_valid((uint8_t)status) != expected) {
            fputs("PS/2 controller status filtering tests failed\n", stderr);
            return 1;
        }
    }

    for (uint32_t response = 0u; response <= 0xFFu; ++response) {
        int expected = response == 0xFAu ? 1 :
                       response == 0xFEu ? 0 : -1;
        if (pros_ps2_response_status((uint8_t)response) != expected) {
            fputs("PS/2 keyboard ACK/RESEND classification tests failed\\n", stderr);
            return 1;
        }
    }
    /* Exhaustively check that only the primary keyboard port is enabled. */
    for (uint32_t config = 0u; config <= 0xFFu; ++config) {
        uint8_t actual = pros_ps2_configure_first_port((uint8_t)config);
        uint8_t expected = (uint8_t)((config | 0x61u) & (uint8_t)~0x12u);
        if (actual != expected || (actual & 0x53u) != 0x41u ||
            (actual & 0x60u) != 0x60u ||
            (actual & 0x8Cu) != ((uint8_t)config & 0x8Cu)) {
            fputs("PS/2 controller configuration tests failed\n", stderr);
            return 1;
        }
    }
    if (pros_input_selftest() != PROS_INPUT_OK) {
        fputs("native input decoder/queue tests failed\n", stderr);
        return 1;
    }
    puts("native input decoder/queue tests passed");
    return 0;
}
