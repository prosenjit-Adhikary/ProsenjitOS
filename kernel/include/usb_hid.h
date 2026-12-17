#ifndef PROSENJIT_USB_HID_H
#define PROSENJIT_USB_HID_H

#include <stdint.h>

#define PROS_USB_HID_OK 0
#define PROS_USB_HID_EINVAL -1
#define PROS_USB_HID_EFORMAT -2
#define PROS_USB_HID_ENOTFOUND -3
#define PROS_USB_HID_EUNSUPPORTED -4

/* A narrowly-scoped USB HID boot-keyboard interface candidate. */
struct pros_usb_hid_keyboard_interface {
    uint8_t interface_number;
    uint8_t alternate_setting;
    uint8_t endpoint_in;
    uint8_t endpoint_out; /* zero when the optional LED/output endpoint is absent */
    uint16_t max_packet_in;
    uint16_t max_packet_out;
    uint16_t report_descriptor_length;
    uint8_t interval;
    uint8_t configuration_value;
};

/*
 * Select exactly one HID boot-keyboard interface (class 03h/subclass 01h/
 * protocol 01h), alternate setting zero, with a valid HID report descriptor
 * declaration and one interrupt-IN endpoint carrying an eight-byte report.
 * The descriptor buffer is read-only; no device is configured or claimed.
 */
int pros_usb_hid_select_boot_keyboard(
    const uint8_t *descriptors, uint32_t descriptor_length,
    struct pros_usb_hid_keyboard_interface *out);

/* Deterministic parser regressions, safe to run before hardware enumeration. */
int pros_usb_hid_selftest(void);

#endif
