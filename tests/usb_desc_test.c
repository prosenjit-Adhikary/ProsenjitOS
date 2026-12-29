#include "usb_desc.h"

#include <stdio.h>

int main(void)
{
    int rc = pros_usb_desc_selftest();
    if (rc != PROS_USB_DESC_OK) {
        fprintf(stderr, "USB MSC/HID descriptor regression failed (rc=%d)\n", rc);
        return 1;
    }
    puts("USB MSC/HID descriptor regression passed");
    return 0;
}
