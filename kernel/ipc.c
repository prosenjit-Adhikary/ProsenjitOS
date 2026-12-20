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
    if (object) {
        (void)object_release(object);
        /* The object exchange claims the waiter reference exactly once. */
        (void)thread_reference_put(thread);
    }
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
    if (channel->head >= PROSENJIT_IPC_CAPACITY ||
        channel->tail >= PROSENJIT_IPC_CAPACITY ||
        channel->count > PROSENJIT_IPC_CAPACITY ||
        channel->waiter_count > PROSENJIT_IPC_CAPACITY ||
        channel->wake_outstanding > PROSENJIT_IPC_CAPACITY)
        return 0;

    /* Every published waiter must still own this channel and be unique. */
    for (uint32_t i = 0; i < channel->waiter_count; ++i) {
        struct pros_thread *thread = channel->waiters[i];
        if (!thread ||
            __atomic_load_n(&thread->blocked_object, __ATOMIC_ACQUIRE) !=
                &channel->object ||
            thread->ipc_wake_reserved)
            return 0;
        for (uint32_t j = 0; j < i; ++j)
            if (channel->waiters[j] == thread)
                return 0;
    }
    for (uint32_t i = channel->waiter_count;
         i < PROSENJIT_IPC_CAPACITY; ++i)
        if (channel->waiters[i] != 0)
            return 0;
    return 1;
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
    channel->wake_outstanding = 0;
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
     * A queued message can reserve exactly one blocked receiver. Keep the
     * waiter reference/object alive until that receiver consumes the message
     * or is terminated; this prevents one queued message waking every waiter.
     */
    if (channel->waiter_count != 0 &&
        channel->wake_outstanding < channel->count) {
        struct pros_thread *thread = channel->waiters[0];
        if (!thread->ipc_wake_reserved) {
            /* Publish the reservation before READY becomes visible. */
            thread->ipc_wake_reserved = 1u;
            ++channel->wake_outstanding;
            if (thread_wake(thread) == 0) {
                for (uint32_t i = 1; i < channel->waiter_count; ++i)
                    channel->waiters[i - 1] = channel->waiters[i];
                --channel->waiter_count;
                channel->waiters[channel->waiter_count] = 0;
            } else {
                --channel->wake_outstanding;
                thread->ipc_wake_reserved = 0u;
            }
        }
    }
    ipc_unlock(channel, irq_flags);
    return PROSENJIT_IPC_OK;
}

int ipc_channel_receive(struct pros_ipc_channel *channel,
                        void *data, uint32_t capacity,
                        uint32_t *length_out) {
    if (!ipc_channel_valid(channel) || !length_out)
        return PROSENJIT_IPC_EINVAL;

    struct pros_thread *current = thread_current();
    int release_reservation = 0;
    int result = PROSENJIT_IPC_OK;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_state_valid_locked(channel)) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }

    if (current &&
        __atomic_load_n(&current->blocked_object, __ATOMIC_ACQUIRE) ==
            &channel->object &&
        current->ipc_wake_reserved) {
        current->ipc_wake_reserved = 0u;
        if (channel->wake_outstanding != 0)
            --channel->wake_outstanding;
        release_reservation = 1;
    }

    if (channel->count == 0) {
        result = PROSENJIT_IPC_EEMPTY;
    } else {
        struct pros_ipc_message *message = &channel->messages[channel->head];
        if (message->length > capacity) {
            result = PROSENJIT_IPC_EMSGSIZE;
        } else if (message->length != 0 && !data) {
            result = PROSENJIT_IPC_EINVAL;
        } else {
            for (uint32_t i = 0; i < message->length; ++i)
                ((uint8_t *)data)[i] = message->data[i];

            *length_out = message->length;
            message->length = 0;
            channel->head = (channel->head + 1u) % PROSENJIT_IPC_CAPACITY;
            --channel->count;
        }
    }
    int retry_waiter = release_reservation &&
                       channel->waiter_count != 0 &&
                       channel->wake_outstanding < channel->count;
    ipc_unlock(channel, irq_flags);

    if (release_reservation)
        ipc_release_waiter(current);
    if (retry_waiter)
        (void)ipc_channel_wake_one(channel);
    return result;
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
    if (channel->waiter_count >= PROSENJIT_IPC_CAPACITY ||
        __atomic_load_n(&thread->blocked_syscall, __ATOMIC_ACQUIRE) == 0) {
        /*
         * The caller must publish a nonzero syscall continuation identity
         * before making itself visible as an IPC waiter. A sender may run as
         * soon as this channel lock is released; without this publication the
         * wake path could enqueue a thread whose saved frame cannot be repaired.
         */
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
     * The waiter slot owns a reference from publication through receive
     * completion or cancellation. A successful wake removes the waiter-list
     * entry but retains this ownership until the receiver consumes a message.
     * Acquire before BLOCKED so teardown cannot free the object mid-publish.
     */
    if (__atomic_load_n(&thread->blocked_object, __ATOMIC_ACQUIRE) != 0 ||
        thread->ipc_wake_reserved ||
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
    thread->ipc_wake_reserved = 0u;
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

    uint32_t index = 0;
    while (index < channel->waiter_count &&
           channel->waiters[index] != thread)
        ++index;
    int registered = index < channel->waiter_count;
    int owns_object =
        __atomic_load_n(&thread->blocked_object, __ATOMIC_ACQUIRE) ==
            &channel->object;
    if (!owns_object) {
        ipc_unlock(channel, irq_flags);
        return registered ? PROSENJIT_IPC_EINVAL : PROSENJIT_IPC_EEMPTY;
    }

    if (registered) {
        for (uint32_t j = index + 1; j < channel->waiter_count; ++j)
            channel->waiters[j - 1] = channel->waiters[j];
        --channel->waiter_count;
        channel->waiters[channel->waiter_count] = 0;
    }
    if (owns_object && thread->ipc_wake_reserved) {
        thread->ipc_wake_reserved = 0u;
        if (channel->wake_outstanding != 0)
            --channel->wake_outstanding;
    }
    int retry_waiter = channel->waiter_count != 0 &&
                       channel->count > channel->wake_outstanding;
    ipc_unlock(channel, irq_flags);

    if (owns_object)
        ipc_release_waiter(thread);
    else
        return PROSENJIT_IPC_EINVAL;
    if (retry_waiter)
        (void)ipc_channel_wake_one(channel);
    return PROSENJIT_IPC_OK;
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
    if (channel->count <= channel->wake_outstanding ||
        channel->waiter_count == 0 || channel->waiters[0] != thread ||
        thread->ipc_wake_reserved) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EEMPTY;
    }

    thread->ipc_wake_reserved = 1u;
    ++channel->wake_outstanding;
    int rc = thread_wake(thread);
    if (rc == 0) {
        for (uint32_t i = 1; i < channel->waiter_count; ++i)
            channel->waiters[i - 1] = channel->waiters[i];
        --channel->waiter_count;
        channel->waiters[channel->waiter_count] = 0;
    } else {
        --channel->wake_outstanding;
        thread->ipc_wake_reserved = 0u;
    }
    ipc_unlock(channel, irq_flags);
    return rc == 0 ? PROSENJIT_IPC_OK : PROSENJIT_IPC_EINVAL;
}

int ipc_channel_wake_one(struct pros_ipc_channel *channel) {
    if (!ipc_channel_valid(channel)) return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_state_valid_locked(channel)) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->waiter_count == 0 ||
        channel->count <= channel->wake_outstanding) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EEMPTY;
    }
    struct pros_thread *thread = channel->waiters[0];
    if (thread->ipc_wake_reserved) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    thread->ipc_wake_reserved = 1u;
    ++channel->wake_outstanding;
    int rc = thread_wake(thread);
    if (rc == 0) {
        for (uint32_t i = 1; i < channel->waiter_count; ++i)
            channel->waiters[i - 1] = channel->waiters[i];
        --channel->waiter_count;
        channel->waiters[channel->waiter_count] = 0;
    } else {
        --channel->wake_outstanding;
        thread->ipc_wake_reserved = 0u;
    }
    ipc_unlock(channel, irq_flags);
    return rc == 0 ? PROSENJIT_IPC_OK : PROSENJIT_IPC_EINVAL;
}
