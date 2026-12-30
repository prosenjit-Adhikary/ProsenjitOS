#ifndef PROSENJIT_USB_HID_H
#define PROSENJIT_USB_HID_H

#include <stdint.h>
#include "usb_desc.h"

#define PROS_USB_HID_OK 0
#define PROS_USB_HID_EINVAL -1
#define PROS_USB_HID_EUNSUPPORTED -2
#define PROS_USB_HID_EBUSY -3
#define PROS_USB_HID_EIO -4
#define PROS_USB_HID_EAGAIN -5

#define PROS_USB_HID_KEY_MAX 14u

struct pros_usb_hid_decoder {
    uint16_t previous_keycodes[PROS_USB_HID_KEY_MAX];
    uint8_t previous_key_count;
    uint8_t previous_buttons;
    uint8_t initialized;
};

/* Translate USB HID boot reports into the shared versioned input-event queue. */
int pros_usb_hid_decode_boot_keyboard(
    struct pros_usb_hid_decoder *decoder,
    const uint8_t *report, uint32_t report_length, uint64_t timestamp);
int pros_usb_hid_decode_boot_mouse(
    struct pros_usb_hid_decoder *decoder,
    const uint8_t *report, uint32_t report_length, uint64_t timestamp);
int pros_usb_hid_selftest(void);

#endif
