#ifndef PROSENJIT_EVENT_H
#define PROSENJIT_EVENT_H

#include <stdint.h>
#include "object.h"

struct pros_process;

#define PROSENJIT_EVENT_OK 0
#define PROSENJIT_EVENT_EINVAL -1
#define PROSENJIT_EVENT_EBUSY -2

struct pros_event {
    struct pros_object object;
    uint8_t signaled;
    uint8_t manual_reset;
    uint8_t reserved[2];
    volatile uint8_t lock;
};

/* Create a process-owned typed EVENT capability. Boolean arguments are 0/1. */
int event_create_handle(struct pros_process *owner, uint8_t manual_reset,
                        uint8_t initial_state, uint64_t *handle_out);
int event_set(struct pros_event *event);
int event_reset(struct pros_event *event);
int event_state(struct pros_event *event, uint8_t *signaled_out);
/* Kernel regression for typed object creation, state transitions and teardown. */
int event_selftest(struct pros_process *owner);

#endif
