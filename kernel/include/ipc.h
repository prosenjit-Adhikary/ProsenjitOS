#ifndef PROSENJIT_IPC_H
#define PROSENJIT_IPC_H

#include <stdint.h>
#include "object.h"
struct pros_process;
struct pros_thread;

#define PROSENJIT_IPC_CAPACITY 8u
#define PROSENJIT_IPC_MESSAGE_MAX 64u

#define PROSENJIT_IPC_OK 0
#define PROSENJIT_IPC_EINVAL -1
#define PROSENJIT_IPC_EFULL -2
#define PROSENJIT_IPC_EEMPTY -3
#define PROSENJIT_IPC_EMSGSIZE -4
#define PROSENJIT_IPC_EALREADY -5
#define PROSENJIT_IPC_EBUSY -6
#define PROSENJIT_IPC_ESTALE -7
#define PROSENJIT_IPC_POOL_SLOTS 32u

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
    /* Exactly one consumer may reserve the head while validating usercopy. */
    uint64_t next_receive_token;
    uint64_t receive_token;
    uint32_t receive_reserved_length;
    volatile uint8_t lock;
};

struct pros_ipc_receive_reservation {
    uint64_t token;
    uint32_t length;
    uint8_t data[PROSENJIT_IPC_MESSAGE_MAX];
};

int ipc_channel_init(struct pros_ipc_channel *channel);
/* Allocate a pair of capability-backed directional IPC endpoints. */
int ipc_channel_create_pair(struct pros_process *owner,
                            uint64_t *send_handle_out,
                            uint64_t *receive_handle_out);
/* Transactional head receive: usercopy succeeds before commit consumes it. */
int ipc_channel_reserve_receive(struct pros_ipc_channel *channel,
                                uint32_t capacity,
                                struct pros_ipc_receive_reservation *reservation);
int ipc_channel_commit_receive(struct pros_ipc_channel *channel,
                               struct pros_ipc_receive_reservation *reservation);
void ipc_channel_cancel_receive(struct pros_ipc_channel *channel,
                                struct pros_ipc_receive_reservation *reservation);
/* Callers own a strong reference; blocked receivers retain one through retry/teardown. */
int ipc_channel_send(struct pros_ipc_channel *channel, const void *data, uint32_t length);
int ipc_channel_receive(struct pros_ipc_channel *channel, void *data, uint32_t capacity, uint32_t *length_out);
uint32_t ipc_channel_count(const struct pros_ipc_channel *channel);
uint32_t ipc_channel_capacity(const struct pros_ipc_channel *channel);
int ipc_channel_wait(struct pros_ipc_channel *channel, struct pros_thread *thread);
int ipc_channel_wake_one(struct pros_ipc_channel *channel);
int ipc_channel_cancel_waiter(struct pros_ipc_channel *channel, struct pros_thread *thread);

#endif
