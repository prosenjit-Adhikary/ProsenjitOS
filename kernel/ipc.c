#include "ipc.h"
#include "thread.h"

/*
 * Try waiters in registration order, but do not let one currently ineligible
 * waiter (for example, a quarantined process or a not-yet-published syscall
 * frame) prevent a later eligible receiver from consuming an available
 * message. Failed waiters stay registered for a future wake attempt.
 */
typedef int (*ipc_wake_callback)(struct pros_thread *thread);

static int ipc_channel_valid(const struct pros_ipc_channel *channel);

static int ipc_wake_one_locked(struct pros_ipc_channel *channel,
                               ipc_wake_callback wake) {
    if (!channel || !wake) return PROSENJIT_IPC_EINVAL;
    for (uint32_t i = 0; i < channel->waiter_count; ++i) {
        struct pros_thread *thread = channel->waiters[i];
        if (!thread || wake(thread) != 0)
            continue;

        for (uint32_t j = i + 1u; j < channel->waiter_count; ++j)
            channel->waiters[j - 1u] = channel->waiters[j];
        --channel->waiter_count;
        channel->waiters[channel->waiter_count] = 0;
        return PROSENJIT_IPC_OK;
    }
    return PROSENJIT_IPC_EINVAL;
}

/* Deterministic selection test: waiter 1 is ineligible; waiter 2 can wake. */
static int ipc_selftest_wake(struct pros_thread *thread) {
    return thread && thread->tid == 2u ? 0 : -1;
}

int ipc_waiter_selection_selftest(void) {
    struct pros_ipc_channel channel = {0};
    struct pros_thread quarantined = {0};
    struct pros_thread eligible = {0};
    struct pros_thread later = {0};
    quarantined.tid = 1u;
    eligible.tid = 2u;
    later.tid = 3u;
    channel.waiters[0] = &quarantined;
    channel.waiters[1] = &eligible;
    channel.waiters[2] = &later;
    channel.waiter_count = 3u;

    if (ipc_wake_one_locked(&channel, ipc_selftest_wake) != PROSENJIT_IPC_OK ||
        channel.waiter_count != 2u ||
        channel.waiters[0] != &quarantined ||
        channel.waiters[1] != &later ||
        channel.waiters[2] != 0)
        return -1;

    /* If no waiter is eligible, retain the complete ordered waiter list. */
    channel.waiter_count = 2u;
    channel.waiters[0] = &quarantined;
    channel.waiters[1] = &later;
    if (ipc_wake_one_locked(&channel, ipc_selftest_wake) != PROSENJIT_IPC_EINVAL ||
        channel.waiter_count != 2u ||
        channel.waiters[0] != &quarantined ||
        channel.waiters[1] != &later)
        return -2;

    /* Reject corrupt waiter counts before any waiter-array traversal. */
    struct pros_ipc_channel malformed = {0};
    if (ipc_channel_init(&malformed) != PROSENJIT_IPC_OK)
        return -3;
    malformed.waiter_count = PROSENJIT_IPC_CAPACITY + 1u;
    if (ipc_channel_valid(&malformed) ||
        ipc_channel_wake_one(&malformed) != PROSENJIT_IPC_EINVAL)
        return -4;
    return PROSENJIT_IPC_OK;
}

/*
 * Prevent the local timer interrupt from scheduling another thread while
 * this CPU owns the channel lock.  The atomic flag still serializes access
 * between CPUs; restoring only IF preserves callers that entered with IRQs
 * already disabled.
 */
static uint64_t ipc_lock(struct pros_ipc_channel *channel) {
    uint64_t irq_flags;
    __asm__ volatile ("pushfq; popq %0; cli"
                      : "=r"(irq_flags) :: "memory");
    while (__atomic_test_and_set(&channel->lock, __ATOMIC_ACQUIRE))
        __asm__ volatile ("pause");
    return irq_flags;
}

static void ipc_unlock(struct pros_ipc_channel *channel, uint64_t irq_flags) {
    __atomic_clear(&channel->lock, __ATOMIC_RELEASE);
    if (irq_flags & (1ull << 9))
        __asm__ volatile ("sti" ::: "memory");
}

static int ipc_channel_valid(const struct pros_ipc_channel *channel) {
    return channel &&
           channel->object.type == PROS_OBJECT_IPC &&
           channel->object.refcount != 0 &&
           channel->head < PROSENJIT_IPC_CAPACITY &&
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
    if (channel->waiter_count != 0)
        (void)ipc_wake_one_locked(channel, thread_wake);
    ipc_unlock(channel, irq_flags);
    return PROSENJIT_IPC_OK;
}

int ipc_channel_receive(struct pros_ipc_channel *channel,
                        void *data, uint32_t capacity,
                        uint32_t *length_out) {
    if (!ipc_channel_valid(channel) || !length_out)
        return PROSENJIT_IPC_EINVAL;

    uint64_t irq_flags = ipc_lock(channel);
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
    return ipc_channel_valid(channel) ? channel->count : 0;
}

uint32_t ipc_channel_capacity(const struct pros_ipc_channel *channel) {
    return channel ? PROSENJIT_IPC_CAPACITY : 0;
}

int ipc_channel_wait(struct pros_ipc_channel *channel, struct pros_thread *thread) {
    if (!ipc_channel_valid(channel) || !thread || thread_current() != thread)
        return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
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
    if (thread_block(channel) != 0) {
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
    for (uint32_t i = 0; i < channel->waiter_count; ++i) {
        if (channel->waiters[i] != thread) continue;
        for (uint32_t j = i + 1; j < channel->waiter_count; ++j)
            channel->waiters[j - 1] = channel->waiters[j];
        --channel->waiter_count;
        channel->waiters[channel->waiter_count] = 0;
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_OK;
    }
    ipc_unlock(channel, irq_flags);
    return PROSENJIT_IPC_EEMPTY;
}

int ipc_channel_wake_pending(struct pros_ipc_channel *channel) {
    if (!ipc_channel_valid(channel)) return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    /*
     * Messages may have accumulated while every registered waiter was
     * quarantined. Retry no more than the number of queued messages so one
     * message does not fan out to every blocked receiver.
     */
    uint32_t wake_budget = channel->count;
    int woken = 0;
    while (wake_budget != 0u && channel->waiter_count != 0u) {
        if (ipc_wake_one_locked(channel, thread_wake) != PROSENJIT_IPC_OK)
            break;
        --wake_budget;
        ++woken;
    }
    ipc_unlock(channel, irq_flags);
    return woken;
}

int ipc_channel_wake_one(struct pros_ipc_channel *channel) {
    if (!ipc_channel_valid(channel)) return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    /*
     * A waiter is resumed only when a message is available. This also lets
     * the scheduler retry a wakeup that arrived before its fresh interrupt
     * frame had been published.
     */
    if (channel->waiter_count == 0 || channel->count == 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EEMPTY;
    }
    int rc = ipc_wake_one_locked(channel, thread_wake);
    ipc_unlock(channel, irq_flags);
    return rc;
}
