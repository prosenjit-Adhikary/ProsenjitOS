#include <stdio.h>
#include "usb_hid.h"

int main(void)
{
    if (pros_usb_hid_selftest() != PROS_USB_HID_OK) {
        fputs("USB HID boot-keyboard descriptor tests failed\n", stderr);
        return 1;
    }
    puts("USB HID boot-keyboard descriptor tests passed");
    return 0;
}
