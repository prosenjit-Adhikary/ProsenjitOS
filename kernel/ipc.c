#include "ipc.h"
#include "thread.h"
#include "irq_state.h"
#include "process.h"
#include "ticket_lock.h"
#include "../include/abi/capability.h"
#include <stddef.h>

static uint64_t ipc_lock(struct pros_ipc_channel *channel)
{
    uint64_t flags = pros_irq_save_disable();
    while (__atomic_test_and_set(&channel->lock, __ATOMIC_ACQUIRE))
        __asm__ volatile ("pause");
    return flags;
}

static void ipc_unlock(struct pros_ipc_channel *channel, uint64_t flags)
{
    __atomic_clear(&channel->lock, __ATOMIC_RELEASE);
    pros_irq_restore(flags);
}

struct ipc_channel_pool_slot {
    uint8_t in_use;
    uint8_t reserved[7];
    struct pros_ipc_channel channel;
};

static struct ipc_channel_pool_slot ipc_channel_pool[PROSENJIT_IPC_POOL_SLOTS];
static struct pros_ticket_lock ipc_channel_pool_lock =
    PROS_TICKET_LOCK_INITIALIZER;

static void ipc_channel_pool_destroy(struct pros_object *object)
{
    struct pros_ipc_channel *channel =
        (struct pros_ipc_channel *)((uint8_t *)object -
            offsetof(struct pros_ipc_channel, object));
    struct ipc_channel_pool_slot *slot = 0;
    for (uint32_t i = 0u; i < PROSENJIT_IPC_POOL_SLOTS; ++i) {
        if (&ipc_channel_pool[i].channel == channel) {
            slot = &ipc_channel_pool[i];
            break;
        }
    }
    if (!slot)
        return;

    uint64_t flags = pros_ticket_lock_acquire(&ipc_channel_pool_lock);
    if (slot->in_use) {
        /* Erase queued control payloads before returning the slot to the pool. */
        for (uint32_t i = 0u; i < PROSENJIT_IPC_CAPACITY; ++i) {
            slot->channel.messages[i].length = 0u;
            for (uint32_t j = 0u; j < PROSENJIT_IPC_MESSAGE_MAX; ++j)
                slot->channel.messages[i].data[j] = 0u;
            slot->channel.waiters[i] = 0;
        }
        slot->channel.head = 0u;
        slot->channel.tail = 0u;
        slot->channel.count = 0u;
        slot->channel.waiter_count = 0u;
        slot->channel.receive_token = 0u;
        slot->channel.receive_reserved_length = 0u;
        slot->in_use = 0u;
    }
    pros_ticket_lock_release(&ipc_channel_pool_lock, flags);
}

static int ipc_channel_initialize(
    struct pros_ipc_channel *channel,
    pros_object_destroy_fn destroy)
{
    if (!channel)
        return PROSENJIT_IPC_EINVAL;
    object_init_with_destructor(&channel->object, PROS_OBJECT_IPC, destroy);
    channel->head = channel->tail = channel->count = 0u;
    channel->waiter_count = 0u;
    channel->next_receive_token = 1u;
    channel->receive_token = 0u;
    channel->receive_reserved_length = 0u;
    for (uint32_t i = 0u; i < PROSENJIT_IPC_CAPACITY; ++i) {
        channel->messages[i].length = 0u;
        for (uint32_t j = 0u; j < PROSENJIT_IPC_MESSAGE_MAX; ++j)
            channel->messages[i].data[j] = 0u;
        channel->waiters[i] = 0;
    }
    __atomic_clear(&channel->lock, __ATOMIC_RELEASE);
    return PROSENJIT_IPC_OK;
}

static struct pros_ipc_channel *ipc_channel_pool_allocate(void)
{
    struct pros_ipc_channel *channel = 0;
    uint64_t flags = pros_ticket_lock_acquire(&ipc_channel_pool_lock);
    for (uint32_t i = 0u; i < PROSENJIT_IPC_POOL_SLOTS; ++i) {
        if (!ipc_channel_pool[i].in_use) {
            ipc_channel_pool[i].in_use = 1u;
            channel = &ipc_channel_pool[i].channel;
            break;
        }
    }
    pros_ticket_lock_release(&ipc_channel_pool_lock, flags);
    if (!channel)
        return 0;
    if (ipc_channel_initialize(channel, ipc_channel_pool_destroy) !=
        PROSENJIT_IPC_OK) {
        flags = pros_ticket_lock_acquire(&ipc_channel_pool_lock);
        for (uint32_t i = 0u; i < PROSENJIT_IPC_POOL_SLOTS; ++i)
            if (&ipc_channel_pool[i].channel == channel)
                ipc_channel_pool[i].in_use = 0u;
        pros_ticket_lock_release(&ipc_channel_pool_lock, flags);
        return 0;
    }
    return channel;
}

int ipc_channel_create_pair(struct pros_process *owner,
                            uint64_t *send_handle_out,
                            uint64_t *receive_handle_out)
{
    const uint64_t rights = PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE |
                            PROSENJIT_CAP_DUPLICATE | PROSENJIT_CAP_TRANSFER;
    struct pros_ipc_channel *send_channel;
    struct pros_ipc_channel *receive_channel;
    uint64_t send_handle = PROSENJIT_HANDLE_INVALID;
    uint64_t receive_handle = PROSENJIT_HANDLE_INVALID;

    if (send_handle_out)
        *send_handle_out = PROSENJIT_HANDLE_INVALID;
    if (receive_handle_out)
        *receive_handle_out = PROSENJIT_HANDLE_INVALID;
    if (!owner || !send_handle_out || !receive_handle_out)
        return PROSENJIT_IPC_EINVAL;

    send_channel = ipc_channel_pool_allocate();
    if (!send_channel)
        return PROSENJIT_IPC_EFULL;
    receive_channel = ipc_channel_pool_allocate();
    if (!receive_channel) {
        (void)object_release(&send_channel->object);
        return PROSENJIT_IPC_EFULL;
    }

    /* Each handle owns a strong object pin; drop the allocator's initial pin. */
    if (process_grant_handle(owner, &send_channel->object, rights,
                             &send_handle) != 0 ||
        process_grant_handle(owner, &receive_channel->object, rights,
                             &receive_handle) != 0) {
        if (send_handle != PROSENJIT_HANDLE_INVALID)
            (void)process_close_handle(owner, send_handle);
        if (receive_handle != PROSENJIT_HANDLE_INVALID)
            (void)process_close_handle(owner, receive_handle);
        (void)object_release(&send_channel->object);
        (void)object_release(&receive_channel->object);
        return PROSENJIT_IPC_EFULL;
    }

    if (object_release(&send_channel->object) != 0 ||
        object_release(&receive_channel->object) != 0) {
        (void)process_close_handle(owner, send_handle);
        (void)process_close_handle(owner, receive_handle);
        return PROSENJIT_IPC_EINVAL;
    }
    *send_handle_out = send_handle;
    *receive_handle_out = receive_handle;
    return PROSENJIT_IPC_OK;
}

static int ipc_channel_valid(const struct pros_ipc_channel *channel)
{
    return channel &&
        __atomic_load_n(&channel->object.type, __ATOMIC_ACQUIRE) == PROS_OBJECT_IPC &&
        __atomic_load_n(&channel->object.refcount, __ATOMIC_ACQUIRE) != 0u;
}

/* Caller holds channel->lock. */
static int ipc_channel_state_valid_locked(const struct pros_ipc_channel *channel)
{
    return channel->head < PROSENJIT_IPC_CAPACITY &&
        channel->tail < PROSENJIT_IPC_CAPACITY &&
        channel->count <= PROSENJIT_IPC_CAPACITY &&
        channel->waiter_count <= PROSENJIT_IPC_CAPACITY &&
        ((channel->receive_token == 0u &&
          channel->receive_reserved_length == 0u) ||
         (channel->receive_token != 0u && channel->count != 0u &&
          channel->receive_reserved_length <=
              PROSENJIT_IPC_MESSAGE_MAX &&
          channel->messages[channel->head].length ==
              channel->receive_reserved_length));
}

int ipc_channel_init(struct pros_ipc_channel *channel)
{
    return ipc_channel_initialize(channel, 0);
}

int ipc_channel_reserve_receive(
    struct pros_ipc_channel *channel,
    uint32_t capacity,
    struct pros_ipc_receive_reservation *reservation)
{
    struct pros_thread *current;
    int release_waiter_pin = 0;
    int rc = PROSENJIT_IPC_OK;

    if (reservation)
        *reservation = (struct pros_ipc_receive_reservation){0};
    if (!ipc_channel_valid(channel) || !reservation || capacity == 0u ||
        capacity > PROSENJIT_IPC_MESSAGE_MAX)
        return PROSENJIT_IPC_EINVAL;

    current = thread_current();
    uint64_t flags = ipc_lock(channel);
    if (!ipc_channel_state_valid_locked(channel)) {
        rc = PROSENJIT_IPC_EINVAL;
    } else if (channel->receive_token != 0u) {
        rc = PROSENJIT_IPC_EBUSY;
    } else if (channel->count == 0u) {
        rc = PROSENJIT_IPC_EEMPTY;
    } else {
        struct pros_ipc_message *message = &channel->messages[channel->head];
        if (message->length > capacity) {
            rc = PROSENJIT_IPC_EMSGSIZE;
        } else if (channel->next_receive_token == 0u ||
                   channel->next_receive_token == UINT64_MAX) {
            rc = PROSENJIT_IPC_EBUSY;
        } else {
            uint64_t token = channel->next_receive_token++;
            channel->receive_token = token;
            channel->receive_reserved_length = message->length;
            reservation->token = token;
            reservation->length = message->length;
            for (uint32_t i = 0u; i < message->length; ++i)
                reservation->data[i] = message->data[i];
        }
    }

    /*
     * A woken receiver retires its independent waiter pin only after this
     * attempt has safely touched the channel. Even EEMPTY/EMSGSIZE is final
     * for that wakeup; the caller may issue a fresh blocking receive later.
     */
    if (current &&
        __atomic_load_n(&current->blocked_object, __ATOMIC_ACQUIRE) ==
            &channel->object) {
        __atomic_store_n(&current->blocked_object, 0, __ATOMIC_RELEASE);
        release_waiter_pin = 1;
    }
    ipc_unlock(channel, flags);
    if (release_waiter_pin && object_release(&channel->object) != 0)
        return PROSENJIT_IPC_EINVAL;
    return rc;
}

int ipc_channel_commit_receive(
    struct pros_ipc_channel *channel,
    struct pros_ipc_receive_reservation *reservation)
{
    int rc = PROSENJIT_IPC_ESTALE;
    if (!ipc_channel_valid(channel) || !reservation ||
        reservation->token == 0u)
        return PROSENJIT_IPC_EINVAL;
    uint64_t flags = ipc_lock(channel);
    if (ipc_channel_state_valid_locked(channel) &&
        channel->receive_token == reservation->token &&
        channel->count != 0u &&
        channel->receive_reserved_length == reservation->length &&
        channel->messages[channel->head].length == reservation->length) {
        struct pros_ipc_message *message = &channel->messages[channel->head];
        for (uint32_t i = 0u; i < message->length; ++i) {
            message->data[i] = 0u;
            reservation->data[i] = 0u;
        }
        message->length = 0u;
        channel->head = (channel->head + 1u) % PROSENJIT_IPC_CAPACITY;
        --channel->count;
        channel->receive_token = 0u;
        channel->receive_reserved_length = 0u;
        reservation->token = 0u;
        reservation->length = 0u;
        rc = PROSENJIT_IPC_OK;
    }
    ipc_unlock(channel, flags);
    return rc;
}

void ipc_channel_cancel_receive(
    struct pros_ipc_channel *channel,
    struct pros_ipc_receive_reservation *reservation)
{
    if (!channel || !reservation || reservation->token == 0u ||
        !ipc_channel_valid(channel))
        return;
    uint64_t flags = ipc_lock(channel);
    if (channel->receive_token == reservation->token) {
        channel->receive_token = 0u;
        channel->receive_reserved_length = 0u;
    }
    ipc_unlock(channel, flags);
    for (uint32_t i = 0u; i < reservation->length &&
         i < PROSENJIT_IPC_MESSAGE_MAX; ++i)
        reservation->data[i] = 0u;
    reservation->token = 0u;
    reservation->length = 0u;
}

int ipc_channel_send(struct pros_ipc_channel *channel,
                     const void *data, uint32_t length)
{
    if (!ipc_channel_valid(channel)) return PROSENJIT_IPC_EINVAL;
    if (length > PROSENJIT_IPC_MESSAGE_MAX) return PROSENJIT_IPC_EMSGSIZE;
    if (length && !data) return PROSENJIT_IPC_EINVAL;
    uint64_t flags = ipc_lock(channel);
    if (!ipc_channel_state_valid_locked(channel)) {
        ipc_unlock(channel, flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->count == PROSENJIT_IPC_CAPACITY) {
        ipc_unlock(channel, flags);
        return PROSENJIT_IPC_EFULL;
    }
    struct pros_ipc_message *message = &channel->messages[channel->tail];
    message->length = length;
    for (uint32_t i = 0u; i < length; ++i)
        message->data[i] = ((const uint8_t *)data)[i];
    channel->tail = (channel->tail + 1u) % PROSENJIT_IPC_CAPACITY;
    ++channel->count;
    if (channel->waiter_count) {
        struct pros_thread *waiter = channel->waiters[0];
        if (thread_wake(waiter) == 0) {
            for (uint32_t i = 1u; i < channel->waiter_count; ++i)
                channel->waiters[i - 1u] = channel->waiters[i];
            channel->waiters[--channel->waiter_count] = 0;
            /*
             * Keep the waiter's channel reference in thread->blocked_object.
             * The receiver releases it only after the resumed receive retry,
             * or teardown cancels it if the process exits first.
             */
        }
    }
    ipc_unlock(channel, flags);
    return PROSENJIT_IPC_OK;
}

int ipc_channel_receive(struct pros_ipc_channel *channel,
                        void *data, uint32_t capacity, uint32_t *length_out)
{
    struct pros_thread *current;
    int release_waiter_pin = 0;
    int rc = PROSENJIT_IPC_OK;
    if (!ipc_channel_valid(channel) || !length_out)
        return PROSENJIT_IPC_EINVAL;
    current = thread_current();
    uint64_t flags = ipc_lock(channel);
    if (!ipc_channel_state_valid_locked(channel)) {
        ipc_unlock(channel, flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (!channel->count) {
        rc = PROSENJIT_IPC_EEMPTY;
    } else {
        struct pros_ipc_message *message = &channel->messages[channel->head];
        if (message->length > capacity) {
            rc = PROSENJIT_IPC_EMSGSIZE;
        } else if (message->length && !data) {
            rc = PROSENJIT_IPC_EINVAL;
        } else {
            for (uint32_t i = 0u; i < message->length; ++i)
                ((uint8_t *)data)[i] = message->data[i];
            *length_out = message->length;
            message->length = 0u;
            channel->head = (channel->head + 1u) % PROSENJIT_IPC_CAPACITY;
            --channel->count;
        }
    }

    /*
     * A woken receiver can be descheduled before retrying this operation.
     * Retire its waiter pin only now, after it has safely touched the channel;
     * release it on every terminal receive result (including EEMPTY/EMSGSIZE).
     */
    if (current &&
        __atomic_load_n(&current->blocked_object, __ATOMIC_ACQUIRE) ==
            &channel->object) {
        __atomic_store_n(&current->blocked_object, 0, __ATOMIC_RELEASE);
        release_waiter_pin = 1;
    }
    ipc_unlock(channel, flags);
    if (release_waiter_pin && object_release(&channel->object) != 0)
        return PROSENJIT_IPC_EINVAL;
    return rc;
}

uint32_t ipc_channel_count(const struct pros_ipc_channel *channel)
{
    uint32_t count;
    if (!ipc_channel_valid(channel)) return 0u;
    uint64_t flags = ipc_lock((struct pros_ipc_channel *)channel);
    count = ipc_channel_state_valid_locked(channel) ? channel->count : 0u;
    ipc_unlock((struct pros_ipc_channel *)channel, flags);
    return count;
}

uint32_t ipc_channel_capacity(const struct pros_ipc_channel *channel)
{
    return channel ? PROSENJIT_IPC_CAPACITY : 0u;
}

int ipc_channel_wait(struct pros_ipc_channel *channel, struct pros_thread *thread)
{
    if (!ipc_channel_valid(channel) || !thread || thread_current() != thread)
        return PROSENJIT_IPC_EINVAL;
    uint64_t flags = ipc_lock(channel);
    if (!ipc_channel_state_valid_locked(channel)) {
        ipc_unlock(channel, flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->count) {
        ipc_unlock(channel, flags);
        return PROSENJIT_IPC_EALREADY;
    }
    if (channel->waiter_count >= PROSENJIT_IPC_CAPACITY) {
        ipc_unlock(channel, flags);
        return PROSENJIT_IPC_EINVAL;
    }
    for (uint32_t i = 0u; i < channel->waiter_count; ++i) {
        if (channel->waiters[i] == thread) {
            ipc_unlock(channel, flags);
            return PROSENJIT_IPC_EINVAL;
        }
    }
    if (thread->wait_channel ||
        __atomic_load_n(&thread->blocked_object, __ATOMIC_ACQUIRE) != 0) {
        ipc_unlock(channel, flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (object_retain(&channel->object) != 0) {
        ipc_unlock(channel, flags);
        return PROSENJIT_IPC_EINVAL;
    }
    __atomic_store_n(&thread->blocked_object, &channel->object,
                     __ATOMIC_RELEASE);
    if (thread_block(channel) != 0) {
        __atomic_store_n(&thread->blocked_object, 0, __ATOMIC_RELEASE);
        ipc_unlock(channel, flags);
        (void)object_release(&channel->object);
        return PROSENJIT_IPC_EINVAL;
    }
    channel->waiters[channel->waiter_count++] = thread;
    ipc_unlock(channel, flags);
    return PROSENJIT_IPC_OK;
}

int ipc_channel_cancel_waiter(struct pros_ipc_channel *channel,
                              struct pros_thread *thread)
{
    int removed = 0;
    int release_waiter_pin = 0;
    if (!ipc_channel_valid(channel) || !thread) return PROSENJIT_IPC_EINVAL;
    uint64_t flags = ipc_lock(channel);
    if (!ipc_channel_state_valid_locked(channel)) {
        ipc_unlock(channel, flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (__atomic_load_n(&thread->blocked_object, __ATOMIC_ACQUIRE) !=
        &channel->object) {
        ipc_unlock(channel, flags);
        return PROSENJIT_IPC_EEMPTY;
    }
    for (uint32_t i = 0u; i < channel->waiter_count; ++i) {
        if (channel->waiters[i] != thread) continue;
        for (uint32_t j = i + 1u; j < channel->waiter_count; ++j)
            channel->waiters[j - 1u] = channel->waiters[j];
        channel->waiters[--channel->waiter_count] = 0;
        removed = 1;
        break;
    }

    /*
     * Cancellation also handles a receiver already removed from the queue
     * by a successful wake: its pin remains until receive retry or teardown.
     */
    __atomic_store_n(&thread->blocked_object, 0, __ATOMIC_RELEASE);
    release_waiter_pin = 1;
    ipc_unlock(channel, flags);
    if (!removed && !release_waiter_pin) return PROSENJIT_IPC_EEMPTY;
    return object_release(&channel->object) == 0
        ? PROSENJIT_IPC_OK : PROSENJIT_IPC_EINVAL;
}

int ipc_channel_wake_one(struct pros_ipc_channel *channel)
{
    int rc;
    if (!ipc_channel_valid(channel)) return PROSENJIT_IPC_EINVAL;
    uint64_t flags = ipc_lock(channel);
    if (!ipc_channel_state_valid_locked(channel)) {
        ipc_unlock(channel, flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (!channel->waiter_count || !channel->count) {
        ipc_unlock(channel, flags);
        return PROSENJIT_IPC_EEMPTY;
    }
    rc = thread_wake(channel->waiters[0]);
    if (rc == 0) {
        for (uint32_t i = 1u; i < channel->waiter_count; ++i)
            channel->waiters[i - 1u] = channel->waiters[i];
        channel->waiters[--channel->waiter_count] = 0;
    }
    ipc_unlock(channel, flags);
    if (rc != 0) return PROSENJIT_IPC_EINVAL;
    /* The receiver owns the waiter pin until its receive retry completes. */
    return PROSENJIT_IPC_OK;
}
