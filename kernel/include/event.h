#ifndef PROSENJIT_EVENT_H
#define PROSENJIT_EVENT_H

#include <stdint.h>
#include "object.h"

struct pros_process;
struct pros_thread;

#define PROSENJIT_EVENT_WAITERS_MAX 8u

#define PROSENJIT_EVENT_OK 0
#define PROSENJIT_EVENT_EINVAL -1
#define PROSENJIT_EVENT_EBUSY -2
#define PROSENJIT_EVENT_EAGAIN -3
#define PROSENJIT_EVENT_ETIMEDOUT -4

struct pros_event {
    struct pros_object object;
    uint8_t signaled;
    uint8_t manual_reset;
    uint8_t reserved[2];
    volatile uint8_t lock;
    struct pros_thread *waiters[PROSENJIT_EVENT_WAITERS_MAX];
    uint32_t waiter_count;
};

/* Create a process-owned typed EVENT capability. Boolean arguments are 0/1. */
int event_create_handle(struct pros_process *owner, uint8_t manual_reset,
                        uint8_t initial_state, uint64_t *handle_out);
int event_set(struct pros_event *event);
int event_reset(struct pros_event *event);
int event_state(struct pros_event *event, uint8_t *signaled_out);
/* A successful wait retains the EVENT object until wake or cancellation. */
int event_wait(struct pros_event *event, struct pros_thread *thread);
/* timeout_ms == UINT64_MAX means infinite; zero is a nonblocking poll. */
int event_wait_timeout(struct pros_event *event, struct pros_thread *thread,
                       uint64_t timeout_ms);
/* Called from the PIT tick and after a fresh USER frame is published. */
int event_timeout_waiter(struct pros_thread *waiter, uint64_t now);
int event_waiter_valid(struct pros_event *event, struct pros_thread *thread);
int event_cancel_waiter(struct pros_event *event, struct pros_thread *thread);
int event_wake_waiters(struct pros_event *event);
/* Kernel regression for typed object creation, state transitions and teardown. */
int event_selftest(struct pros_process *owner);
int event_timeout_worker_selftest(struct pros_process *owner,
                                  struct pros_thread *waiter);

#endif
