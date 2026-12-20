#include "ipc.h"
#include "thread.h"
#include "irq_state.h"

/*
 * Prevent the local timer interrupt from scheduling another thread while
 * this CPU owns the channel lock.  The atomic flag still serializes access
 * between CPUs; restoring only IF preserves callers that entered with IRQs
 * already disabled.
 */
static uint64_t ipc_lock(struct pros_ipc_channel *channel) {
    uint64_t irq_flags = pros_irq_save_disable();
    while (__atomic_test_and_set(&channel->lock, __ATOMIC_ACQUIRE))
        __asm__ volatile ("pause");
    return irq_flags;
}

static void ipc_unlock(struct pros_ipc_channel *channel, uint64_t irq_flags) {
    __atomic_clear(&channel->lock, __ATOMIC_RELEASE);
    pros_irq_restore(irq_flags);
}

/* The waiter slot owns both a thread reference and a channel reference. */
static void ipc_release_waiter(struct pros_thread *thread) {
    if (!thread) return;
    struct pros_object *object =
        __atomic_exchange_n(&thread->blocked_object, 0, __ATOMIC_ACQ_REL);
    if (object) (void)object_release(object);
    (void)thread_reference_put(thread);
}

static int ipc_channel_valid(const struct pros_ipc_channel *channel) {
    /*
     * This is only a lifetime/type precheck. Ring and waiter fields are
     * mutable and must never be inspected until ipc_lock() is held.
     */
    return channel &&
           __atomic_load_n(&channel->object.type, __ATOMIC_ACQUIRE) ==
               PROS_OBJECT_IPC &&
           __atomic_load_n(&channel->object.refcount, __ATOMIC_ACQUIRE) != 0;
}

static int ipc_channel_state_valid_locked(
    const struct pros_ipc_channel *channel) {
    return channel->head < PROSENJIT_IPC_CAPACITY &&
           channel->tail < PROSENJIT_IPC_CAPACITY &&
           channel->count <= PROSENJIT_IPC_CAPACITY &&
           channel->waiter_count <= PROSENJIT_IPC_CAPACITY;
}

int ipc_channel_init(struct pros_ipc_channel *channel) {
    if (!channel) return PROSENJIT_IPC_EINVAL;
    object_init(&channel->object, PROS_OBJECT_IPC);
    channel->head = 0;
    channel->tail = 0;
    channel->count = 0;
    for (uint32_t i = 0; i < PROSENJIT_IPC_CAPACITY; ++i) {
        channel->messages[i].length = 0;
        channel->waiters[i] = 0;
    }
    channel->waiter_count = 0;
    channel->lock = 0;
    return PROSENJIT_IPC_OK;
}

int ipc_channel_send(struct pros_ipc_channel *channel,
                     const void *data, uint32_t length) {
    if (!ipc_channel_valid(channel)) return PROSENJIT_IPC_EINVAL;
    if (length > PROSENJIT_IPC_MESSAGE_MAX) return PROSENJIT_IPC_EMSGSIZE;
    if (length != 0 && !data) return PROSENJIT_IPC_EINVAL;

    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_state_valid_locked(channel)) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    struct pros_thread *released_waiter = 0;
    if (channel->count == PROSENJIT_IPC_CAPACITY) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EFULL;
    }

    struct pros_ipc_message *message = &channel->messages[channel->tail];
    message->length = length;
    for (uint32_t i = 0; i < length; ++i)
        message->data[i] = ((const uint8_t *)data)[i];

    channel->tail = (channel->tail + 1u) % PROSENJIT_IPC_CAPACITY;
    ++channel->count;

    /*
     * Wake while holding the channel lock so publishing the message and
     * removing a receiver waiter are one atomic state transition.  The
     * wake path does not touch IPC state, so it is safe to run here.
     */
    if (channel->waiter_count != 0) {
        struct pros_thread *thread = channel->waiters[0];
        if (thread_wake(thread) == 0) {
            for (uint32_t i = 1; i < channel->waiter_count; ++i)
                channel->waiters[i - 1] = channel->waiters[i];
            --channel->waiter_count;
            channel->waiters[channel->waiter_count] = 0;
            released_waiter = thread;
        }
    }
    ipc_unlock(channel, irq_flags);
    if (released_waiter)
        ipc_release_waiter(released_waiter);
    return PROSENJIT_IPC_OK;
}

int ipc_channel_receive(struct pros_ipc_channel *channel,
                        void *data, uint32_t capacity,
                        uint32_t *length_out) {
    if (!ipc_channel_valid(channel) || !length_out)
        return PROSENJIT_IPC_EINVAL;

    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_state_valid_locked(channel)) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->count == 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EEMPTY;
    }

    struct pros_ipc_message *message = &channel->messages[channel->head];
    if (message->length > capacity) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EMSGSIZE;
    }
    if (message->length != 0 && !data) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }

    for (uint32_t i = 0; i < message->length; ++i)
        ((uint8_t *)data)[i] = message->data[i];

    *length_out = message->length;
    message->length = 0;
    channel->head = (channel->head + 1u) % PROSENJIT_IPC_CAPACITY;
    --channel->count;
    ipc_unlock(channel, irq_flags);
    return PROSENJIT_IPC_OK;
}

uint32_t ipc_channel_count(const struct pros_ipc_channel *channel) {
    if (!ipc_channel_valid(channel)) return 0;
    struct pros_ipc_channel *mutable_channel =
        (struct pros_ipc_channel *)channel;
    uint64_t irq_flags = ipc_lock(mutable_channel);
    uint32_t count = ipc_channel_state_valid_locked(channel)
        ? channel->count : 0u;
    ipc_unlock(mutable_channel, irq_flags);
    return count;
}

uint32_t ipc_channel_capacity(const struct pros_ipc_channel *channel) {
    return channel ? PROSENJIT_IPC_CAPACITY : 0;
}

int ipc_channel_wait(struct pros_ipc_channel *channel, struct pros_thread *thread) {
    if (!ipc_channel_valid(channel) || !thread || thread_current() != thread)
        return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_state_valid_locked(channel)) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    /*
     * A queued message takes precedence over waiter capacity: callers must
     * retry receive instead of blocking after a sender has already won.
     */
    if (channel->count != 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EALREADY;
    }
    if (channel->waiter_count >= PROSENJIT_IPC_CAPACITY) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    for (uint32_t i = 0; i < channel->waiter_count; ++i) {
        if (channel->waiters[i] == thread) {
            ipc_unlock(channel, irq_flags);
            return PROSENJIT_IPC_EINVAL;
        }
    }
    /*
     * The waiter slot owns a reference from publication until wake/cancel.
     * Acquire before changing the thread to BLOCKED so teardown cannot free
     * the object between the scheduler transition and waiter publication.
     */
    if (__atomic_load_n(&thread->blocked_object, __ATOMIC_ACQUIRE) != 0 ||
        object_retain(&channel->object) != 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (thread_reference_get(thread) != 0) {
        (void)object_release(&channel->object);
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    __atomic_store_n(&thread->blocked_object, &channel->object, __ATOMIC_RELEASE);
    if (thread_block(channel) != 0) {
        struct pros_object *held =
            __atomic_exchange_n(&thread->blocked_object, 0, __ATOMIC_ACQ_REL);
        if (held) (void)object_release(held);
        (void)thread_reference_put(thread);
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    channel->waiters[channel->waiter_count++] = thread;
    ipc_unlock(channel, irq_flags);
    return PROSENJIT_IPC_OK;
}

int ipc_channel_cancel_waiter(struct pros_ipc_channel *channel,
                                struct pros_thread *thread) {
    if (!ipc_channel_valid(channel) || !thread) return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_state_valid_locked(channel)) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    for (uint32_t i = 0; i < channel->waiter_count; ++i) {
        if (channel->waiters[i] != thread) continue;
        for (uint32_t j = i + 1; j < channel->waiter_count; ++j)
            channel->waiters[j - 1] = channel->waiters[j];
        --channel->waiter_count;
        channel->waiters[channel->waiter_count] = 0;
        ipc_unlock(channel, irq_flags);
        ipc_release_waiter(thread);
        return PROSENJIT_IPC_OK;
    }
    ipc_unlock(channel, irq_flags);
    return PROSENJIT_IPC_EEMPTY;
}

int ipc_channel_wake_thread(struct pros_ipc_channel *channel,
                            struct pros_thread *thread) {
    if (!ipc_channel_valid(channel) || !thread)
        return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_state_valid_locked(channel)) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->count == 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EEMPTY;
    }
    uint32_t index = 0;
    while (index < channel->waiter_count &&
           channel->waiters[index] != thread)
        ++index;
    if (index == channel->waiter_count) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EEMPTY;
    }

    int rc = thread_wake(thread);
    if (rc == 0) {
        for (uint32_t i = index + 1; i < channel->waiter_count; ++i)
            channel->waiters[i - 1] = channel->waiters[i];
        --channel->waiter_count;
        channel->waiters[channel->waiter_count] = 0;
    }
    ipc_unlock(channel, irq_flags);
    if (rc == 0)
        ipc_release_waiter(thread);
    return rc == 0 ? PROSENJIT_IPC_OK : PROSENJIT_IPC_EINVAL;
}

int ipc_channel_wake_one(struct pros_ipc_channel *channel) {
    if (!ipc_channel_valid(channel)) return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_state_valid_locked(channel)) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    /*
     * A waiter is resumed only when a message is available. This also lets
     * the scheduler retry a wakeup that arrived before its fresh interrupt
     * frame had been published.
     */
    if (channel->waiter_count == 0 || channel->count == 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EEMPTY;
    }
    struct pros_thread *thread = channel->waiters[0];
    int rc = thread_wake(thread);
    if (rc == 0) {
        for (uint32_t i = 1; i < channel->waiter_count; ++i)
            channel->waiters[i - 1] = channel->waiters[i];
        --channel->waiter_count;
        channel->waiters[channel->waiter_count] = 0;
    }
    ipc_unlock(channel, irq_flags);
    if (rc == 0)
        ipc_release_waiter(thread);
    return rc == 0 ? PROSENJIT_IPC_OK : PROSENJIT_IPC_EINVAL;
}
