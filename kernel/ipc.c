#include "ipc.h"
#include "thread.h"
#include "wait_worker.h"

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

 
struct ipc_deferred_notice {
    struct pros_wait_deferred_reservation reservation;
    struct pros_thread *thread;
    uint64_t generation;
};

static const struct pros_wait_owner_ops ipc_coordinated_wait_ops;
static int ipc_cancel_reservation_retry(
    struct pros_wait_deferred_reservation *reservation);

static int ipc_coordinated_find_locked(
    struct pros_ipc_channel *channel,
    struct pros_thread *thread,
    struct pros_wait_registration_link **link_out)
{
    uint32_t matches = 0u;
    struct pros_wait_registration_link *found = 0;
    if (!channel || !thread)
        return -1;
    for (uint32_t i = 0u; i < channel->waiter_count; ++i) {
        struct pros_wait_registration_link *link = channel->waiters[i];
        if (!link || !link->registration || !link->registration->thread)
            return -1;
        if (link->registration->thread == thread) {
            found = link;
            ++matches;
        }
    }
    if (matches != 1u)
        return -1;
    if (link_out)
        *link_out = found;
    return 0;
}

static int ipc_coordinated_validate_locked(
    const struct pros_wait_registration_link *link)
{
    struct pros_ipc_channel *channel =
        link ? (struct pros_ipc_channel *)link->owner : 0;
    struct pros_thread *thread =
        (link && link->registration) ? link->registration->thread : 0;
    struct pros_wait_registration_link *found = 0;
    if (!channel || !thread || link->ops != &ipc_coordinated_wait_ops ||
        channel->object.type != PROS_OBJECT_IPC ||
        channel->object.refcount == 0u ||
        (channel->object.flags & ~PROS_OBJECT_FLAG_REVOKED) != 0u ||
        channel->waiter_count > PROSENJIT_IPC_CAPACITY ||
        !pros_wait_registration_link_valid(link, thread, link->generation,
            PROS_THREAD_WAIT_IPC, channel) ||
        !link->registration->coordinator_bound ||
        (thread->state != PROS_THREAD_RUNNING &&
         thread->state != PROS_THREAD_BLOCKED) ||
        thread->wait_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_channel || thread->wait_ops ||
        ipc_coordinated_find_locked(channel, thread, &found) != 0 ||
        found != link)
        return -1;
    return 0;
}

static int ipc_coordinated_publish_locked(
    struct pros_wait_registration_link *link)
{
    struct pros_ipc_channel *channel =
        link ? (struct pros_ipc_channel *)link->owner : 0;
    if (!channel || !link->registration ||
        !link->registration->thread ||
        channel->waiter_count >= PROSENJIT_IPC_CAPACITY ||
        !link->linked || link->ops != &ipc_coordinated_wait_ops)
        return -1;
    for (uint32_t i = 0u; i < channel->waiter_count; ++i)
        if (channel->waiters[i] == link ||
            (channel->waiters[i] && channel->waiters[i]->registration &&
             channel->waiters[i]->registration->thread ==
                 link->registration->thread))
            return -1;
    channel->waiters[channel->waiter_count++] = link;
    return 0;
}

static int ipc_coordinated_claim_locked(
    struct pros_wait_registration_link *link, uint32_t outcome)
{
    if (ipc_coordinated_validate_locked(link) != 0)
        return -1;
    return pros_wait_registration_claim_link(link, outcome);
}

static int ipc_commit_notice(struct ipc_deferred_notice *notice)
{
    if (!notice || !notice->thread || notice->generation == 0u)
        return -1;
    for (;;) {
        int rc = thread_wait_worker_commit_pre_retained(
            &notice->reservation, notice->thread, notice->generation);
        if (rc == -4) {
            __asm__ volatile ("pause");
            continue;
        }
        if (rc == 0 || rc == 1 || rc == -2) {
            /*
             * -2 means the queue owns the token but the worker gate failed
             * and quarantined the worker. The IPC message/terminal outcome
             * is already committed, so report the completed owner operation
             * rather than inviting a duplicate send.
             */
            notice->thread = 0;
            notice->generation = 0u;
            return 0;
        }
        /*
         * A hard commit error leaves both the reservation and pre-retained
         * thread pin with this caller. Cancel capacity and drop the pin before
         * returning; the coordinator remains terminal and teardown can still
         * diagnose/drain it without a leaked temporary reference.
         */
        (void)ipc_cancel_reservation_retry(&notice->reservation);
        thread_wait_deferred_release(notice->thread);
        notice->thread = 0;
        notice->generation = 0u;
        return -1;
    }
}

static int ipc_cancel_reservation_retry(
    struct pros_wait_deferred_reservation *reservation)
{
    if (!reservation)
        return -1;
    for (;;) {
        int rc = thread_wait_worker_cancel_reservation(reservation);
        if (rc == -4) {
            __asm__ volatile ("pause");
            continue;
        }
        return rc;
    }
}

/* Caller holds channel->lock; a successful claim transfers a pinned token. */
static int ipc_coordinated_notify_locked(
    struct pros_wait_registration_link *link, uint32_t outcome,
    struct ipc_deferred_notice *notice)
{
    if (!notice || ipc_coordinated_validate_locked(link) != 0)
        return -1;
    notice->reservation.queue = 0;
    notice->reservation.active = 0u;
    notice->thread = 0;
    notice->generation = 0u;
    uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
    if (pros_wait_coordinator_read(&link->registration->coordinator,
            link->generation, &coordinator_state, 0, 0) != 0)
        return -1;
    /*
     * An ARMING waiter will recheck the channel condition before it can
     * transition to BLOCKED. Do not require a worker slot for that case.
     * Likewise, a terminal result already belongs to another notifier.
     */
    if (coordinator_state == PROS_WAIT_COORDINATOR_ARMING ||
        coordinator_state >= PROS_WAIT_COORDINATOR_COMPLETED)
        return 0;
    if (coordinator_state != PROS_WAIT_COORDINATOR_PENDING ||
        thread_wait_worker_reserve(&notice->reservation) != 0)
        return -1;
    struct pros_thread *thread = link->registration->thread;
    /*
     * IPC's spin lock is distinct from the thread-object reference lock, so
     * pin before claiming. A retain failure therefore cannot strand a
     * COMPLETED coordinator without a deferred worker token.
     */
    if (thread_wait_deferred_retain(thread) != 0) {
        (void)ipc_cancel_reservation_retry(&notice->reservation);
        return -1;
    }
    int claimed = ipc_coordinated_claim_locked(link, outcome);
    if (claimed == 0) {
        int cancel_rc = ipc_cancel_reservation_retry(&notice->reservation);
        thread_wait_deferred_release(thread);
        return cancel_rc == 0 ? 0 : -1;
    }
    if (claimed != 1) {
        (void)ipc_cancel_reservation_retry(&notice->reservation);
        thread_wait_deferred_release(thread);
        return -1;
    }
    notice->thread = thread;
    notice->generation = link->generation;
    return 1;
}

static int ipc_coordinated_recheck_locked(
    struct pros_wait_registration_link *link)
{
    struct pros_ipc_channel *channel =
        link ? (struct pros_ipc_channel *)link->owner : 0;
    if (!channel || ipc_coordinated_validate_locked(link) != 0)
        return -1;
    uint32_t outcome =
        (channel->object.flags & PROS_OBJECT_FLAG_REVOKED) ?
            PROS_WAIT_OUTCOME_REVOKED :
        channel->count != 0u ? PROS_WAIT_OUTCOME_SIGNALED :
            PROS_WAIT_OUTCOME_NONE;
    if (outcome == PROS_WAIT_OUTCOME_NONE)
        return 0;
    int rc = ipc_coordinated_claim_locked(link, outcome);
    if (rc == 1)
        return 1;
    uint32_t state = PROS_WAIT_COORDINATOR_EMPTY;
    if (pros_wait_coordinator_read(&link->registration->coordinator,
            link->generation, &state, 0, 0) == 0 &&
        state >= PROS_WAIT_COORDINATOR_COMPLETED)
        return 1;
    return rc < 0 ? -1 : 0;
}

static int ipc_coordinated_retry(struct pros_wait_registration_link *link)
{
    struct pros_ipc_channel *channel =
        link ? (struct pros_ipc_channel *)link->owner : 0;
    struct ipc_deferred_notice notice = { { 0, 0u }, 0, 0u };
    if (!channel)
        return -1;
    uint64_t flags = ipc_lock(channel);
    if (ipc_coordinated_validate_locked(link) != 0) {
        ipc_unlock(channel, flags);
        return -1;
    }
    uint32_t outcome =
        (channel->object.flags & PROS_OBJECT_FLAG_REVOKED) ?
            PROS_WAIT_OUTCOME_REVOKED :
        channel->count != 0u ? PROS_WAIT_OUTCOME_SIGNALED :
            PROS_WAIT_OUTCOME_NONE;
    int rc = outcome == PROS_WAIT_OUTCOME_NONE ? 0 :
        ipc_coordinated_notify_locked(link, outcome, &notice);
    ipc_unlock(channel, flags);
    return rc > 0 ? ipc_commit_notice(&notice) : rc;
}

static int ipc_coordinated_preflight_cancel(
    struct pros_wait_registration_link *link)
{
    return ipc_coordinated_validate_locked(link);
}

static int ipc_coordinated_detach_locked(
    struct pros_wait_registration_link *link)
{
    struct pros_ipc_channel *channel =
        link ? (struct pros_ipc_channel *)link->owner : 0;
    struct pros_thread *thread =
        (link && link->registration) ? link->registration->thread : 0;
    uint32_t index = 0u;
    if (!channel || !thread || ipc_coordinated_validate_locked(link) != 0)
        return -1;
    for (; index < channel->waiter_count; ++index)
        if (channel->waiters[index] == link)
            break;
    if (index == channel->waiter_count)
        return -1;
    for (uint32_t i = index + 1u; i < channel->waiter_count; ++i)
        channel->waiters[i - 1u] = channel->waiters[i];
    --channel->waiter_count;
    channel->waiters[channel->waiter_count] = 0;
    return 0;
}

static int ipc_coordinated_cancel_locked(
    struct pros_wait_registration_link *link)
{
    return ipc_coordinated_detach_locked(link);
}

static int ipc_coordinated_lock_owner(void *owner, uint64_t *token)
{
    if (!owner || !token)
        return -1;
    *token = ipc_lock((struct pros_ipc_channel *)owner);
    return 0;
}

static void ipc_coordinated_unlock_owner(void *owner, uint64_t token)
{
    if (owner)
        ipc_unlock((struct pros_ipc_channel *)owner, token);
}

static int ipc_coordinated_retain_owner(void *owner)
{
    struct pros_ipc_channel *channel = (struct pros_ipc_channel *)owner;
    return channel ? object_retain(&channel->object) : -1;
}

static int ipc_coordinated_release_owner(void *owner)
{
    struct pros_ipc_channel *channel = (struct pros_ipc_channel *)owner;
    return channel ? object_release(&channel->object) : -1;
}

static const struct pros_wait_owner_ops ipc_coordinated_wait_ops = {
    .kind = PROS_THREAD_WAIT_IPC,
    .retain_owner = ipc_coordinated_retain_owner,
    .release_owner = ipc_coordinated_release_owner,
    .publish_locked = ipc_coordinated_publish_locked,
    .validate_locked = ipc_coordinated_validate_locked,
    .claim_locked = ipc_coordinated_claim_locked,
    .recheck_locked = ipc_coordinated_recheck_locked,
    .retry = ipc_coordinated_retry,
    .preflight_cancel = ipc_coordinated_preflight_cancel,
    .detach_locked = ipc_coordinated_detach_locked,
    .cancel_locked = ipc_coordinated_cancel_locked,
    .lock_owner = ipc_coordinated_lock_owner,
    .unlock_owner = ipc_coordinated_unlock_owner,
};

const struct pros_wait_owner_ops *ipc_channel_coordinated_wait_ops(void)
{
    return &ipc_coordinated_wait_ops;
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
            if (!thread)
                return 0;
            if (link->ops == &ipc_coordinated_wait_ops) {
                if (ipc_coordinated_validate_locked(link) != 0)
                    return 0;
            } else if (link->ops != 0 ||
                !pros_wait_registration_link_valid(link, thread,
                    thread->wait_generation, PROS_THREAD_WAIT_IPC, channel) ||
                thread->state != PROS_THREAD_BLOCKED ||
                thread->wait_kind != PROS_THREAD_WAIT_IPC ||
                thread->wait_channel != channel ||
                !thread_ipc_wait_ops_match(thread) || !thread->wait_ops ||
                !thread->wait_ops->validate || !thread->wait_ops->retry ||
                !thread->wait_ops->cancel) {
                return 0;
            }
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
static int ipc_channel_drain_revoked_locked(
    struct pros_ipc_channel *channel,
    struct ipc_deferred_notice *notices, uint32_t *notice_count)
{
    uint32_t i = 0u;
    if (!channel || !notices || !notice_count)
        return PROSENJIT_IPC_EINVAL;
    while (i < channel->waiter_count) {
        struct pros_wait_registration_link *link = channel->waiters[i];
        struct pros_thread *thread =
            (link && link->registration) ? link->registration->thread : 0;
        if (link && link->ops == &ipc_coordinated_wait_ops) {
            if (*notice_count >= PROSENJIT_IPC_CAPACITY)
                return PROSENJIT_IPC_EBUSY;
            int notify_rc = ipc_coordinated_notify_locked(
                link, PROS_WAIT_OUTCOME_REVOKED, &notices[*notice_count]);
            if (notify_rc < 0)
                return PROSENJIT_IPC_EBUSY;
            if (notify_rc > 0)
                ++*notice_count;
            ++i; /* The worker owns coordinated detach and reference release. */
            continue;
        }
        if (!ipc_waiter_tuple_valid(channel, thread) ||
            !pros_wait_registration_link_valid(link, thread,
                thread ? thread->wait_generation : 0u,
                PROS_THREAD_WAIT_IPC, channel) ||
            thread_wake_from_wait_owner_outcome(
                thread, PROS_THREAD_WAIT_IPC, channel,
                PROS_WAIT_OUTCOME_REVOKED) != 0)
            return PROSENJIT_IPC_EBUSY;
        for (uint32_t j = i + 1u; j < channel->waiter_count; ++j)
            channel->waiters[j - 1u] = channel->waiters[j];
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
    for (uint32_t slot = 0u; slot < PROSENJIT_IPC_CAPACITY; ++slot) {
        channel->messages[slot].length = 0u;
        for (uint32_t j = 0u; j < PROSENJIT_IPC_MESSAGE_MAX; ++j)
            channel->messages[slot].data[j] = 0u;
    }
    return PROSENJIT_IPC_OK;
}

static int ipc_commit_notices(struct ipc_deferred_notice *notices,
                              uint32_t count)
{
    int rc = PROSENJIT_IPC_OK;
    for (uint32_t i = 0u; i < count; ++i)
        if (ipc_commit_notice(&notices[i]) != 0)
            rc = PROSENJIT_IPC_EBUSY;
    return rc;
}

int ipc_channel_revoke(struct pros_ipc_channel *channel) {
    struct ipc_deferred_notice notices[PROSENJIT_IPC_CAPACITY] = {0};
    uint32_t notice_count = 0u;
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
    int rc = ipc_channel_drain_revoked_locked(
        channel, notices, &notice_count);
    ipc_unlock(channel, irq_flags);

    /*
     * A bounded drain may stop after earlier waiters have already claimed
     * completion and reserved worker capacity. Always hand those notices to
     * the worker after unlock, even when a later waiter forces a retry.
     */
    int commit_rc = ipc_commit_notices(notices, notice_count);
    return rc != PROSENJIT_IPC_OK ? rc : commit_rc;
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
        struct ipc_deferred_notice notices[PROSENJIT_IPC_CAPACITY] = {0};
        uint32_t notice_count = 0u;
        if (ipc_channel_drain_revoked_locked(
                channel, notices, &notice_count) != PROSENJIT_IPC_OK) {
            ipc_unlock(channel, irq_flags);
            (void)ipc_commit_notices(notices, notice_count);
            return PROSENJIT_IPC_EBUSY;
        }
        if (channel->waiter_count != 0u) {
            ipc_unlock(channel, irq_flags);
            (void)ipc_commit_notices(notices, notice_count);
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
     * Publish the message and claim a coordinated receiver outcome under
     * the same owner lock. Worker submission is deferred until after unlock;
     * the legacy compatibility path retains its existing direct wake rules.
     */
    struct ipc_deferred_notice notice = { { 0, 0u }, 0, 0u };
    int notify_rc = 0;
    if (channel->waiter_count != 0u) {
        struct pros_wait_registration_link *link = channel->waiters[0];
        struct pros_thread *thread =
            (link && link->registration) ? link->registration->thread : 0;
        if (link && link->ops == &ipc_coordinated_wait_ops) {
            notify_rc = ipc_coordinated_notify_locked(
                link, PROS_WAIT_OUTCOME_SIGNALED, &notice);
        } else if (ipc_waiter_tuple_valid(channel, thread) &&
            pros_wait_registration_link_valid(link, thread,
                thread ? thread->wait_generation : 0u,
                PROS_THREAD_WAIT_IPC, channel) &&
            thread_wake_from_wait_owner_outcome(
                thread, PROS_THREAD_WAIT_IPC, channel,
                PROS_WAIT_OUTCOME_SIGNALED) == 0) {
            for (uint32_t i = 1u; i < channel->waiter_count; ++i)
                channel->waiters[i - 1u] = channel->waiters[i];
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
    if (notify_rc < 0) {
        /*
         * No coordinator claim or worker token was committed. Roll back the
         * just-published tail message while the channel lock still excludes
         * receivers/senders, so EBUSY never means that the payload was sent.
         */
        --channel->count;
        channel->tail = (channel->tail + PROSENJIT_IPC_CAPACITY - 1u) %
                        PROSENJIT_IPC_CAPACITY;
        struct pros_ipc_message *rollback =
            &channel->messages[channel->tail];
        rollback->length = 0u;
        for (uint32_t i = 0u; i < PROSENJIT_IPC_MESSAGE_MAX; ++i)
            rollback->data[i] = 0u;
    }
    ipc_unlock(channel, irq_flags);
    if (notify_rc < 0)
        return PROSENJIT_IPC_EBUSY;
    return notify_rc > 0 ? ipc_commit_notice(&notice) : PROSENJIT_IPC_OK;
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

/*
 * Boot-time compatibility path used before the deferred worker is started.
 * It shares the channel's one waiter array and typed registration machinery;
 * it does not allocate a second queue. CPL3 production waits use the
 * coordinated worker path below once the worker is accepting submissions.
 */
static int ipc_channel_wait_legacy(struct pros_ipc_channel *channel,
                                   struct pros_thread *thread)
{
    if (!channel || !thread)
        return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel) || thread_current() != thread ||
        thread->state != PROS_THREAD_RUNNING) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->count != 0u) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EALREADY;
    }
    if (channel->waiter_count >= PROSENJIT_IPC_CAPACITY) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EBUSY;
    }
    for (uint32_t i = 0u; i < channel->waiter_count; ++i) {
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
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    ++channel->waiter_count;
    ipc_unlock(channel, irq_flags);
    return PROSENJIT_IPC_OK;
}

static int ipc_channel_wait_coordinated(struct pros_ipc_channel *channel,
                                        struct pros_thread *thread,
                                        int finite_deadline,
                                        uint64_t deadline_ticks)
{
    struct pros_wait_owner_release release = {
        0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
    };
    if (!channel || !thread)
        return PROSENJIT_IPC_EINVAL;

    /*
     * Keep the owner lock across condition check, owner retain, generation-
     * tagged link publication and queue insertion. ARMING suppresses early
     * worker notifications; arm_and_block rechecks after every link is live.
     */
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel) || thread_current() != thread ||
        thread->state != PROS_THREAD_RUNNING) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->count != 0u) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EALREADY;
    }
    if (channel->waiter_count >= PROSENJIT_IPC_CAPACITY) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EBUSY;
    }
    for (uint32_t i = 0u; i < channel->waiter_count; ++i) {
        struct pros_wait_registration_link *link = channel->waiters[i];
        if (link && link->registration &&
            link->registration->thread == thread) {
            ipc_unlock(channel, irq_flags);
            return PROSENJIT_IPC_EINVAL;
        }
    }

    if (thread_wait_registration_begin_coordinated(
            thread, finite_deadline ? 2u : 1u) != 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EBUSY;
    }
    int publish_rc = thread_wait_registration_publish_link_with_ops(
        thread, PROS_THREAD_WAIT_IPC, channel, &ipc_coordinated_wait_ops,
        &release);
    ipc_unlock(channel, irq_flags);

    if (release.state == PROS_WAIT_OWNER_RELEASE_PENDING &&
        thread_wait_owner_release_dispatch(&release) != 0)
        return PROSENJIT_IPC_EBUSY;

    if (publish_rc != 0) {
        if (!pros_wait_registration_idle(&thread->wait_registration)) {
            int rollback_rc = thread->wait_registration.link_count == 0u
                ? thread_wait_registration_abort_coordinated(thread)
                : thread_wait_registration_abort_and_drain_coordinated(thread);
            if (rollback_rc != 0)
                return PROSENJIT_IPC_EBUSY;
        }
        return PROSENJIT_IPC_EBUSY;
    }

    if (finite_deadline &&
        object_wait_deadline_attach(thread, deadline_ticks) != 0) {
        if (thread_wait_registration_abort_and_drain_coordinated(thread) != 0)
            return PROSENJIT_IPC_EBUSY;
        return PROSENJIT_IPC_EBUSY;
    }

    int arm_rc = thread_wait_registration_arm_and_block_coordinated(thread);
    if (arm_rc == 0)
        return PROSENJIT_IPC_OK;
    if (arm_rc == 1) {
        uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
        if (pros_wait_completion_read(&thread->wait_completion,
                                      &outcome, 0) != 1)
            return PROSENJIT_IPC_EBUSY;
        if (outcome == PROS_WAIT_OUTCOME_SIGNALED)
            return PROSENJIT_IPC_EALREADY;
        if (outcome == PROS_WAIT_OUTCOME_TIMED_OUT)
            return PROSENJIT_IPC_ETIMEOUT;
        return PROSENJIT_IPC_EINVAL;
    }

    if (thread_wait_registration_cancel_and_drain_coordinated(thread) != 0)
        return PROSENJIT_IPC_EBUSY;
    return PROSENJIT_IPC_EBUSY;
}

static int ipc_channel_wait_internal(struct pros_ipc_channel *channel,
                                      struct pros_thread *thread,
                                      int finite_deadline,
                                      uint64_t deadline_ticks)
{
    if (!thread_wait_worker_is_started())
        return finite_deadline ? PROSENJIT_IPC_EBUSY
                               : ipc_channel_wait_legacy(channel, thread);
    if (!thread_wait_worker_is_ready())
        return PROSENJIT_IPC_EBUSY;
    return ipc_channel_wait_coordinated(channel, thread,
                                        finite_deadline, deadline_ticks);
}

int ipc_channel_wait(struct pros_ipc_channel *channel, struct pros_thread *thread)
{
    return ipc_channel_wait_internal(channel, thread, 0, 0u);
}

int ipc_channel_wait_until(struct pros_ipc_channel *channel,
                           struct pros_thread *thread,
                           uint64_t deadline_ticks)
{
    return ipc_channel_wait_internal(channel, thread, 1, deadline_ticks);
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
            if (!waiter ||
                (link->ops == &ipc_coordinated_wait_ops
                    ? ipc_coordinated_validate_locked(link) != 0
                    : (link->ops != 0 ||
                       !ipc_waiter_tuple_valid(channel, waiter) ||
                       !pros_wait_registration_link_valid(link, waiter,
                           waiter->wait_generation,
                           PROS_THREAD_WAIT_IPC, channel)))) {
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
    if (!valid || matches != 1u || thread->state != PROS_THREAD_BLOCKED)
        return 0;
    struct pros_wait_registration_link *target = 0;
    if (ipc_coordinated_find_locked(channel, thread, &target) != 0)
        return 0;
    if (target->ops == &ipc_coordinated_wait_ops)
        return thread->wait_kind == PROS_THREAD_WAIT_NONE &&
               !thread->wait_channel && !thread->wait_ops;
    return thread->wait_kind == PROS_THREAD_WAIT_IPC &&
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
    if (thread->wait_registration.coordinator_bound) {
        uint64_t irq_flags = ipc_lock(channel);
        struct pros_wait_registration_link *link = 0;
        int coordinated =
            ipc_coordinated_find_locked(channel, thread, &link) == 0 &&
            link && link->ops == &ipc_coordinated_wait_ops &&
            ipc_coordinated_validate_locked(link) == 0;
        ipc_unlock(channel, irq_flags);
        if (coordinated)
            return thread_wait_registration_cancel_and_drain_coordinated(
                thread) == 0 ? PROSENJIT_IPC_OK : PROSENJIT_IPC_EBUSY;
    }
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
    if (link && link->ops == &ipc_coordinated_wait_ops)
        return PROSENJIT_IPC_OK;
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
    struct ipc_deferred_notice notice = { { 0, 0u }, 0, 0u };
    int notify_rc = 0;
    if (!channel)
        return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    if (ipc_channel_valid(channel) && channel->waiter_count != 0u &&
        channel->count != 0u &&
        channel->waiters[0] &&
        channel->waiters[0]->ops == &ipc_coordinated_wait_ops) {
        notify_rc = ipc_coordinated_notify_locked(
            channel->waiters[0], PROS_WAIT_OUTCOME_SIGNALED, &notice);
        ipc_unlock(channel, irq_flags);
        if (notify_rc < 0)
            return PROSENJIT_IPC_EBUSY;
        return notify_rc > 0 ? ipc_commit_notice(&notice) : PROSENJIT_IPC_OK;
    }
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

    /*
     * Coordinated IPC publication must tolerate a sender racing the ARMING
     * window. The sender leaves the message queued (no worker token is needed);
     * the arming recheck claims it, drains the typed owner link and completes
     * synchronously without ever publishing the waiter as BLOCKED.
     */
    if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK)
        return -25;
    fake_waiter.process = 0;
    fake_waiter.owner_kind = PROS_THREAD_OWNER_KERNEL;
    fake_waiter.state = PROS_THREAD_RUNNING;
    fake_waiter.wait_kind = PROS_THREAD_WAIT_NONE;
    fake_waiter.wait_channel = 0;
    fake_waiter.wait_ops = 0;
    fake_waiter.blocked_syscall = 0u;
    fake_waiter.next = 0;
    fake_waiter.prev = 0;
    uint64_t coordinated_flags = ipc_lock(&channel);
    if (thread_wait_registration_begin_coordinated(&fake_waiter, 1u) != 0) {
        ipc_unlock(&channel, coordinated_flags);
        return -25;
    }
    struct pros_wait_owner_release coordinated_release = {
        0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
    };
    int coordinated_publish =
        thread_wait_registration_publish_link_with_ops(
            &fake_waiter, PROS_THREAD_WAIT_IPC, &channel,
            &ipc_coordinated_wait_ops, &coordinated_release);
    ipc_unlock(&channel, coordinated_flags);
    if (coordinated_release.state == PROS_WAIT_OWNER_RELEASE_PENDING &&
        thread_wait_owner_release_dispatch(&coordinated_release) != 0)
        return -25;
    if (coordinated_publish != 0 ||
        channel.waiter_count != 1u ||
        channel.object.refcount != 2u ||
        !channel.waiters[0] ||
        channel.waiters[0]->ops != &ipc_coordinated_wait_ops)
        return -25;
    if (ipc_channel_send(&channel, message, sizeof(message)) !=
            PROSENJIT_IPC_OK ||
        channel.count != 1u || channel.waiter_count != 1u ||
        fake_waiter.state != PROS_THREAD_RUNNING)
        return -26;
    if (thread_wait_registration_arm_and_block_coordinated(&fake_waiter) != 1 ||
        fake_waiter.state != PROS_THREAD_RUNNING ||
        channel.waiter_count != 0u || channel.waiters[0] != 0 ||
        channel.object.refcount != 1u ||
        !pros_wait_registration_idle(&fake_waiter.wait_registration) ||
        pros_wait_completion_read(&fake_waiter.wait_completion,
            &completion_outcome, 0) != 1 ||
        completion_outcome != PROS_WAIT_OUTCOME_SIGNALED)
        return -27;
    if (ipc_channel_receive(&channel, received, sizeof(received),
            &received_length) != PROSENJIT_IPC_OK ||
        received_length != sizeof(message) ||
        received[0] != message[0] || received[1] != message[1] ||
        received[2] != message[2] ||
        ipc_channel_destroy(&channel) != PROSENJIT_IPC_OK)
        return -28;

    /*
     * A pending coordinated IPC wait can be cancelled without publishing a
     * READY transition. Cancellation drains the owner queue link and releases
     * the retained channel reference exactly once.
     */
    if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK)
        return -29;
    fake_waiter.state = PROS_THREAD_RUNNING;
    fake_waiter.owner_kind = PROS_THREAD_OWNER_KERNEL;
    fake_waiter.process = 0;
    fake_waiter.wait_kind = PROS_THREAD_WAIT_NONE;
    fake_waiter.wait_channel = 0;
    fake_waiter.wait_ops = 0;
    coordinated_flags = ipc_lock(&channel);
    if (thread_wait_registration_begin_coordinated(&fake_waiter, 1u) != 0) {
        ipc_unlock(&channel, coordinated_flags);
        return -29;
    }
    coordinated_release = (struct pros_wait_owner_release){
        0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
    };
    coordinated_publish = thread_wait_registration_publish_link_with_ops(
        &fake_waiter, PROS_THREAD_WAIT_IPC, &channel,
        &ipc_coordinated_wait_ops, &coordinated_release);
    ipc_unlock(&channel, coordinated_flags);
    if (coordinated_release.state == PROS_WAIT_OWNER_RELEASE_PENDING &&
        thread_wait_owner_release_dispatch(&coordinated_release) != 0)
        return -29;
    if (coordinated_publish != 0 ||
        thread_wait_registration_arm_and_block_coordinated(&fake_waiter) != 0 ||
        fake_waiter.state != PROS_THREAD_BLOCKED ||
        channel.waiter_count != 1u || channel.object.refcount != 2u)
        return -30;
    if (ipc_channel_cancel_waiter(&channel, &fake_waiter) !=
            PROSENJIT_IPC_OK ||
        fake_waiter.state != PROS_THREAD_BLOCKED ||
        channel.waiter_count != 0u || channel.waiters[0] != 0 ||
        channel.object.refcount != 1u ||
        !pros_wait_registration_idle(&fake_waiter.wait_registration) ||
        ipc_channel_destroy(&channel) != PROSENJIT_IPC_OK)
        return -31;

    fake_waiter.state = PROS_THREAD_DEAD;
    fake_waiter.owner_kind = PROS_THREAD_OWNER_PROCESS;
    return 0;
}
