#include <stdio.h>
#include "driver_class.h"
#include "input.h"
#include "usb_hid.h"

_Static_assert(sizeof(struct pros_input_event) == 32u,
               "versioned userspace input event ABI changed");
_Static_assert(sizeof(struct pros_driver_input_event) == 8u,
               "driver-private input sample layout changed");

/* Overrun codes and corrupted controller bytes must never become key events. */
static int ps2_error_bytes_test(void)
{
    struct pros_input_event ev[4];
    uint32_t n = 0u;
    pros_input_init();
    if (pros_input_ps2_scancode(0xFFu, 1u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0xE0u, 2u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0x00u, 3u) != PROS_INPUT_OK ||
        pros_input_ps2_controller_byte(0x81u, 0x1Eu, 4u) != PROS_INPUT_EIO ||
        pros_input_ps2_controller_byte(0x41u, 0x1Eu, 5u) != PROS_INPUT_EIO ||
        pros_input_ps2_controller_byte(0x21u, 0x1Eu, 6u) != PROS_INPUT_OK ||
        pros_input_read_events(ev, 4u, &n) != PROS_INPUT_ENOENT)
        return 1;
    /* A parity error drops a pending E0 prefix. */
    if (pros_input_ps2_scancode(0xE0u, 7u) != PROS_INPUT_OK ||
        pros_input_ps2_controller_byte(0x81u, 0x00u, 8u) != PROS_INPUT_EIO ||
        pros_input_ps2_controller_byte(0x01u, 0x48u, 9u) != PROS_INPUT_OK ||
        pros_input_read_events(ev, 4u, &n) != PROS_INPUT_OK ||
        n != 1u || ev[0].value0 != 0x48)
        return 1;
    return 0;
}

int main(void)
{
    if (ps2_error_bytes_test() != 0) {
        puts("PS/2 error-byte regression FAILED");
        return 1;
    }
    if (pros_input_selftest() != PROS_INPUT_OK) {
        fputs("native input decoder/queue tests failed\n", stderr);
        return 1;
    }
    if (pros_usb_hid_selftest() != PROS_USB_HID_OK) {
        fputs("USB HID boot-report decoder tests failed\n", stderr);
        return 1;
    }
    puts("native input and USB HID decoder tests passed");
    return 0;
}
