#include <stdio.h>
#include "driver_class.h"
#include "input.h"

_Static_assert(sizeof(struct pros_input_event) == 32u,
               "versioned userspace input event ABI changed");
_Static_assert(sizeof(struct pros_driver_input_event) == 8u,
               "driver-private input sample layout changed");

int main(void)
{
    if (!pros_ps2_status_valid(0x01u) ||
        !pros_ps2_status_valid(0x03u) ||
        pros_ps2_status_valid(0x00u) ||
        pros_ps2_status_valid(0x21u) ||
        pros_ps2_status_valid(0x41u) ||
        pros_ps2_status_valid(0x81u) ||
        pros_ps2_status_valid(0xE1u)) {
        fputs("PS/2 controller status filtering tests failed\\n", stderr);
        return 1;
    }
    if (pros_input_selftest() != PROS_INPUT_OK) {
        fputs("native input decoder/queue tests failed\n", stderr);
        return 1;
    }
    puts("native input decoder/queue tests passed");
    return 0;
}
