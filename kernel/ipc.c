#include "ipc.h"
#include "thread.h"
#include "irq_state.h"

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
        channel->waiter_count <= PROSENJIT_IPC_CAPACITY;
}

/*
 * Caller holds channel->lock. Skip stale/rejected waiters so one dead waiter
 * cannot indefinitely hide a later live receiver. A deferred wake (1) is
 * different: it remains the FIFO head until its CPL3 frame is published.
 * A successful wake (0) transfers the waiter out of the channel queue, while
 * its blocked_object pin remains owned by the receiver until receive retry.
 */
static int ipc_channel_wake_one_locked(struct pros_ipc_channel *channel)
{
    for (uint32_t i = 0u; i < channel->waiter_count; ++i) {
        int rc = thread_wake(channel->waiters[i]);
        if (rc > 0)
            return 1;
        if (rc < 0)
            continue;

        for (uint32_t j = i + 1u; j < channel->waiter_count; ++j)
            channel->waiters[j - 1u] = channel->waiters[j];
        channel->waiters[--channel->waiter_count] = 0;
        return 0;
    }
    return -1;
}

int ipc_channel_init(struct pros_ipc_channel *channel)
{
    if (!channel) return PROSENJIT_IPC_EINVAL;
    object_init(&channel->object, PROS_OBJECT_IPC);
    channel->head = channel->tail = channel->count = 0u;
    channel->waiter_count = 0u;
    for (uint32_t i = 0u; i < PROSENJIT_IPC_CAPACITY; ++i) {
        channel->messages[i].length = 0u;
        channel->waiters[i] = 0;
    }
    __atomic_clear(&channel->lock, __ATOMIC_RELEASE);
    return PROSENJIT_IPC_OK;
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
        /*
         * A stale waiter must not head-of-line block a later live receiver.
         * Deferred frame publication remains FIFO and retains the queue head.
         */
        (void)ipc_channel_wake_one_locked(channel);
        /*
         * A successfully woken receiver keeps its channel reference in
         * thread->blocked_object until receive retry or teardown.
         */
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
    atomic_store_explicit(&thread->blocked_wait_kind, PROS_THREAD_WAIT_IPC,
                          memory_order_release);
    if (thread_block(channel) != 0) {
        atomic_store_explicit(&thread->blocked_wait_kind, PROS_THREAD_WAIT_NONE,
                              memory_order_release);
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
    atomic_store_explicit(&thread->blocked_wait_kind, PROS_THREAD_WAIT_NONE,
                          memory_order_release);
    atomic_store_explicit(&thread->wait_wake_pending, 0u, memory_order_release);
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
    rc = ipc_channel_wake_one_locked(channel);
    ipc_unlock(channel, flags);
    if (rc < 0) return PROSENJIT_IPC_EINVAL;
    /*
     * rc == 1 means the FIFO head is safely deferred until syscall-frame
     * publication; rc == 0 means one live waiter was queued.
     */
    return PROSENJIT_IPC_OK;
}
