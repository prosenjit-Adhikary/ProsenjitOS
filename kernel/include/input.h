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

struct pros_process;

void pros_input_init(void);
int pros_input_submit_key(uint16_t keycode, uint8_t pressed,
                          uint64_t timestamp);
int pros_input_ps2_scancode(uint8_t scancode, uint64_t timestamp);
int pros_input_peek_events(struct pros_input_event *events,
                           uint32_t capacity, uint32_t *count_out);
/* Hold across peek/copy/consume; never hold across a blocking operation. */
int pros_input_consumer_begin(void);
void pros_input_consumer_end(void);
int pros_input_consume_events(uint32_t count);
int pros_input_read_events(struct pros_input_event *events,
                           uint32_t capacity, uint32_t *count_out);
int pros_input_grant(struct pros_process *process, uint64_t *handle_out);
uint64_t pros_input_dropped_count(void);
int pros_input_selftest(void);

/* Optional legacy 8042/PS/2 keyboard source. */
int pros_ps2_keyboard_init(void);
void pros_ps2_keyboard_irq(void);

#endif
