#include "ipc.h"
#include "thread.h"
#include "paging.h"

/*
 * Prevent the local timer interrupt from scheduling another thread while
 * this CPU owns the channel lock.  The atomic flag still serializes access
 * between CPUs; restoring only IF preserves callers that entered with IRQs
 * already disabled.
 */
static uint64_t ipc_lock(struct pros_ipc_channel *channel) {
    uint64_t irq_flags;
    __asm__ volatile ("pushfq; popq %0; cli"
                      : "=r"(irq_flags) :: "memory", "cc");
    while (__atomic_test_and_set(&channel->lock, __ATOMIC_ACQUIRE))
        __asm__ volatile ("pause");
    return irq_flags;
}

static void ipc_unlock(struct pros_ipc_channel *channel, uint64_t irq_flags) {
    __atomic_clear(&channel->lock, __ATOMIC_RELEASE);
    if (irq_flags & (1ull << 9))
        __asm__ volatile ("sti" ::: "memory");
}

static int ipc_channel_wake_one_locked(struct pros_ipc_channel *channel);
static int ipc_channel_detach_current_waiter_locked(
    struct pros_ipc_channel *channel);

/*
 * wait_channel is a kernel pointer stored in a thread descriptor. A corrupted
 * value must be rejected before ipc_lock() or object-field access can fault.
 * Prove the complete channel object is mapped supervisor-writable memory.
 */
static int ipc_channel_pointer_writable(
    const struct pros_ipc_channel *channel) {
    if (!channel)
        return 0;
    uint64_t start = (uint64_t)(uintptr_t)channel;
    if (start > UINT64_MAX - (uint64_t)sizeof(*channel) + 1u)
        return 0;
    uint64_t end = start + (uint64_t)sizeof(*channel) - 1u;
    uint64_t page = start & ~0xFFFULL;
    uint64_t last_page = end & ~0xFFFULL;
    for (;;) {
        uint64_t flags = 0u;
        if (paging_query_page(page, &flags) != 0 ||
            !(flags & PROSENJIT_PAGE_PRESENT) ||
            !(flags & PROSENJIT_PAGE_WRITABLE) ||
            (flags & PROSENJIT_PAGE_USER))
            return 0;
        if (page == last_page)
            break;
        if (page > UINT64_MAX - 0x1000ULL)
            return 0;
        page += 0x1000ULL;
    }
    return 1;
}

static int ipc_channel_valid(const struct pros_ipc_channel *channel) {
    return ipc_channel_pointer_writable(channel) &&
           channel->object.type == PROS_OBJECT_IPC &&
           channel->object.reserved == 0 &&
           channel->object.refcount > channel->waiter_count &&
           channel->head < PROSENJIT_IPC_CAPACITY &&
           channel->tail < PROSENJIT_IPC_CAPACITY &&
           channel->count <= PROSENJIT_IPC_CAPACITY &&
           channel->waiter_count <= PROSENJIT_IPC_CAPACITY &&
           channel->receive_reserved <= 1u &&
           (channel->receive_reserved
                ? (channel->count != 0u &&
                   channel->receive_reservation_token != 0u)
                : channel->receive_reservation_token == 0u);
}

/*
 * Validate the complete waiter ownership set while the channel lock is held.
 * Active entries must be registered BLOCKED waiters or READY/RUNNING
 * receivers whose wake is pending until their receive retry; every entry
 * points back to this channel. Duplicates and non-NULL unused slots are
 * corruption.
 */
static int ipc_channel_waiters_valid_locked(
    const struct pros_ipc_channel *channel) {
    if (!channel || channel->waiter_count > PROSENJIT_IPC_CAPACITY)
        return -1;
    for (uint32_t i = 0u; i < channel->waiter_count; ++i) {
        struct pros_thread *waiter = channel->waiters[i];
        if (!waiter || thread_ipc_waiter_validate(waiter, channel) != 0)
            return -1;
        for (uint32_t j = 0u; j < i; ++j)
            if (channel->waiters[j] == waiter)
                return -1;
    }
    for (uint32_t i = channel->waiter_count;
         i < PROSENJIT_IPC_CAPACITY; ++i)
        if (channel->waiters[i])
            return -1;
    return 0;
}

/*
 * Validate ring geometry while the channel lock is held. The producer index
 * must equal head + count modulo capacity, and every slot outside the active
 * ring must have a cleared length. Active message lengths are checked by
 * receive immediately before copying, so that its corruption regression
 * exercises the actual copy boundary.
 */
static int ipc_channel_queue_valid_locked(
    const struct pros_ipc_channel *channel) {
    if (!channel || channel->head >= PROSENJIT_IPC_CAPACITY ||
        channel->tail >= PROSENJIT_IPC_CAPACITY ||
        channel->count > PROSENJIT_IPC_CAPACITY ||
        channel->tail !=
            (channel->head + channel->count) % PROSENJIT_IPC_CAPACITY)
        return -1;

    for (uint32_t offset = channel->count;
         offset < PROSENJIT_IPC_CAPACITY; ++offset) {
        uint32_t index =
            (channel->head + offset) % PROSENJIT_IPC_CAPACITY;
        if (channel->messages[index].length != 0u)
            return -1;
    }
    return 0;
}

static int ipc_channel_state_valid_locked(
    const struct pros_ipc_channel *channel) {
    if (!channel || channel->receive_reserved > 1u)
        return -1;
    if (channel->receive_reserved) {
        if (channel->count == 0u ||
            channel->receive_reservation_sequence == 0u ||
            channel->receive_reservation_token == 0u ||
            channel->receive_reservation_token !=
                channel->receive_reservation_sequence)
            return -1;
    } else if (channel->receive_reservation_token != 0u) {
        return -1;
    }
    return ipc_channel_queue_valid_locked(channel) == 0 &&
           ipc_channel_waiters_valid_locked(channel) == 0 ? 0 : -1;
}

int ipc_channel_init(struct pros_ipc_channel *channel) {
    if (!ipc_channel_pointer_writable(channel))
        return PROSENJIT_IPC_EINVAL;
    object_init(&channel->object, PROS_OBJECT_IPC);
    channel->head = 0;
    channel->tail = 0;
    channel->count = 0;
    for (uint32_t i = 0; i < PROSENJIT_IPC_CAPACITY; ++i) {
        channel->messages[i].length = 0;
        channel->waiters[i] = 0;
    }
    channel->waiter_count = 0;
    channel->receive_reserved = 0u;
    channel->receive_reservation_sequence = 0u;
    channel->receive_reservation_token = 0u;
    channel->lock = 0;
    return PROSENJIT_IPC_OK;
}

int ipc_channel_send(struct pros_ipc_channel *channel,
                     const void *data, uint32_t length) {
    if (!ipc_channel_valid(channel)) return PROSENJIT_IPC_EINVAL;
    if (length > PROSENJIT_IPC_MESSAGE_MAX) return PROSENJIT_IPC_EMSGSIZE;
    if (length != 0 && !data) return PROSENJIT_IPC_EINVAL;

    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel) ||
        ipc_channel_state_valid_locked(channel) != 0) {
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
     * Wake while holding the channel lock so publishing the message and
     * removing a receiver waiter are one atomic state transition. Skip
     * ineligible (for example, quarantined) waiters without removing them.
     */
    (void)ipc_channel_wake_one_locked(channel);
    ipc_unlock(channel, irq_flags);
    return PROSENJIT_IPC_OK;
}

int ipc_channel_receive(struct pros_ipc_channel *channel,
                        void *data, uint32_t capacity,
                        uint32_t *length_out) {
    if (!ipc_channel_valid(channel) || !length_out)
        return PROSENJIT_IPC_EINVAL;

    uint64_t irq_flags = ipc_lock(channel);
    int detached_waiter = 0;
    if (!ipc_channel_valid(channel) ||
        ipc_channel_state_valid_locked(channel) != 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->receive_reserved) {
        detached_waiter = ipc_channel_detach_current_waiter_locked(channel);
        if (detached_waiter < 0) {
            ipc_unlock(channel, irq_flags);
            return PROSENJIT_IPC_EINVAL;
        }
        ipc_unlock(channel, irq_flags);
        if (detached_waiter > 0)
            (void)object_release(&channel->object);
        return PROSENJIT_IPC_EBUSY;
    }
    if (channel->count == 0) {
        detached_waiter = ipc_channel_detach_current_waiter_locked(channel);
        if (detached_waiter < 0) {
            ipc_unlock(channel, irq_flags);
            return PROSENJIT_IPC_EINVAL;
        }
        ipc_unlock(channel, irq_flags);
        if (detached_waiter > 0)
            (void)object_release(&channel->object);
        return PROSENJIT_IPC_EEMPTY;
    }

    struct pros_ipc_message *message = &channel->messages[channel->head];
    if (message->length > PROSENJIT_IPC_MESSAGE_MAX) {
        detached_waiter = ipc_channel_detach_current_waiter_locked(channel);
        if (detached_waiter < 0) {
            ipc_unlock(channel, irq_flags);
            return PROSENJIT_IPC_EINVAL;
        }
        ipc_unlock(channel, irq_flags);
        if (detached_waiter > 0)
            (void)object_release(&channel->object);
        return PROSENJIT_IPC_EINVAL;
    }
    if (message->length > capacity) {
        detached_waiter = ipc_channel_detach_current_waiter_locked(channel);
        if (detached_waiter < 0) {
            ipc_unlock(channel, irq_flags);
            return PROSENJIT_IPC_EINVAL;
        }
        ipc_unlock(channel, irq_flags);
        if (detached_waiter > 0)
            (void)object_release(&channel->object);
        return PROSENJIT_IPC_EMSGSIZE;
    }
    if (message->length != 0 && !data) {
        detached_waiter = ipc_channel_detach_current_waiter_locked(channel);
        if (detached_waiter < 0) {
            ipc_unlock(channel, irq_flags);
            return PROSENJIT_IPC_EINVAL;
        }
        ipc_unlock(channel, irq_flags);
        if (detached_waiter > 0)
            (void)object_release(&channel->object);
        return PROSENJIT_IPC_EINVAL;
    }

    for (uint32_t i = 0; i < message->length; ++i)
        ((uint8_t *)data)[i] = message->data[i];

    detached_waiter = ipc_channel_detach_current_waiter_locked(channel);
    if (detached_waiter < 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    *length_out = message->length;
    message->length = 0;
    channel->head = (channel->head + 1u) % PROSENJIT_IPC_CAPACITY;
    --channel->count;
    ipc_unlock(channel, irq_flags);
    (void)ipc_channel_wake_one(channel);
    if (detached_waiter > 0)
        (void)object_release(&channel->object);
    return PROSENJIT_IPC_OK;
}

/*
 * Reserve the current head message without removing it. The caller may then
 * copy the staged bytes to user memory and either commit (consume) or cancel
 * (leave the message queued). A monotonically increasing nonzero token keeps
 * stale completion attempts from consuming a later message.
 */
int ipc_channel_receive_reserve(struct pros_ipc_channel *channel, void *data,
                                uint32_t capacity, uint32_t *length_out,
                                uint64_t *token_out) {
    if (!ipc_channel_valid(channel) || !length_out || !token_out)
        return PROSENJIT_IPC_EINVAL;

    uint64_t irq_flags = ipc_lock(channel);
    int detached_waiter = 0;
    if (!ipc_channel_valid(channel) ||
        ipc_channel_state_valid_locked(channel) != 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->receive_reserved) {
        /*
         * A receiver may have been woken before another receiver acquired
         * the single outstanding reservation. It must detach its pending
         * waiter link before returning EBUSY; otherwise its READY/RUNNING
         * entry remains counted as a pending wake and can starve other
         * receivers indefinitely.
         */
        detached_waiter = ipc_channel_detach_current_waiter_locked(channel);
        if (detached_waiter < 0) {
            ipc_unlock(channel, irq_flags);
            return PROSENJIT_IPC_EINVAL;
        }
        ipc_unlock(channel, irq_flags);
        if (detached_waiter > 0)
            (void)object_release(&channel->object);
        return PROSENJIT_IPC_EBUSY;
    }
    if (channel->count == 0u) {
        detached_waiter = ipc_channel_detach_current_waiter_locked(channel);
        if (detached_waiter < 0) {
            ipc_unlock(channel, irq_flags);
            return PROSENJIT_IPC_EINVAL;
        }
        ipc_unlock(channel, irq_flags);
        if (detached_waiter > 0)
            (void)object_release(&channel->object);
        return PROSENJIT_IPC_EEMPTY;
    }

    struct pros_ipc_message *message = &channel->messages[channel->head];
    if (message->length > PROSENJIT_IPC_MESSAGE_MAX) {
        detached_waiter = ipc_channel_detach_current_waiter_locked(channel);
        if (detached_waiter < 0) {
            ipc_unlock(channel, irq_flags);
            return PROSENJIT_IPC_EINVAL;
        }
        ipc_unlock(channel, irq_flags);
        if (detached_waiter > 0)
            (void)object_release(&channel->object);
        return PROSENJIT_IPC_EINVAL;
    }
    if (message->length > capacity) {
        detached_waiter = ipc_channel_detach_current_waiter_locked(channel);
        if (detached_waiter < 0) {
            ipc_unlock(channel, irq_flags);
            return PROSENJIT_IPC_EINVAL;
        }
        ipc_unlock(channel, irq_flags);
        if (detached_waiter > 0)
            (void)object_release(&channel->object);
        return PROSENJIT_IPC_EMSGSIZE;
    }
    if (message->length != 0u && !data) {
        detached_waiter = ipc_channel_detach_current_waiter_locked(channel);
        if (detached_waiter < 0) {
            ipc_unlock(channel, irq_flags);
            return PROSENJIT_IPC_EINVAL;
        }
        ipc_unlock(channel, irq_flags);
        if (detached_waiter > 0)
            (void)object_release(&channel->object);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->receive_reservation_sequence == UINT64_MAX) {
        detached_waiter = ipc_channel_detach_current_waiter_locked(channel);
        if (detached_waiter < 0) {
            ipc_unlock(channel, irq_flags);
            return PROSENJIT_IPC_EINVAL;
        }
        ipc_unlock(channel, irq_flags);
        if (detached_waiter > 0)
            (void)object_release(&channel->object);
        return PROSENJIT_IPC_EINVAL;
    }

    detached_waiter = ipc_channel_detach_current_waiter_locked(channel);
    if (detached_waiter < 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    /*
     * The reservation outlives the waiter link. Give the token its own pin
     * before dropping the waiter pin below, so close/teardown cannot retire
     * the channel between reserve and commit/cancel.
     */
    if (object_retain(&channel->object) != 0) {
        ipc_unlock(channel, irq_flags);
        if (detached_waiter > 0)
            (void)object_release(&channel->object);
        return PROSENJIT_IPC_EINVAL;
    }
    uint64_t token = channel->receive_reservation_sequence + 1u;
    for (uint32_t i = 0u; i < message->length; ++i)
        ((uint8_t *)data)[i] = message->data[i];

    channel->receive_reservation_sequence = token;
    channel->receive_reservation_token = token;
    channel->receive_reserved = 1u;
    *length_out = message->length;
    *token_out = token;
    ipc_unlock(channel, irq_flags);
    if (detached_waiter > 0)
        (void)object_release(&channel->object);
    return PROSENJIT_IPC_OK;
}

/* Commit only the exact outstanding reservation; no other receiver can
 * consume the head slot between reserve and commit/cancel. */
int ipc_channel_receive_commit(struct pros_ipc_channel *channel,
                               uint64_t token) {
    if (!ipc_channel_valid(channel) || token == 0u)
        return PROSENJIT_IPC_EINVAL;

    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel) ||
        ipc_channel_state_valid_locked(channel) != 0 ||
        !channel->receive_reserved ||
        channel->receive_reservation_token != token ||
        channel->count == 0u) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }

    struct pros_ipc_message *message = &channel->messages[channel->head];
    if (message->length > PROSENJIT_IPC_MESSAGE_MAX) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    message->length = 0u;
    channel->head = (channel->head + 1u) % PROSENJIT_IPC_CAPACITY;
    --channel->count;
    channel->receive_reserved = 0u;
    channel->receive_reservation_token = 0u;
    ipc_unlock(channel, irq_flags);
    (void)ipc_channel_wake_one(channel);
    /* Release the reservation-owned channel pin after the final channel use. */
    (void)object_release(&channel->object);
    return PROSENJIT_IPC_OK;
}

/* Cancel is idempotence-resistant: only the live token can release the slot. */
int ipc_channel_receive_cancel(struct pros_ipc_channel *channel,
                               uint64_t token) {
    if (!ipc_channel_valid(channel) || token == 0u)
        return PROSENJIT_IPC_EINVAL;

    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel) ||
        ipc_channel_state_valid_locked(channel) != 0 ||
        !channel->receive_reserved ||
        channel->receive_reservation_token != token) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    channel->receive_reserved = 0u;
    channel->receive_reservation_token = 0u;
    ipc_unlock(channel, irq_flags);
    (void)ipc_channel_wake_one(channel);
    /* Release the reservation-owned channel pin after the final channel use. */
    (void)object_release(&channel->object);
    return PROSENJIT_IPC_OK;
}

uint32_t ipc_channel_count(const struct pros_ipc_channel *channel) {
    if (!ipc_channel_pointer_writable(channel)) return 0;
    struct pros_ipc_channel *mutable_channel = (struct pros_ipc_channel *)(uintptr_t)channel;
    uint64_t irq_flags = ipc_lock(mutable_channel);
    uint32_t count = 0;
    if (ipc_channel_valid(channel) &&
        ipc_channel_state_valid_locked(channel) == 0)
        count = channel->count;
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
    if (!ipc_channel_valid(channel) ||
        ipc_channel_state_valid_locked(channel) != 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    /*
     * A queued message takes precedence over waiter capacity: callers must
     * retry receive instead of blocking after a sender has already won.
     */
    /*
     * A queued message normally means the caller must retry receive.
     * While another receiver owns the head reservation, however, that
     * message is temporarily unavailable; let this receiver wait so cancel
     * can wake it and commit can leave it asleep until a later send.
     */
    if (channel->count != 0u && !channel->receive_reserved) {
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
     * Every linked waiter owns one channel reference. This keeps the channel
     * header alive if all user handles and the creator's owner reference are
     * released while this thread is asleep.
     */
    if (object_retain(&channel->object) != 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (thread_block(channel) != 0) {
        ipc_unlock(channel, irq_flags);
        (void)object_release(&channel->object);
        return PROSENJIT_IPC_EINVAL;
    }
    channel->waiters[channel->waiter_count++] = thread;
    ipc_unlock(channel, irq_flags);
    return PROSENJIT_IPC_OK;
}

/*
 * Read-only cancellation gate used by process termination before it mutates
 * any run-queue or thread lifecycle state. The bounded waiter array must be
 * internally consistent and contain the target exactly once.
 */
int ipc_channel_waiter_valid(struct pros_ipc_channel *channel,
                              struct pros_thread *thread) {
    if (!ipc_channel_pointer_writable(channel) || !thread)
        return 0;
    uint64_t irq_flags = ipc_lock(channel);
    int valid = 0;
    if (ipc_channel_valid(channel) &&
        ipc_channel_state_valid_locked(channel) == 0 &&
        thread_ipc_waiter_validate(thread, channel) == 0) {
        uint32_t matches = 0u;
        for (uint32_t i = 0u; i < channel->waiter_count; ++i)
            if (channel->waiters[i] == thread)
                ++matches;
        valid = matches == 1u;
    }
    ipc_unlock(channel, irq_flags);
    return valid;
}

int ipc_channel_cancel_waiter_preflight(struct pros_ipc_channel *channel,
                                         struct pros_thread *thread) {
    if (!ipc_channel_pointer_writable(channel) || !thread)
        return PROSENJIT_IPC_EINVAL;

    uint64_t irq_flags = ipc_lock(channel);
    int result = PROSENJIT_IPC_EINVAL;
    if (!ipc_channel_valid(channel) ||
        ipc_channel_state_valid_locked(channel) != 0)
        goto out;

    uint32_t matches = 0u;
    for (uint32_t i = 0u; i < channel->waiter_count; ++i)
        if (channel->waiters[i] == thread)
            ++matches;
    result = matches == 1u ? PROSENJIT_IPC_OK : PROSENJIT_IPC_EEMPTY;
out:
    ipc_unlock(channel, irq_flags);
    return result;
}

int ipc_channel_cancel_waiter(struct pros_ipc_channel *channel,
                                struct pros_thread *thread) {
    if (!ipc_channel_pointer_writable(channel) || !thread)
        return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel) ||
        ipc_channel_state_valid_locked(channel) != 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    for (uint32_t i = 0; i < channel->waiter_count; ++i) {
        if (channel->waiters[i] != thread) continue;
        for (uint32_t j = i + 1; j < channel->waiter_count; ++j)
            channel->waiters[j - 1] = channel->waiters[j];
        --channel->waiter_count;
        channel->waiters[channel->waiter_count] = 0;
        /* Clear the thread back-pointer before its pin can be the final ref. */
        thread->wait_channel = 0;
        ipc_unlock(channel, irq_flags);
        /* Drop the reference acquired when this waiter was linked. */
        (void)object_release(&channel->object);
        return PROSENJIT_IPC_OK;
    }
    ipc_unlock(channel, irq_flags);
    return PROSENJIT_IPC_EEMPTY;
}

/*
 * Detach a resumed receiver under the channel lock. Return 1 when a waiter
 * reference was detached, 0 when the current thread was not linked, and -1
 * when the thread/channel back-pointer contract is inconsistent. The caller
 * must drop the detached reference only after unlocking and after its final
 * access to the channel.
 */
static int ipc_channel_detach_current_waiter_locked(
    struct pros_ipc_channel *channel) {
    struct pros_thread *current = thread_current();
    if (!current || current->wait_channel != channel)
        return 0;
    if (thread_ipc_waiter_validate(current, channel) != 0)
        return -1;
    for (uint32_t i = 0u; i < channel->waiter_count; ++i) {
        if (channel->waiters[i] != current)
            continue;
        for (uint32_t j = i + 1u; j < channel->waiter_count; ++j)
            channel->waiters[j - 1u] = channel->waiters[j];
        --channel->waiter_count;
        channel->waiters[channel->waiter_count] = 0;
        current->wait_channel = 0;
        return 1;
    }
    return -1;
}

/*
 * The channel lock is held. A quarantined or otherwise ineligible waiter
 * must not prevent a later eligible receiver from being woken. Failed
 * candidates remain linked. A successful wake also remains linked as a
 * READY/RUNNING receiver until its receive retry completes, recording one
 * outstanding wake against one queued message.
 */
static uint32_t ipc_channel_wake_pending_locked(
    const struct pros_ipc_channel *channel) {
    uint32_t pending = 0u;
    for (uint32_t i = 0u; i < channel->waiter_count; ++i)
        if (channel->waiters[i]->state != PROS_THREAD_BLOCKED)
            ++pending;
    return pending;
}

static int ipc_channel_wake_one_locked(struct pros_ipc_channel *channel) {
    if (channel->waiter_count == 0u || channel->count == 0u ||
        channel->receive_reserved ||
        channel->count <= ipc_channel_wake_pending_locked(channel))
        return PROSENJIT_IPC_EEMPTY;

    for (uint32_t i = 0u; i < channel->waiter_count; ++i) {
        struct pros_thread *thread = channel->waiters[i];
        if (thread->state != PROS_THREAD_BLOCKED)
            continue;
        if (thread_wake(thread) != 0)
            continue;
        /* Keep the waiter link until its receive retry consumes or declines
         * the message. This records an outstanding wake without consuming it. */
        thread->wait_channel = channel;
        return PROSENJIT_IPC_OK;
    }
    return PROSENJIT_IPC_EBUSY;
}

int ipc_channel_wake_thread_preflight(struct pros_ipc_channel *channel,
                                      struct pros_thread *thread) {
    if (!ipc_channel_pointer_writable(channel) || !thread)
        return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    int result = PROSENJIT_IPC_EINVAL;
    if (!ipc_channel_valid(channel) ||
        ipc_channel_state_valid_locked(channel) != 0)
        goto out;
    uint32_t matches = 0u;
    for (uint32_t i = 0u; i < channel->waiter_count; ++i)
        if (channel->waiters[i] == thread)
            ++matches;
    if (matches != 1u || thread->state != PROS_THREAD_BLOCKED)
        goto out;
    result = (channel->count >
              ipc_channel_wake_pending_locked(channel) &&
              !channel->receive_reserved)
        ? PROSENJIT_IPC_OK : PROSENJIT_IPC_EEMPTY;
out:
    ipc_unlock(channel, irq_flags);
    return result;
}

uint32_t ipc_channel_wake_capacity(struct pros_ipc_channel *channel) {
    if (!ipc_channel_pointer_writable(channel))
        return 0u;
    uint64_t irq_flags = ipc_lock(channel);
    uint32_t available = 0u;
    if (ipc_channel_valid(channel) &&
        ipc_channel_state_valid_locked(channel) == 0 &&
        !channel->receive_reserved) {
        uint32_t pending = ipc_channel_wake_pending_locked(channel);
        if (channel->count > pending)
            available = channel->count - pending;
    }
    ipc_unlock(channel, irq_flags);
    return available;
}

int ipc_channel_wake_thread(struct pros_ipc_channel *channel,
                            struct pros_thread *thread) {
    if (!ipc_channel_pointer_writable(channel) || !thread)
        return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel) ||
        ipc_channel_state_valid_locked(channel) != 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->count <= ipc_channel_wake_pending_locked(channel) ||
        channel->receive_reserved) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EEMPTY;
    }
    for (uint32_t i = 0u; i < channel->waiter_count; ++i) {
        if (channel->waiters[i] != thread)
            continue;
        if (thread->state != PROS_THREAD_BLOCKED ||
            thread_wake(thread) != 0) {
            ipc_unlock(channel, irq_flags);
            return PROSENJIT_IPC_EBUSY;
        }
        /* Retain the waiter marker until the resumed receiver retries. */
        thread->wait_channel = channel;
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_OK;
    }
    ipc_unlock(channel, irq_flags);
    return PROSENJIT_IPC_EEMPTY;
}

int ipc_channel_wake_one(struct pros_ipc_channel *channel) {
    if (!ipc_channel_valid(channel)) return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel) ||
        ipc_channel_state_valid_locked(channel) != 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    int result = ipc_channel_wake_one_locked(channel);
    ipc_unlock(channel, irq_flags);
    return result;
}

/*
 * Reject a corrupted waiter count before any public operation can index the
 * fixed-size waiter array. The synthetic thread pointer is safe here because
 * every tested operation must reject the channel before dereferencing it.
 */
int ipc_channel_integrity_selftest(void) {
    struct pros_ipc_channel channel;
    uint32_t received = 0;
    struct pros_thread *synthetic = (struct pros_thread *)(uintptr_t)1u;

    if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK)
        return -1;

    struct pros_ipc_channel *invalid_channel =
        (struct pros_ipc_channel *)(uintptr_t)UINT64_MAX;
    if (ipc_channel_init(invalid_channel) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_send(invalid_channel, 0, 0) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_receive(invalid_channel, 0, 0, &received) !=
            PROSENJIT_IPC_EINVAL ||
        ipc_channel_cancel_waiter_preflight(invalid_channel, synthetic) !=
            PROSENJIT_IPC_EINVAL ||
        ipc_channel_cancel_waiter(invalid_channel, synthetic) !=
            PROSENJIT_IPC_EINVAL ||
        ipc_channel_wake_one(invalid_channel) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_count(invalid_channel) != 0u)
        return -12;

    /* Ring geometry, inactive-slot clearing, and object header are trusted. */
    channel.tail = 1u;
    if (ipc_channel_send(&channel, 0, 0) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_receive(&channel, 0, 0, &received) != PROSENJIT_IPC_EINVAL)
        return -9;
    channel.tail = 0u;
    channel.messages[0].length = 1u;
    if (ipc_channel_send(&channel, 0, 0) != PROSENJIT_IPC_EINVAL)
        return -10;
    channel.messages[0].length = 0u;
    channel.object.reserved = 1u;
    if (ipc_channel_send(&channel, 0, 0) != PROSENJIT_IPC_EINVAL)
        return -11;
    channel.object.reserved = 0u;

    /* Reservation metadata is part of the channel's trusted ring state. */
    channel.receive_reserved = 2u;
    if (ipc_channel_send(&channel, 0, 0) != PROSENJIT_IPC_EINVAL)
        return -16;
    channel.receive_reserved = 0u;
    channel.receive_reservation_token = 1u;
    if (ipc_channel_receive(&channel, 0, 0, &received) !=
            PROSENJIT_IPC_EINVAL)
        return -17;
    channel.receive_reservation_token = 0u;

    channel.waiter_count = PROSENJIT_IPC_CAPACITY + 1u;
    if (ipc_channel_send(&channel, 0, 0) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_receive(&channel, 0, 0, &received) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_wait(&channel, synthetic) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_cancel_waiter(&channel, synthetic) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_cancel_waiter_preflight(&channel, synthetic) !=
            PROSENJIT_IPC_EINVAL ||
        ipc_channel_wake_one(&channel) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_count(&channel) != 0u)
        return -2;

    channel.waiter_count = 0u;
    if (ipc_channel_cancel_waiter_preflight(&channel, synthetic) !=
        PROSENJIT_IPC_EEMPTY)
        return -3;

    /*
     * Each registered waiter must be backed by one object reference in
     * addition to the channel's owner reference. Reject an under-pinned
     * channel before inspecting any waiter pointer or mutating its queue.
     */
    channel.waiters[0] = synthetic;
    channel.waiter_count = 1u;
    channel.object.refcount = 1u;
    if (ipc_channel_send(&channel, 0, 0) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_cancel_waiter_preflight(&channel, synthetic) !=
            PROSENJIT_IPC_EINVAL ||
        channel.waiter_count != 1u || channel.waiters[0] != synthetic ||
        channel.object.refcount != 1u)
        return -18;
    channel.object.refcount = 2u;
    channel.waiter_count = 0u;
    channel.waiters[0] = 0;
    /* Restore the standalone owner-only fixture before reservation tests. */
    channel.object.refcount = 1u;

    channel.waiters[0] = synthetic;
    channel.waiter_count = 1u;
    channel.count = 1u;
    channel.tail = (channel.head + 1u) % PROSENJIT_IPC_CAPACITY;
    channel.messages[channel.head].length = 0u;
    if (ipc_channel_send(&channel, 0, 0) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_receive(&channel, 0, 0, &received) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_count(&channel) != 0u ||
        ipc_channel_wait(&channel, synthetic) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_cancel_waiter(&channel, synthetic) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_wake_one(&channel) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_cancel_waiter_preflight(&channel, synthetic) !=
            PROSENJIT_IPC_EINVAL)
        return -4;
    channel.count = 0u;
    channel.tail = channel.head;
    channel.messages[channel.head].length = 0u;

    channel.waiters[1] = synthetic;
    channel.waiter_count = 2u;
    if (ipc_channel_cancel_waiter_preflight(&channel, synthetic) !=
        PROSENJIT_IPC_EINVAL)
        return -5;

    channel.waiters[1] = 0;
    channel.waiter_count = 0u;
    if (ipc_channel_cancel_waiter_preflight(&channel, synthetic) !=
        PROSENJIT_IPC_EINVAL)
        return -6;

    channel.waiters[0] = 0;
    if (ipc_channel_cancel_waiter_preflight(&channel, synthetic) !=
        PROSENJIT_IPC_EEMPTY)
        return -7;

    /*
     * A corrupted message length must be rejected before copying, publishing
     * length_out, or consuming the queued slot.
     */
    uint32_t original_head = channel.head;
    received = 0xA5A5A5A5u;
    channel.count = 1u;
    channel.tail = (channel.head + 1u) % PROSENJIT_IPC_CAPACITY;
    channel.messages[channel.head].length =
        PROSENJIT_IPC_MESSAGE_MAX + 1u;
    if (ipc_channel_receive(&channel, 0, 0, &received) !=
            PROSENJIT_IPC_EINVAL ||
        channel.count != 1u || channel.head != original_head ||
        received != 0xA5A5A5A5u)
        return -8;

    channel.count = 0u;
    channel.tail = channel.head;
    channel.messages[channel.head].length = 0u;

    /* Copy-out failure can cancel a reservation without losing the message. */
    const uint8_t payload[3] = {0x31u, 0x52u, 0x73u};
    uint8_t staged[3] = {0u, 0u, 0u};
    uint32_t staged_length = 0u;
    uint64_t token = 0u;
    if (ipc_channel_send(&channel, payload, sizeof(payload)) !=
            PROSENJIT_IPC_OK)
        return -130;
    if (ipc_channel_receive_reserve(&channel, staged, sizeof(staged),
                                    &staged_length, &token) !=
            PROSENJIT_IPC_OK)
        return -131;
    if (token == 0u)
        return -1321;
    if (staged_length != sizeof(payload))
        return -1322;
    if (staged[0] != payload[0] || staged[1] != payload[1] ||
        staged[2] != payload[2])
        return -1323;
    if (channel.count != 1u)
        return -1324;
    if (channel.object.refcount != 2u)
        return -1325;
    if (ipc_channel_receive(&channel, staged, sizeof(staged),
                            &staged_length) != PROSENJIT_IPC_EBUSY)
        return -133;
    if (ipc_channel_receive_cancel(&channel, token) != PROSENJIT_IPC_OK ||
        channel.object.refcount != 1u ||
        ipc_channel_receive_commit(&channel, token) != PROSENJIT_IPC_EINVAL ||
        channel.count != 1u)
        return -14;

    token = 0u;
    uint64_t duplicate_token = 0u;
    if (ipc_channel_receive_reserve(&channel, staged, sizeof(staged),
                                    &staged_length, &token) !=
            PROSENJIT_IPC_OK ||
        ipc_channel_receive_reserve(&channel, staged, sizeof(staged),
                                    &staged_length, &duplicate_token) !=
            PROSENJIT_IPC_EBUSY ||
        channel.object.refcount != 2u ||
        token <= 1u ||
        ipc_channel_receive_commit(&channel, token - 1u) !=
            PROSENJIT_IPC_EINVAL ||
        ipc_channel_receive_cancel(&channel, token - 1u) !=
            PROSENJIT_IPC_EINVAL ||
        channel.count != 1u || channel.receive_reserved != 1u ||
        ipc_channel_receive_commit(&channel, token) != PROSENJIT_IPC_OK ||
        channel.count != 0u || channel.receive_reserved != 0u ||
        channel.object.refcount != 1u)
        return -15;
    return 0;
}
