#ifndef PROSENJIT_IPC_H
#define PROSENJIT_IPC_H

#include <stdint.h>
#include "object.h"
struct pros_thread;
struct pros_process;

#define PROSENJIT_IPC_CAPACITY 8u
#define PROSENJIT_IPC_MESSAGE_MAX 64u

#define PROSENJIT_IPC_OK 0
#define PROSENJIT_IPC_EINVAL -1
#define PROSENJIT_IPC_EFULL -2
#define PROSENJIT_IPC_EEMPTY -3
#define PROSENJIT_IPC_EMSGSIZE -4
#define PROSENJIT_IPC_EALREADY -5
#define PROSENJIT_IPC_EBUSY -6
#define PROSENJIT_IPC_ETIMEOUT -7

struct pros_ipc_message {
    uint32_t length;
    uint8_t data[PROSENJIT_IPC_MESSAGE_MAX];
};

struct pros_ipc_channel {
    struct pros_object object;
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    struct pros_ipc_message messages[PROSENJIT_IPC_CAPACITY];
    struct pros_thread *waiters[PROSENJIT_IPC_CAPACITY];
    uint32_t waiter_count;
    uint64_t receive_reservation_generation;
    uint64_t receive_reservation_token;
    uint32_t receive_reserved;
    /* Non-NULL only for a CPL3 transaction owned by a process thread. */
    struct pros_thread *receive_reservation_owner;
    volatile uint8_t lock;
};

int ipc_channel_init(struct pros_ipc_channel *channel);
/* Create a kernel-owned channel and grant its owner a READ|WRITE capability. */
int ipc_channel_create_handle(struct pros_process *owner, uint64_t *handle_out);
/* Kernel test-only count of allocated capability-owned channel slots (UP fixture). */
uint32_t ipc_owned_channel_slots_in_use(void);
/*
 * Owner must first quiesce all raw-pointer callers. Success means the channel
 * has no queued messages, waiters or handle refs and its storage may be freed.
 */
/* Irreversibly revokes the channel, wakes waiters and discards queued data. */
int ipc_channel_revoke(struct pros_ipc_channel *channel);
int ipc_channel_destroy(struct pros_ipc_channel *channel);
int ipc_channel_selftest(void);
int ipc_channel_send(struct pros_ipc_channel *channel, const void *data, uint32_t length);
int ipc_channel_receive(struct pros_ipc_channel *channel, void *data, uint32_t capacity, uint32_t *length_out);
/* Reserve the head message until commit/cancel; token remains kernel-private. */
int ipc_channel_receive_reserve(struct pros_ipc_channel *channel, void *data,
                                uint32_t capacity, uint32_t *length_out,
                                uint64_t *token_out);
int ipc_channel_receive_commit(struct pros_ipc_channel *channel,
                               uint64_t token);
int ipc_channel_receive_cancel(struct pros_ipc_channel *channel,
                               uint64_t token);
/*
 * CPL3 receive transactions transfer the caller's acquired channel reference
 * to their owning thread (no extra reference is taken here). The syscall must
 * store user-page pins in the thread record before copyout. The reservation,
 * reference and pins remain owned until commit/cancel or process termination.
 */
int ipc_channel_receive_reserve_for_thread(
    struct pros_ipc_channel *channel, struct pros_thread *thread,
    void *data, uint32_t capacity, uint32_t *length_out,
    uint64_t *token_out);
/* Returns 1 only for an exact live owner/token match; otherwise returns 0. */
int ipc_channel_receive_reservation_valid_for_thread(
    struct pros_thread *thread);
int ipc_channel_receive_commit_for_thread(struct pros_thread *thread);
int ipc_channel_receive_cancel_for_thread(struct pros_thread *thread);
uint32_t ipc_channel_count(struct pros_ipc_channel *channel);
uint32_t ipc_channel_capacity(const struct pros_ipc_channel *channel);
/* A successful wait owns one channel object reference until wake/cancel/revoke. */
int ipc_channel_wait(struct pros_ipc_channel *channel, struct pros_thread *thread);
/* timeout_ms == UINT64_MAX means infinite; zero is a nonblocking wait. */
int ipc_channel_wait_timeout(struct pros_ipc_channel *channel,
                             struct pros_thread *thread, uint64_t timeout_ms);
/* Re-register a timed receive using its original absolute deadline. */
int ipc_channel_wait_until(struct pros_ipc_channel *channel,
                           struct pros_thread *thread, uint64_t deadline_tick);
/* Called by the PIT tick and after a fresh USER frame is published. */
int ipc_timeout_waiter(struct pros_thread *waiter, uint64_t now);
int ipc_timeout_worker_selftest(struct pros_thread *waiter);
int ipc_channel_wake_one(struct pros_ipc_channel *channel);
int ipc_channel_waiter_valid(struct pros_ipc_channel *channel,
                              struct pros_thread *thread);
int ipc_channel_cancel_waiter(struct pros_ipc_channel *channel, struct pros_thread *thread);

#endif
