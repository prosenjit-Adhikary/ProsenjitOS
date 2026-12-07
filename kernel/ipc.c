#include "ipc.h"
#include "thread.h"

/*
 * Prevent the local timer interrupt from scheduling another thread while
 * this CPU owns the channel lock.  The atomic flag still serializes access
 * between CPUs; restoring only IF preserves callers that entered with IRQs
 * already disabled.
 */
static int ipc_destroy_finalize_probe;

static void ipc_destroy_finalize_probe_callback(
    struct pros_object *object, void *context)
{
    struct pros_ipc_channel *channel =
        (struct pros_ipc_channel *)context;
    (void)object;
    /* This re-enters the channel lock; it must be available at dispatch. */
    ipc_destroy_finalize_probe =
        (channel && ipc_channel_count(channel) == 0u) ? 1 : -1;
}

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

static int ipc_channel_state_valid(const struct pros_ipc_channel *channel,
                                    int allow_revoked) {
    if (!channel || channel->object.type != PROS_OBJECT_IPC ||
        (allow_revoked
             ? (channel->object.flags & ~PROS_OBJECT_FLAG_REVOKED) != 0u
             : channel->object.flags != 0u) ||
        channel->object.refcount == 0u ||
        channel->head >= PROSENJIT_IPC_CAPACITY ||
        channel->tail >= PROSENJIT_IPC_CAPACITY ||
        channel->count > PROSENJIT_IPC_CAPACITY ||
        channel->waiter_count > PROSENJIT_IPC_CAPACITY)
        return 0;

    for (uint32_t i = 0u; i < PROSENJIT_IPC_CAPACITY; ++i) {
        if (channel->messages[i].length > PROSENJIT_IPC_MESSAGE_MAX)
            return 0;
        if (i < channel->waiter_count) {
            struct pros_wait_registration_link *link = channel->waiters[i];
            struct pros_thread *thread =
                (link && link->registration) ? link->registration->thread : 0;
            if (!thread ||
                !pros_wait_registration_link_valid(link, thread,
                    thread->wait_generation, PROS_THREAD_WAIT_IPC, channel) ||
                thread->state != PROS_THREAD_BLOCKED ||
                thread->wait_kind != PROS_THREAD_WAIT_IPC ||
                thread->wait_channel != channel ||
                !thread_ipc_wait_ops_match(thread) || !thread->wait_ops ||
                !thread->wait_ops->validate || !thread->wait_ops->retry ||
                !thread->wait_ops->cancel)
                return 0;
        } else if (channel->waiters[i]) {
            return 0;
        }
    }
    return 1;
}

static int ipc_channel_valid(const struct pros_ipc_channel *channel) {
    return ipc_channel_state_valid(channel, 0);
}

static int ipc_waiter_tuple_valid(const struct pros_ipc_channel *channel,
                                  const struct pros_thread *thread) {
    return channel && thread && thread->state == PROS_THREAD_BLOCKED &&
           thread->wait_kind == PROS_THREAD_WAIT_IPC &&
           thread->wait_channel == channel &&
           pros_wait_registration_has_link(&thread->wait_registration, thread,
               thread->wait_generation, PROS_THREAD_WAIT_IPC, channel) &&
           thread_ipc_wait_ops_match(thread) && thread->wait_ops &&
           thread->wait_ops->validate && thread->wait_ops->retry &&
           thread->wait_ops->cancel;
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

/*
 * Caller holds the channel lock and has already validated the channel.
 * Waking a waiter resumes it with a revoked channel; the caller must quiesce
 * those registration-link users before reclaiming the channel storage.
 */
static int ipc_channel_drain_revoked_locked(struct pros_ipc_channel *channel) {
    while (channel->waiter_count != 0u) {
        struct pros_wait_registration_link *link = channel->waiters[0];
        struct pros_thread *thread =
            (link && link->registration) ? link->registration->thread : 0;
        if (!ipc_waiter_tuple_valid(channel, thread) ||
            !pros_wait_registration_link_valid(link, thread,
                thread ? thread->wait_generation : 0u,
                PROS_THREAD_WAIT_IPC, channel) ||
            thread_wake_from_wait_owner_outcome(
                thread, PROS_THREAD_WAIT_IPC, channel,
                PROS_WAIT_OUTCOME_REVOKED) != 0)
            return PROSENJIT_IPC_EBUSY;
        for (uint32_t i = 1u; i < channel->waiter_count; ++i)
            channel->waiters[i - 1u] = channel->waiters[i];
        --channel->waiter_count;
        channel->waiters[channel->waiter_count] = 0;
        if (thread_wait_registration_unpin(thread, PROS_THREAD_WAIT_IPC,
                                           channel) != 0 ||
            object_release(&channel->object) != 0)
            return PROSENJIT_IPC_EBUSY;
    }

    channel->head = 0u;
    channel->tail = 0u;
    channel->count = 0u;
    for (uint32_t i = 0u; i < PROSENJIT_IPC_CAPACITY; ++i) {
        channel->messages[i].length = 0u;
        for (uint32_t j = 0u; j < PROSENJIT_IPC_MESSAGE_MAX; ++j)
            channel->messages[i].data[j] = 0u;
    }
    return PROSENJIT_IPC_OK;
}

int ipc_channel_revoke(struct pros_ipc_channel *channel) {
    if (!channel)
        return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_state_valid(channel, 1)) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->object.flags == 0u &&
        object_revoke_all(&channel->object) != 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    int rc = ipc_channel_drain_revoked_locked(channel);
    ipc_unlock(channel, irq_flags);
    return rc;
}

/*
 * Destroy is an owner operation: the channel must be empty, have no waiters,
 * and have no outstanding handle references. The caller retains the storage
 * until this function returns successfully.
 */
int ipc_channel_destroy(struct pros_ipc_channel *channel) {
    struct pros_object_finalize_event finalize = {0, 0, 0};
    if (!channel)
        return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_state_valid(channel, 1)) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    int revoked =
        (channel->object.flags & PROS_OBJECT_FLAG_REVOKED) != 0u;
    if (!revoked && (channel->count != 0u ||
                     channel->waiter_count != 0u ||
                     channel->head != channel->tail)) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EBUSY;
    }

    if (revoked) {
        if (ipc_channel_drain_revoked_locked(channel) != PROSENJIT_IPC_OK) {
            ipc_unlock(channel, irq_flags);
            return PROSENJIT_IPC_EBUSY;
        }
    } else {
        for (uint32_t i = 0u; i < PROSENJIT_IPC_CAPACITY; ++i) {
            if (channel->waiters[i] || channel->messages[i].length != 0u) {
                ipc_unlock(channel, irq_flags);
                return PROSENJIT_IPC_EBUSY;
            }
        }
    }
    /*
     * Detach the final object reference while the channel is locked, but
     * defer its finalizer until after the channel lock is released. A
     * finalizer may free channel storage, so no channel access is legal
     * after dispatch.
     */
    if (object_release_owner_deferred(&channel->object, &finalize) != 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EBUSY;
    }

    channel->head = 0u;
    channel->tail = 0u;
    channel->count = 0u;
    channel->waiter_count = 0u;
    for (uint32_t i = 0u; i < PROSENJIT_IPC_CAPACITY; ++i) {
        channel->messages[i].length = 0u;
        channel->waiters[i] = 0;
    }
    ipc_unlock(channel, irq_flags);
    object_finalize_dispatch(&finalize);
    return PROSENJIT_IPC_OK;
}

int ipc_channel_send(struct pros_ipc_channel *channel,
                     const void *data, uint32_t length) {
    if (!channel) return PROSENJIT_IPC_EINVAL;
    if (length > PROSENJIT_IPC_MESSAGE_MAX) return PROSENJIT_IPC_EMSGSIZE;
    if (length != 0u && !data) return PROSENJIT_IPC_EINVAL;

    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel)) {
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
     * removing a receiver waiter are one atomic state transition.  The
     * wake path does not touch IPC state, so it is safe to run here.
     */
    if (channel->waiter_count != 0) {
        struct pros_wait_registration_link *link = channel->waiters[0];
        struct pros_thread *thread =
            (link && link->registration) ? link->registration->thread : 0;
        if (ipc_waiter_tuple_valid(channel, thread) &&
            pros_wait_registration_link_valid(link, thread,
                thread ? thread->wait_generation : 0u,
                PROS_THREAD_WAIT_IPC, channel) &&
            thread_wake_from_wait_owner_outcome(
                thread, PROS_THREAD_WAIT_IPC, channel,
                PROS_WAIT_OUTCOME_SIGNALED) == 0) {
            for (uint32_t i = 1; i < channel->waiter_count; ++i)
                channel->waiters[i - 1] = channel->waiters[i];
            --channel->waiter_count;
            channel->waiters[channel->waiter_count] = 0;
            if (thread_wait_registration_unpin(thread, PROS_THREAD_WAIT_IPC,
                                               channel) != 0 ||
                object_release(&channel->object) != 0) {
                ipc_unlock(channel, irq_flags);
                return PROSENJIT_IPC_EINVAL;
            }
        }
    }
    ipc_unlock(channel, irq_flags);
    return PROSENJIT_IPC_OK;
}

int ipc_channel_receive(struct pros_ipc_channel *channel,
                        void *data, uint32_t capacity,
                        uint32_t *length_out) {
    if (!channel || !length_out)
        return PROSENJIT_IPC_EINVAL;

    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel)) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->count == 0u) {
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

uint32_t ipc_channel_count(struct pros_ipc_channel *channel) {
    if (!channel) return 0u;
    uint64_t irq_flags = ipc_lock(channel);
    uint32_t count = ipc_channel_valid(channel) ? channel->count : 0u;
    ipc_unlock(channel, irq_flags);
    return count;
}

uint32_t ipc_channel_capacity(const struct pros_ipc_channel *channel) {
    return channel ? PROSENJIT_IPC_CAPACITY : 0;
}

int ipc_channel_wait(struct pros_ipc_channel *channel, struct pros_thread *thread) {
    if (!channel || !thread)
        return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel) || thread_current() != thread) {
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
        struct pros_wait_registration_link *link = channel->waiters[i];
        if (link && link->registration &&
            link->registration->thread == thread) {
            ipc_unlock(channel, irq_flags);
            return PROSENJIT_IPC_EINVAL;
        }
    }
    if (object_retain(&channel->object) != 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (thread_block(channel) != 0) {
        (void)object_release(&channel->object);
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    channel->waiters[channel->waiter_count] =
        pros_wait_registration_find_link(&thread->wait_registration,
                                         PROS_THREAD_WAIT_IPC, channel);
    if (!channel->waiters[channel->waiter_count]) {
        /*
         * thread_block() has already attached the typed IPC link. A missing
         * node is an internal registration invariant failure; fail closed
         * without publishing a raw thread pointer into the channel queue.
         */
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    ++channel->waiter_count;
    ipc_unlock(channel, irq_flags);
    return PROSENJIT_IPC_OK;
}

/*
 * Read-only gate used by process termination before mutating any thread or
 * run-queue state. On this UP scheduler a valid blocked waiter must occur
 * exactly once in the channel's bounded waiter array.
 */
/*
 * Caller holds channel->lock. Validate exact single-owner membership without
 * recursively acquiring the channel lock; this is the future per-link
 * operation boundary. The public wrapper below preserves the legacy API.
 */
static int ipc_channel_waiter_valid_locked(
    struct pros_ipc_channel *channel, struct pros_thread *thread)
{
    if (!channel || !thread)
        return 0;
    uint32_t matches = 0u;
    int valid = ipc_channel_valid(channel);
    if (valid) {
        for (uint32_t i = 0u; i < channel->waiter_count; ++i) {
            struct pros_wait_registration_link *link = channel->waiters[i];
            struct pros_thread *waiter =
                (link && link->registration) ? link->registration->thread : 0;
            if (!ipc_waiter_tuple_valid(channel, waiter) ||
                !pros_wait_registration_link_valid(link, waiter,
                    waiter ? waiter->wait_generation : 0u,
                    PROS_THREAD_WAIT_IPC, channel)) {
                valid = 0;
                break;
            }
            for (uint32_t j = i + 1u; j < channel->waiter_count; ++j) {
                if (channel->waiters[j] &&
                    channel->waiters[j]->registration &&
                    channel->waiters[j]->registration->thread == waiter) {
                    valid = 0;
                    break;
                }
            }
            if (!valid) break;
            if (waiter == thread) ++matches;
        }
    }
    return valid && matches == 1u &&
           thread->state == PROS_THREAD_BLOCKED &&
           thread->wait_kind == PROS_THREAD_WAIT_IPC &&
           thread->wait_channel == channel &&
           thread_ipc_wait_ops_match(thread) && thread->wait_ops &&
           thread->wait_ops->validate && thread->wait_ops->retry &&
           thread->wait_ops->cancel;
}

int ipc_channel_waiter_valid(struct pros_ipc_channel *channel,
                             struct pros_thread *thread)
{
    if (!channel || !thread)
        return 0;
    uint64_t irq_flags = ipc_lock(channel);
    int valid = ipc_channel_waiter_valid_locked(channel, thread);
    ipc_unlock(channel, irq_flags);
    return valid;
}

/* Caller holds channel->lock; all queue/reference changes stay atomic. */
static int ipc_channel_cancel_waiter_locked(
    struct pros_ipc_channel *channel, struct pros_thread *thread)
{
    if (!ipc_channel_valid(channel))
        return PROSENJIT_IPC_EINVAL;
    for (uint32_t i = 0u; i < channel->waiter_count; ++i) {
        struct pros_wait_registration_link *link = channel->waiters[i];
        if (!link || !link->registration ||
            link->registration->thread != thread)
            continue;
        if (!ipc_waiter_tuple_valid(channel, thread))
            return PROSENJIT_IPC_EINVAL;
        /*
         * Retire the typed owner while still holding the channel lock. If
         * this fails, leave queue membership untouched so teardown/wake can
         * diagnose the inconsistent registration instead of hiding it.
         */
        if (thread_retire_wait_from_owner(thread, PROS_THREAD_WAIT_IPC,
                                          channel) != 0)
            return PROSENJIT_IPC_EINVAL;
        for (uint32_t j = i + 1u; j < channel->waiter_count; ++j)
            channel->waiters[j - 1u] = channel->waiters[j];
        --channel->waiter_count;
        channel->waiters[channel->waiter_count] = 0;
        int unpin_rc = thread_wait_registration_unpin(
            thread, PROS_THREAD_WAIT_IPC, channel);
        int release_rc = unpin_rc == 0 ? object_release(&channel->object) : -1;
        return unpin_rc == 0 && release_rc == 0 ?
            PROSENJIT_IPC_OK : PROSENJIT_IPC_EINVAL;
    }
    return PROSENJIT_IPC_EEMPTY;
}

int ipc_channel_cancel_waiter(struct pros_ipc_channel *channel,
                              struct pros_thread *thread)
{
    if (!channel || !thread)
        return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    int rc = ipc_channel_cancel_waiter_locked(channel, thread);
    ipc_unlock(channel, irq_flags);
    return rc;
}

/* Caller holds channel->lock. A wake only notifies; receive consumes the message. */
static int ipc_channel_wake_one_locked(struct pros_ipc_channel *channel)
{
    if (!ipc_channel_valid(channel))
        return PROSENJIT_IPC_EINVAL;
    if (channel->waiter_count == 0u || channel->count == 0u)
        return PROSENJIT_IPC_EEMPTY;
    struct pros_wait_registration_link *link = channel->waiters[0];
    struct pros_thread *thread =
        (link && link->registration) ? link->registration->thread : 0;
    if (!ipc_waiter_tuple_valid(channel, thread) ||
        !pros_wait_registration_link_valid(link, thread,
            thread ? thread->wait_generation : 0u,
            PROS_THREAD_WAIT_IPC, channel))
        return PROSENJIT_IPC_EINVAL;
    int rc = thread_wake_from_wait_owner_outcome(
        thread, PROS_THREAD_WAIT_IPC, channel,
        PROS_WAIT_OUTCOME_SIGNALED);
    if (rc == 0) {
        for (uint32_t i = 1u; i < channel->waiter_count; ++i)
            channel->waiters[i - 1u] = channel->waiters[i];
        --channel->waiter_count;
        channel->waiters[channel->waiter_count] = 0;
        if (thread_wait_registration_unpin(thread, PROS_THREAD_WAIT_IPC,
                                           channel) != 0 ||
            object_release(&channel->object) != 0)
            rc = -1;
    }
    return rc == 0 ? PROSENJIT_IPC_OK : PROSENJIT_IPC_EINVAL;
}

int ipc_channel_wake_one(struct pros_ipc_channel *channel)
{
    if (!channel)
        return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    int rc = ipc_channel_wake_one_locked(channel);
    ipc_unlock(channel, irq_flags);
    return rc;
}


static struct pros_wait_registration_link *ipc_selftest_waiter_link(
    struct pros_thread *thread, struct pros_ipc_channel *channel)
{
    return thread ? pros_wait_registration_find_link(
        &thread->wait_registration, PROS_THREAD_WAIT_IPC, channel) : 0;
}

/*
 * Regression for owner lifetime and post-destroy rejection. The storage is
 * static because the channel is a refcounted object with an explicit owner.
 */
int ipc_channel_selftest(void) {
    static struct pros_ipc_channel channel;
    static struct pros_handle_table handles;
    static struct pros_thread fake_waiter;
    static struct pros_wait_registration_link invalid_waiter_link;
    static const uint8_t message[] = { 0x51u, 0x52u, 0x53u };
    uint8_t received[sizeof(message)] = {0};
    uint32_t received_length = 0u;
    uint32_t completion_outcome = PROS_WAIT_OUTCOME_NONE;
    uint64_t handle;

    /*
     * fake_waiter is static test storage rather than a descriptor produced by
     * thread_init(). Establish its empty registration and completion baseline
     * before the first IPC wait; later test phases reuse the retired record.
     */
    pros_wait_registration_init_empty(&fake_waiter.wait_registration);
    fake_waiter.wait_generation = 0u;
    fake_waiter.wait_registration_pins = 0u;
    fake_waiter.wait_pin_kind = PROS_THREAD_WAIT_NONE;
    fake_waiter.wait_pin_owner = 0;
    fake_waiter.wait_kind = PROS_THREAD_WAIT_NONE;
    fake_waiter.wait_channel = 0;
    fake_waiter.wait_ops = 0;
    if (pros_wait_completion_init(&fake_waiter.wait_completion, 1u) != 0)
        return -1;

    if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK)
        return -1;
    handle_table_init(&handles);
    handle = handle_alloc(&handles, &channel.object,
                          PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE);
    if (handle == PROSENJIT_HANDLE_INVALID ||
        channel.object.refcount != 2u ||
        ipc_channel_destroy(&channel) != PROSENJIT_IPC_EBUSY ||
        channel.object.refcount != 2u)
        return -2;
    if (handle_close(&handles, handle) != 0 ||
        channel.object.refcount != 1u)
        return -3;

    if (ipc_channel_send(&channel, message, sizeof(message)) !=
            PROSENJIT_IPC_OK ||
        ipc_channel_count(&channel) != 1u ||
        ipc_channel_destroy(&channel) != PROSENJIT_IPC_EBUSY)
        return -4;
    if (ipc_channel_receive(&channel, received, sizeof(received),
                            &received_length) != PROSENJIT_IPC_OK ||
        received_length != sizeof(message) ||
        received[0] != message[0] || received[1] != message[1] ||
        received[2] != message[2] || ipc_channel_count(&channel) != 0u)
        return -5;

    channel.messages[0].length = PROSENJIT_IPC_MESSAGE_MAX + 1u;
    if (ipc_channel_destroy(&channel) != PROSENJIT_IPC_EINVAL ||
        channel.object.refcount != 1u)
        return -6;
    channel.messages[0].length = 0u;
    channel.waiters[0] = &invalid_waiter_link;
    if (ipc_channel_destroy(&channel) != PROSENJIT_IPC_EINVAL ||
        channel.object.refcount != 1u)
        return -7;
    channel.waiters[0] = 0;
    channel.waiter_count = 1u;
    channel.waiters[0] = &invalid_waiter_link;
    if (ipc_channel_destroy(&channel) != PROSENJIT_IPC_EINVAL ||
        channel.object.refcount != 1u)
        return -8;
    channel.waiter_count = 0u;
    channel.waiters[0] = 0;

    if (object_set_finalizer(&channel.object,
            ipc_destroy_finalize_probe_callback, &channel) != 0)
        return -9;
    ipc_destroy_finalize_probe = 0;
    if (ipc_channel_destroy(&channel) != PROSENJIT_IPC_OK ||
        ipc_destroy_finalize_probe != 1 ||
        channel.object.type != PROS_OBJECT_NONE ||
        channel.object.refcount != 0u ||
        ipc_channel_send(&channel, message, sizeof(message)) !=
            PROSENJIT_IPC_EINVAL ||
        ipc_channel_destroy(&channel) != PROSENJIT_IPC_EINVAL)
        return -9;

    /* A revoked channel rejects use, wakes waiters, and remains destroyable. */
    if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK)
        return -10;
    handle_table_init(&handles);
    uint64_t revoked_handle = handle_alloc(
        &handles, &channel.object,
        PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE);
    if (revoked_handle == PROSENJIT_HANDLE_INVALID ||
        ipc_channel_send(&channel, message, sizeof(message)) !=
            PROSENJIT_IPC_OK)
        return -11;

    /*
     * Use a blocked kernel waiter so the wake path is exercised without
     * depending on a user process or a synthetic user interrupt frame.
     * The test owns the otherwise-empty run queue and drains its one entry.
     */
    fake_waiter.process = 0;
    fake_waiter.owner_kind = PROS_THREAD_OWNER_KERNEL;
    fake_waiter.state = PROS_THREAD_BLOCKED;
    fake_waiter.blocked_syscall = 0u;
    fake_waiter.interrupt_frame = 0;
    fake_waiter.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    fake_waiter.wait_channel = 0;
    fake_waiter.wait_kind = PROS_THREAD_WAIT_NONE;
    fake_waiter.wait_ops = 0;
    fake_waiter.next = 0;
    fake_waiter.prev = 0;
    if (object_retain(&channel.object) != 0)
        return -11;
    if (thread_register_ipc_wait(&fake_waiter, &channel) != 0) {
        (void)object_release(&channel.object);
        return -11;
    }
    if (channel.object.refcount != 3u ||
        fake_waiter.wait_registration.references != 2u ||
        fake_waiter.wait_registration.link_count != 1u)
        return -11;
    channel.waiters[0] =
        ipc_selftest_waiter_link(&fake_waiter, &channel);
    channel.waiter_count = 1u;
    if (!channel.waiters[0] ||
        !pros_wait_registration_link_valid(channel.waiters[0], &fake_waiter,
            fake_waiter.wait_generation, PROS_THREAD_WAIT_IPC, &channel))
        return -11;

    if (ipc_channel_destroy(&channel) != PROSENJIT_IPC_EBUSY)
        return -11;
    uint64_t saved_link_generation = channel.waiters[0]->generation;
    channel.waiters[0]->generation = saved_link_generation + 1u;
    if (ipc_channel_waiter_valid(&channel, &fake_waiter))
        return -11;
    channel.waiters[0]->generation = saved_link_generation;
    if (!ipc_channel_waiter_valid(&channel, &fake_waiter) ||
        ipc_channel_revoke(&channel) != PROSENJIT_IPC_OK ||
        ipc_channel_send(&channel, message, sizeof(message)) !=
            PROSENJIT_IPC_EINVAL ||
        channel.count != 0u || channel.head != channel.tail ||
        channel.waiter_count != 0u || channel.waiters[0] != 0 ||
        fake_waiter.state != PROS_THREAD_READY ||
        fake_waiter.wait_channel != 0 ||
        fake_waiter.wait_kind != PROS_THREAD_WAIT_NONE ||
        fake_waiter.wait_ops != 0 ||
        pros_wait_completion_read(&fake_waiter.wait_completion,
                                  &completion_outcome, 0) != 1 ||
        completion_outcome != PROS_WAIT_OUTCOME_REVOKED ||
        channel.object.refcount != 2u ||
        !pros_wait_registration_idle(&fake_waiter.wait_registration) ||
        !thread_is_queued(&fake_waiter) ||
        thread_remove_queued(&fake_waiter) != 0 ||
        ipc_channel_destroy(&channel) != PROSENJIT_IPC_EBUSY ||
        handle_close(&handles, revoked_handle) != 0 ||
        ipc_channel_destroy(&channel) != PROSENJIT_IPC_OK ||
        channel.object.type != PROS_OBJECT_NONE ||
        channel.object.refcount != 0u)
        return -12;

    fake_waiter.state = PROS_THREAD_DEAD;
    fake_waiter.owner_kind = PROS_THREAD_OWNER_PROCESS;
    fake_waiter.wait_channel = 0;

    /*
     * Explicit cancellation must retire typed metadata while preserving the
     * BLOCKED scheduler state. A second cancellation must not find a stale
     * owner-queue entry or clear an unrelated registration.
     */
    if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK)
        return -13;
    fake_waiter.state = PROS_THREAD_BLOCKED;
    fake_waiter.wait_kind = PROS_THREAD_WAIT_NONE;
    fake_waiter.wait_channel = 0;
    fake_waiter.wait_ops = 0;
    fake_waiter.blocked_syscall = 0u;
    fake_waiter.next = 0;
    fake_waiter.prev = 0;
    if (object_retain(&channel.object) != 0)
        return -14;
    if (thread_register_ipc_wait(&fake_waiter, &channel) != 0) {
        (void)object_release(&channel.object);
        return -14;
    }
    if (channel.object.refcount != 2u ||
        fake_waiter.wait_registration.references != 2u ||
        fake_waiter.wait_registration.link_count != 1u)
        return -14;
    channel.waiters[0] =
        ipc_selftest_waiter_link(&fake_waiter, &channel);
    channel.waiter_count = 1u;

    /* The termination preflight helper must validate the complete IPC tuple. */
    if (!ipc_channel_waiter_valid(&channel, &fake_waiter))
        return -14;
    uint32_t saved_wait_kind = fake_waiter.wait_kind;
    const struct pros_thread_wait_ops *saved_ops_for_valid =
        fake_waiter.wait_ops;
    fake_waiter.wait_kind = PROS_THREAD_WAIT_EVENT;
    if (ipc_channel_waiter_valid(&channel, &fake_waiter)) {
        fake_waiter.wait_kind = saved_wait_kind;
        return -14;
    }
    fake_waiter.wait_kind = saved_wait_kind;
    fake_waiter.wait_ops = 0;
    if (ipc_channel_waiter_valid(&channel, &fake_waiter)) {
        fake_waiter.wait_ops = saved_ops_for_valid;
        return -14;
    }
    fake_waiter.wait_ops = saved_ops_for_valid;
    if (!ipc_channel_waiter_valid(&channel, &fake_waiter))
        return -14;

    /* A non-NULL but incomplete operations table is not a valid waiter. */
    struct pros_thread_wait_ops malformed_ops = *saved_ops_for_valid;
    malformed_ops.retry = 0;
    fake_waiter.wait_ops = &malformed_ops;
    if (ipc_channel_waiter_valid(&channel, &fake_waiter)) {
        fake_waiter.wait_ops = saved_ops_for_valid;
        return -14;
    }
    fake_waiter.wait_ops = saved_ops_for_valid;

    /*
     * Corrupt only the typed metadata to prove cancellation fails closed:
     * it must not detach the queue entry when the owner tuple is incomplete.
     */
    const struct pros_thread_wait_ops *saved_wait_ops = fake_waiter.wait_ops;
    fake_waiter.wait_ops = 0;
    if (ipc_channel_cancel_waiter(&channel, &fake_waiter) !=
            PROSENJIT_IPC_EINVAL ||
        fake_waiter.state != PROS_THREAD_BLOCKED ||
        fake_waiter.wait_kind != PROS_THREAD_WAIT_IPC ||
        fake_waiter.wait_channel != &channel ||
        fake_waiter.wait_ops != 0 ||
        channel.waiter_count != 1u || channel.waiters[0] != ipc_selftest_waiter_link(&fake_waiter, &channel)) {
        fake_waiter.wait_ops = saved_wait_ops;
        return -15;
    }
    fake_waiter.wait_ops = saved_wait_ops;

    /* Incomplete callbacks must not retire or detach a live IPC waiter. */
    struct pros_thread_wait_ops malformed_cancel_ops = *saved_wait_ops;
    malformed_cancel_ops.cancel = 0;
    fake_waiter.wait_ops = &malformed_cancel_ops;
    if (ipc_channel_cancel_waiter(&channel, &fake_waiter) !=
            PROSENJIT_IPC_EINVAL ||
        fake_waiter.state != PROS_THREAD_BLOCKED ||
        fake_waiter.wait_kind != PROS_THREAD_WAIT_IPC ||
        fake_waiter.wait_channel != &channel ||
        fake_waiter.wait_ops != &malformed_cancel_ops ||
        channel.waiter_count != 1u ||
        channel.waiters[0] != ipc_selftest_waiter_link(&fake_waiter, &channel)) {
        fake_waiter.wait_ops = saved_wait_ops;
        return -15;
    }
    fake_waiter.wait_ops = saved_wait_ops;

    /* A complete but foreign backend must not wake or retire this IPC wait. */
    struct pros_thread_wait_ops foreign_ops = *saved_wait_ops;
    fake_waiter.wait_ops = &foreign_ops;
    if (ipc_channel_waiter_valid(&channel, &fake_waiter) ||
        ipc_channel_cancel_waiter(&channel, &fake_waiter) !=
            PROSENJIT_IPC_EINVAL ||
        fake_waiter.state != PROS_THREAD_BLOCKED ||
        fake_waiter.wait_kind != PROS_THREAD_WAIT_IPC ||
        fake_waiter.wait_channel != &channel ||
        channel.waiter_count != 1u ||
        channel.waiters[0] != ipc_selftest_waiter_link(&fake_waiter, &channel)) {
        fake_waiter.wait_ops = saved_wait_ops;
        return -15;
    }
    fake_waiter.wait_ops = saved_wait_ops;

    if (ipc_channel_cancel_waiter(&channel, &fake_waiter) !=
            PROSENJIT_IPC_OK ||
        fake_waiter.state != PROS_THREAD_BLOCKED ||
        fake_waiter.wait_kind != PROS_THREAD_WAIT_NONE ||
        fake_waiter.wait_channel != 0 ||
        fake_waiter.wait_ops != 0 ||
        pros_wait_completion_read(&fake_waiter.wait_completion,
                                  &completion_outcome, 0) != 1 ||
        completion_outcome != PROS_WAIT_OUTCOME_CANCELLED ||
        channel.object.refcount != 1u ||
        !pros_wait_registration_idle(&fake_waiter.wait_registration) ||
        channel.waiter_count != 0u || channel.waiters[0] != 0 ||
        ipc_channel_cancel_waiter(&channel, &fake_waiter) !=
            PROSENJIT_IPC_EEMPTY ||
        ipc_channel_destroy(&channel) != PROSENJIT_IPC_OK)
        return -16;

    fake_waiter.state = PROS_THREAD_DEAD;
    fake_waiter.owner_kind = PROS_THREAD_OWNER_PROCESS;

    /*
     * A published IPC message must survive a failed scheduler enqueue.
     * The waiter remains registered and BLOCKED; a later retry publishes
     * the same wake and only then detaches the owner queue entry.
     */
    if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK)
        return -17;
    fake_waiter.process = 0;
    fake_waiter.owner_kind = PROS_THREAD_OWNER_KERNEL;
    fake_waiter.state = PROS_THREAD_BLOCKED;
    fake_waiter.wait_kind = PROS_THREAD_WAIT_NONE;
    fake_waiter.wait_channel = 0;
    fake_waiter.wait_ops = 0;
    fake_waiter.blocked_syscall = 0u;
    fake_waiter.next = 0;
    fake_waiter.prev = 0;
    if (object_retain(&channel.object) != 0)
        return -18;
    if (thread_register_ipc_wait(&fake_waiter, &channel) != 0) {
        (void)object_release(&channel.object);
        return -18;
    }
    channel.waiters[0] =
        ipc_selftest_waiter_link(&fake_waiter, &channel);
    channel.waiter_count = 1u;
    thread_test_fail_enqueue_once();
    if (ipc_channel_send(&channel, message, sizeof(message)) !=
            PROSENJIT_IPC_OK ||
        channel.count != 1u || channel.waiter_count != 1u ||
        channel.waiters[0] != ipc_selftest_waiter_link(&fake_waiter, &channel) ||
        fake_waiter.state != PROS_THREAD_BLOCKED ||
        fake_waiter.wait_kind != PROS_THREAD_WAIT_IPC ||
        fake_waiter.wait_channel != &channel ||
        fake_waiter.wait_ops == 0 ||
        thread_is_queued(&fake_waiter))
        return -19;
    if (ipc_channel_wake_one(&channel) != PROSENJIT_IPC_OK ||
        channel.count != 1u || channel.waiter_count != 0u ||
        channel.waiters[0] != 0 ||
        fake_waiter.state != PROS_THREAD_READY ||
        channel.object.refcount != 1u ||
        !pros_wait_registration_idle(&fake_waiter.wait_registration) ||
        fake_waiter.wait_kind != PROS_THREAD_WAIT_NONE ||
        fake_waiter.wait_channel != 0 || fake_waiter.wait_ops != 0 ||
        pros_wait_completion_read(&fake_waiter.wait_completion,
                                  &completion_outcome, 0) != 1 ||
        completion_outcome != PROS_WAIT_OUTCOME_SIGNALED ||
        !thread_is_queued(&fake_waiter) ||
        thread_remove_queued(&fake_waiter) != 0 ||
        ipc_channel_receive(&channel, received, sizeof(received),
                            &received_length) != PROSENJIT_IPC_OK ||
        received_length != sizeof(message) ||
        received[0] != message[0] || received[1] != message[1] ||
        received[2] != message[2] ||
        ipc_channel_destroy(&channel) != PROSENJIT_IPC_OK)
        return -20;

    /*
     * If signal commits but run-queue publication fails, a subsequent
     * cancellation may detach the waiter but must not replace the immutable
     * SIGNALED completion with CANCELLED.
     */
    if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK)
        return -21;
    fake_waiter.state = PROS_THREAD_BLOCKED;
    fake_waiter.wait_kind = PROS_THREAD_WAIT_NONE;
    fake_waiter.wait_channel = 0;
    fake_waiter.wait_ops = 0;
    fake_waiter.next = 0;
    fake_waiter.prev = 0;
    if (object_retain(&channel.object) != 0)
        return -22;
    if (thread_register_ipc_wait(&fake_waiter, &channel) != 0) {
        (void)object_release(&channel.object);
        return -22;
    }
    channel.waiters[0] =
        ipc_selftest_waiter_link(&fake_waiter, &channel);
    channel.waiter_count = 1u;
    thread_test_fail_enqueue_once();
    if (ipc_channel_send(&channel, message, sizeof(message)) !=
            PROSENJIT_IPC_OK ||
        fake_waiter.state != PROS_THREAD_BLOCKED ||
        channel.object.refcount != 2u ||
        fake_waiter.wait_registration.references != 2u ||
        channel.waiter_count != 1u ||
        pros_wait_completion_read(&fake_waiter.wait_completion,
                                  &completion_outcome, 0) != 1 ||
        completion_outcome != PROS_WAIT_OUTCOME_SIGNALED)
        return -23;
    if (ipc_channel_cancel_waiter(&channel, &fake_waiter) !=
            PROSENJIT_IPC_EINVAL ||
        fake_waiter.state != PROS_THREAD_BLOCKED ||
        fake_waiter.wait_kind != PROS_THREAD_WAIT_IPC ||
        fake_waiter.wait_channel != &channel || !fake_waiter.wait_ops ||
        channel.waiter_count != 1u || channel.waiters[0] != ipc_selftest_waiter_link(&fake_waiter, &channel) ||
        pros_wait_completion_read(&fake_waiter.wait_completion,
                                  &completion_outcome, 0) != 1 ||
        completion_outcome != PROS_WAIT_OUTCOME_SIGNALED ||
        ipc_channel_wake_one(&channel) != PROSENJIT_IPC_OK ||
        fake_waiter.state != PROS_THREAD_READY ||
        fake_waiter.wait_kind != PROS_THREAD_WAIT_NONE ||
        fake_waiter.wait_channel != 0 || fake_waiter.wait_ops != 0 ||
        channel.waiter_count != 0u || channel.waiters[0] != 0 ||
        pros_wait_completion_read(&fake_waiter.wait_completion,
                                  &completion_outcome, 0) != 1 ||
        completion_outcome != PROS_WAIT_OUTCOME_SIGNALED ||
        !thread_is_queued(&fake_waiter) ||
        thread_remove_queued(&fake_waiter) != 0 ||
        ipc_channel_receive(&channel, received, sizeof(received),
                            &received_length) != PROSENJIT_IPC_OK ||
        received_length != sizeof(message) ||
        ipc_channel_destroy(&channel) != PROSENJIT_IPC_OK)
        return -24;

    fake_waiter.state = PROS_THREAD_DEAD;
    fake_waiter.owner_kind = PROS_THREAD_OWNER_PROCESS;
    return 0;
}
