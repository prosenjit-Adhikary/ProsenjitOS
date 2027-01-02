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
#define PROS_INPUT_EBUSY   -6

#define PROS_INPUT_QUEUE_CAPACITY 32u

struct pros_input_batch {
    uint32_t tail;
    uint32_t count;
    uint32_t active;
};

void pros_input_init(void);
int pros_input_submit_key(uint16_t keycode, uint8_t pressed,
                          uint64_t timestamp);
int pros_input_submit_pointer(int16_t delta_x, int16_t delta_y,
                              uint8_t buttons, uint64_t timestamp);
int pros_input_submit_batch(const struct pros_input_event *events,
                            uint32_t count);
int pros_input_ps2_scancode(uint8_t scancode, uint64_t timestamp);
/* Feed one byte read from port 0x60 with the 0x64 status that announced it. */
int pros_input_ps2_controller_byte(uint8_t status, uint8_t value,
                                   uint64_t timestamp);
int pros_input_read_events(struct pros_input_event *events,
                           uint32_t capacity, uint32_t *count_out);
int pros_input_reserve_events(struct pros_input_event *events,
                              uint32_t capacity,
                              struct pros_input_batch *batch);
int pros_input_commit_events(struct pros_input_batch *batch);
void pros_input_cancel_events(struct pros_input_batch *batch);
uint64_t pros_input_dropped_count(void);
int pros_input_selftest(void);

/* Legacy 8042/PS/2 keyboard transport and native INPUT driver lifecycle. */
int pros_ps2_keyboard_init(void);
int pros_ps2_keyboard_shutdown(void);
int pros_ps2_keyboard_driver_register(void);
int pros_ps2_keyboard_driver_unregister(void);
void pros_ps2_keyboard_irq(void);

#endif
