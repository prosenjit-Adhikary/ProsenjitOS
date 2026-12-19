#ifndef PROSENJIT_INPUT_H
#define PROSENJIT_INPUT_H

#include <stdint.h>
#include "abi/input.h"

#define PROS_INPUT_OK       0
#define PROS_INPUT_EINVAL  -1
#define PROS_INPUT_ENOSPC  -2
#define PROS_INPUT_ENOENT  -3
#define PROS_INPUT_ENOTSUP -4
#define PROS_INPUT_EIO     -5
#define PROS_INPUT_EPERM   -6
#define PROS_INPUT_EBUSY   -7

#define PROS_INPUT_QUEUE_CAPACITY 32u
#define PROS_INPUT_USB_HID_KEY_MAX 6u

/*
 * Stateful US-QWERTY translation of canonical Set-1 physical key identifiers.
 * The state belongs to the input consumer, not the shared kernel event queue.
 * Output is ASCII/ASCII control only; zero means no character was generated.
 */
struct pros_input_keymap_state {
    uint8_t left_shift;
    uint8_t right_shift;
    uint8_t left_ctrl;
    uint8_t right_ctrl;
    uint8_t left_alt;
    uint8_t right_alt;
    uint8_t caps_lock;
    uint8_t caps_down;
};
struct pros_input_text_consumer {
    struct pros_input_keymap_state keymap;
};
void pros_input_text_consumer_reset(struct pros_input_text_consumer *consumer);
/*
 * Consume the shared event stream and return translated US-ASCII codepoints.
 * The native input queue has one consumer; this API is intended for the
 * single trusted text-input service, not concurrent independent readers.
 */
int pros_input_read_text(struct pros_input_text_consumer *consumer,
                         uint32_t *codepoints, uint32_t capacity,
                         uint32_t *count_out);
void pros_input_keymap_us_reset(struct pros_input_keymap_state *state);
int pros_input_keymap_us_translate(struct pros_input_keymap_state *state,
                                   uint16_t keycode, uint8_t pressed,
                                   uint32_t *codepoint);

void pros_input_init(void);
int pros_input_submit_key(uint16_t keycode, uint8_t pressed,
                          uint64_t timestamp);
int pros_ps2_status_valid(uint8_t status);
int pros_ps2_response_status(uint8_t response);
uint8_t pros_ps2_configure_first_port(uint8_t config);
int pros_input_ps2_scancode(uint8_t scancode, uint64_t timestamp);
/* Translate a USB HID boot-keyboard report into canonical input key events. */
int pros_input_usb_hid_report(uint8_t modifiers, const uint8_t *usages,
                              uint8_t usage_count, uint64_t timestamp);
/* Synthesize releases for all keys held by the USB keyboard before detach. */
int pros_input_usb_hid_release_all(uint64_t timestamp);
/* Transactional single-consumer read: begin pins queue slots until commit/abort. */
int pros_input_read_begin(struct pros_input_event *events,
                          uint32_t capacity, uint32_t *count_out);
int pros_input_read_commit(uint32_t count);
void pros_input_read_abort(void);
int pros_input_read_events(struct pros_input_event *events,
                           uint32_t capacity, uint32_t *count_out);
uint64_t pros_input_dropped_count(void);
int pros_input_selftest(void);
/* Register the shared native input event stream with the device/permission model. */
int pros_input_register_device(uint32_t *device_id_out);
/* Check the broker's READ grant before exposing the shared input stream. */
int pros_input_check_read_access(uint64_t process_id);

/* Optional legacy 8042/PS/2 keyboard source. */
int pros_ps2_keyboard_init(void);
void pros_ps2_keyboard_irq(void);

#endif
