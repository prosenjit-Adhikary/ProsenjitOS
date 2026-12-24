#ifndef PROSENJIT_USB_HID_H
#define PROSENJIT_USB_HID_H

#include <stdint.h>

#define PROS_USB_HID_OK 0
#define PROS_USB_HID_EINVAL -1
#define PROS_USB_HID_EFORMAT -2
#define PROS_USB_HID_ENOTFOUND -3
#define PROS_USB_HID_EUNSUPPORTED -4
#define PROS_USB_HID_EQUEUE -5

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


#define PROS_USB_HID_BOOT_REPORT_SIZE 8u
#define PROS_USB_HID_BOOT_KEY_MAX 6u
struct pros_usb_hid_boot_report {
    uint8_t modifiers;
    uint8_t key_count;
    uint8_t keycodes[PROS_USB_HID_BOOT_KEY_MAX];
};
/* Decode an 8-byte USB HID boot-keyboard input report. Reserved modifier
 * bits and the reserved byte must be zero. Output is cleared on every failure.
 * Usage IDs remain canonical; event/keymap translation is done by input. */
int pros_usb_hid_decode_boot_report(
    const uint8_t *report, uint32_t report_length,
    struct pros_usb_hid_boot_report *out);

/* Decode a raw 8-byte boot report and publish canonical events to input queue.
 * Returns EQUEUE if publication needs retry; malformed reports are not applied. */
int pros_usb_hid_submit_boot_report(const uint8_t *report,
                                    uint32_t report_length,
                                    uint64_t timestamp);

/* Deterministic parser regressions, safe to run before hardware enumeration. */
int pros_usb_hid_selftest(void);

#endif
