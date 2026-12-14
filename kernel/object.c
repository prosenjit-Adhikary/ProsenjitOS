#include "object.h"
#include "process.h"
#include <stddef.h>
#include "linux_vfs_fd.h"
#include "thread.h"
#include "wait_worker.h"
#include "wait_deadline_queue.h"
#include "timer.h"

#define HANDLE_SLOT_BITS 8u
#define HANDLE_SLOT_MASK 0xFFULL
#define HANDLE_GENERATION_SHIFT HANDLE_SLOT_BITS
#define HANDLE_GENERATION_MASK 0xFFFFULL
#define HANDLE_VALUE_MASK PROSENJIT_HANDLE_VALUE_MASK

static volatile uint8_t object_handle_lock;
static struct pros_wait_deadline_queue object_wait_deadlines;
static uint32_t object_wait_deadlines_initialized;
static volatile uint64_t object_wait_deadline_next = UINT64_MAX;
static const struct pros_wait_owner_ops deadline_wait_owner_ops;

struct event_deferred_notice {
    struct pros_wait_deferred_reservation reservation;
    struct pros_thread *thread;
    uint64_t generation;
};


static uint64_t object_irq_save(void) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    while (__atomic_test_and_set(&object_handle_lock, __ATOMIC_ACQUIRE))
        __asm__ volatile ("pause");
    return flags;
}

static void object_irq_restore(uint64_t flags) {
    __atomic_clear(&object_handle_lock, __ATOMIC_RELEASE);
    if (flags & (1ULL << 9))
        __asm__ volatile ("sti" ::: "memory");
}

/*
 * Internal helpers below are called only while object_handle_lock is held.
 * Keeping nested operations inside one critical section avoids recursive
 * spin-lock acquisition during duplicate, transfer, close-all and teardown.
 */
/*
 * Finalizers may release backing storage or acquire unrelated subsystem
 * locks. Never invoke them while object_handle_lock is held: each caller
 * detaches the callback under the lock and dispatches it only after unlock.
 */
void object_finalize_dispatch(
    const struct pros_object_finalize_event *event) {
    if (event && event->callback)
        event->callback(event->object, event->context);
}

static int handle_close_unlocked(struct pros_handle_table *table,
                                 uint64_t handle,
                                 struct pros_object_finalize_event *event);

static int object_release_unlocked(
    struct pros_object *object,
    struct pros_object_finalize_event *event) {
    if (event) {
        event->object = 0;
        event->callback = 0;
        event->context = 0;
    }
    if (!object || object->type == PROS_OBJECT_NONE ||
        object->reserved != 0u ||
        (object->subtype != PROS_OBJECT_SUBTYPE_GENERIC &&
         object->subtype != PROS_OBJECT_SUBTYPE_LINUX_VFS_DESCRIPTION) ||
        (object->flags & ~PROS_OBJECT_FLAGS_ALL) != 0u ||
        object->refcount == 0u)
        return -1;
    --object->refcount;
    if (object->refcount == 0u) {
        if (event) {
            event->object = object;
            event->callback = object->finalizer;
            event->context = object->finalizer_context;
        }
        object->type = PROS_OBJECT_NONE;
        object->flags = 0u;
        object->subtype = PROS_OBJECT_SUBTYPE_GENERIC;
        object->reserved = 0u;
        object->finalizer = 0;
        object->finalizer_context = 0;
    }
    return 0;
}

static uint64_t make_handle(uint32_t slot, uint16_t generation) {
    return ((uint64_t)generation << HANDLE_GENERATION_SHIFT) |
           (uint64_t)slot;
}

/*
 * Handle values are canonical 24-bit tokens. Bits above the encoded slot and
 * generation are reserved and must be zero; accepting them would create
 * multiple integer representations for one authority-bearing handle.
 */
static int handle_decode(uint64_t handle, uint32_t *slot_out,
                         uint16_t *generation_out) {
    uint32_t slot;
    uint16_t generation;
    if (!slot_out || !generation_out || handle == PROSENJIT_HANDLE_INVALID ||
        (handle & ~HANDLE_VALUE_MASK) != 0u)
        return -1;
    slot = (uint32_t)(handle & HANDLE_SLOT_MASK);
    generation = (uint16_t)((handle >> HANDLE_GENERATION_SHIFT) &
                            HANDLE_GENERATION_MASK);
    if (slot == 0u || slot >= PROSENJIT_HANDLE_MAX || generation == 0u)
        return -1;
    *slot_out = slot;
    *generation_out = generation;
    return 0;
}

void object_init(struct pros_object *object, uint16_t type) {
    if (!object || type == PROS_OBJECT_NONE) return;
    uint64_t irq_flags = object_irq_save();
    object->type = type;
    object->flags = 0u;
    object->subtype = PROS_OBJECT_SUBTYPE_GENERIC;
    object->reserved = 0u;
    object->refcount = 1;
    object->finalizer = 0;
    object->finalizer_context = 0;
    object_irq_restore(irq_flags);
}

int object_retain(struct pros_object *object) {
    uint64_t irq_flags = object_irq_save();
    if (!object || object->type == PROS_OBJECT_NONE ||
        object->reserved != 0u ||
        (object->subtype != PROS_OBJECT_SUBTYPE_GENERIC &&
         object->subtype != PROS_OBJECT_SUBTYPE_LINUX_VFS_DESCRIPTION) ||
        object->flags != 0u || object->refcount == 0u ||
        object->refcount == UINT32_MAX) {
        object_irq_restore(irq_flags);
        return -1;
    }
    ++object->refcount;
    object_irq_restore(irq_flags);
    return 0;
}

/* Caller already owns object_handle_lock; do not recurse into its spinlock. */
int object_retain_locked(struct pros_object *object) {
    if (!object || object->type == PROS_OBJECT_NONE ||
        object->reserved != 0u ||
        (object->subtype != PROS_OBJECT_SUBTYPE_GENERIC &&
         object->subtype != PROS_OBJECT_SUBTYPE_LINUX_VFS_DESCRIPTION) ||
        object->flags != 0u || object->refcount == 0u ||
        object->refcount == UINT32_MAX)
        return -1;
    ++object->refcount;
    return 0;
}

/*
 * Owner callbacks already hold object_handle_lock. Dropping a registration's
 * strong reference must never run a finalizer under that lock; the owner's
 * base reference guarantees refcount remains nonzero. Refuse the final drop
 * rather than silently converting a broken lifetime invariant into UAF.
 */
int object_release_locked_nonfinalizing(struct pros_object *object) {
    if (!object || object->type == PROS_OBJECT_NONE ||
        object->reserved != 0u ||
        (object->subtype != PROS_OBJECT_SUBTYPE_GENERIC &&
         object->subtype != PROS_OBJECT_SUBTYPE_LINUX_VFS_DESCRIPTION) ||
        (object->flags & ~PROS_OBJECT_FLAGS_ALL) != 0u ||
        object->refcount <= 1u)
        return -1;
    --object->refcount;
    return 0;
}

/*
 * Finalizer registration is one-shot and must happen before publication:
 * the sole reference must still be the initializing owner's reference.
 */
int object_set_finalizer(struct pros_object *object,
                         pros_object_finalizer_fn finalizer,
                         void *context) {
    if (!object || !finalizer)
        return -1;
    uint64_t irq_flags = object_irq_save();
    if (object->type == PROS_OBJECT_NONE || object->reserved != 0u ||
        (object->subtype != PROS_OBJECT_SUBTYPE_GENERIC &&
         object->subtype != PROS_OBJECT_SUBTYPE_LINUX_VFS_DESCRIPTION) ||
        object->flags != 0u || object->refcount != 1u || object->finalizer != 0 ||
        object->finalizer_context != 0) {
        object_irq_restore(irq_flags);
        return -1;
    }
    object->finalizer = finalizer;
    object->finalizer_context = context;
    object_irq_restore(irq_flags);
    return 0;
}

int object_release(struct pros_object *object) {
    struct pros_object_finalize_event event = {0, 0, 0};
    uint64_t irq_flags = object_irq_save();
    int rc = object_release_unlocked(object, &event);
    object_irq_restore(irq_flags);
    object_finalize_dispatch(&event);
    return rc;
}

/*
 * Owners may relinquish storage only when the owner reference is the final
 * reference. A busy result leaves the object and its storage fully live.
 */
int object_release_owner_deferred(
    struct pros_object *object,
    struct pros_object_finalize_event *event) {
    uint64_t irq_flags;
    if (!event)
        return -1;
    event->object = 0;
    event->callback = 0;
    event->context = 0;
    irq_flags = object_irq_save();
    if (!object || object->type == PROS_OBJECT_NONE ||
        object->reserved != 0u ||
        (object->subtype != PROS_OBJECT_SUBTYPE_GENERIC &&
         object->subtype != PROS_OBJECT_SUBTYPE_LINUX_VFS_DESCRIPTION) ||
        (object->flags & ~PROS_OBJECT_FLAGS_ALL) != 0u ||
        object->refcount != 1u) {
        object_irq_restore(irq_flags);
        return -1;
    }
    int rc = object_release_unlocked(object, event);
    object_irq_restore(irq_flags);
    return rc;
}

int object_release_owner(struct pros_object *object) {
    struct pros_object_finalize_event event = {0, 0, 0};
    int rc = object_release_owner_deferred(object, &event);
    if (rc == 0)
        object_finalize_dispatch(&event);
    return rc;
}

struct event_deferred_notice;
static int event_wake_waiters_locked(struct pros_event_object *event,
                                      int force_wake,
                                      struct pros_object_finalize_event *finalize);
static int event_wake_coordinated_locked(struct pros_event_object *event,
    struct event_deferred_notice *notices, uint32_t *notice_count);
static int event_commit_notices(struct event_deferred_notice *notices,
                                uint32_t count);

/*
 * Object-wide revocation is irreversible for this object instance. Existing
 * handles remain closable (so references can drain) but cannot be used,
 * duplicated, transferred, or newly allocated.
 */
int object_revoke_all(struct pros_object *object) {
    struct pros_object_finalize_event finalize = {0, 0, 0};
    struct event_deferred_notice notices[PROS_EVENT_WAITERS_MAX] = { 0 };
    uint32_t notice_count = 0u;
    int wake_rc = 0;
    uint64_t irq_flags = object_irq_save();
    int retry_event_revoke = object && object->type == PROS_OBJECT_EVENT &&
        object->flags == PROS_OBJECT_FLAG_REVOKED;
    if (!object || object->type == PROS_OBJECT_NONE ||
        (object->flags != 0u && !retry_event_revoke) ||
        object->refcount == 0u) {
        object_irq_restore(irq_flags);
        return -1;
    }
    /*
     * EVENT revocation is persistent. If bounded worker capacity was
     * temporarily unavailable, a caller may retry this operation; the
     * already-revoked event must continue notifying its remaining waiters.
     */
    object->flags = PROS_OBJECT_FLAG_REVOKED;
    if (object->type == PROS_OBJECT_EVENT) {
        struct pros_event_object *event = (struct pros_event_object *)object;
        if (event_wake_waiters_locked(event, 1, &finalize) != 0)
            wake_rc = -1;
        if (event_wake_coordinated_locked(event, notices, &notice_count) != 0)
            wake_rc = -1;
    }
    object_irq_restore(irq_flags);
    object_finalize_dispatch(&finalize);
    int commit_rc = event_commit_notices(notices, notice_count);
    return wake_rc != 0 || commit_rc != 0 ? -1 : 0;
}

static const struct pros_thread_wait_ops event_waiter_ops;
static const struct pros_wait_owner_ops event_coordinated_wait_ops;

/*
 * The deadline owner shares object_handle_lock with EVENT state and thread
 * object references. This is intentionally UP-only: timer IRQ never takes
 * this lock, and the worker is the only deadline consumer.
 */
static void object_wait_deadline_refresh_next_locked(void)
{
    struct pros_wait_deadline_entry entry;
    int rc = object_wait_deadlines_initialized
        ? pros_wait_deadline_queue_peek(&object_wait_deadlines, &entry) : 0;
    uint64_t next = rc == 1 ? entry.deadline :
                    rc == 0 ? UINT64_MAX : 0u;
    __atomic_store_n(&object_wait_deadline_next, next, __ATOMIC_RELEASE);
}

int object_wait_deadline_is_due(void)
{
    uint64_t next = __atomic_load_n(&object_wait_deadline_next,
                                    __ATOMIC_ACQUIRE);
    return next != UINT64_MAX && next <= timer_ticks();
}

/* Return 1 only when the complete deadline heap is valid and empty. */
int object_wait_deadline_queue_empty(void)
{
    uint64_t flags = object_irq_save();
    int result = 1;
    if (object_wait_deadlines_initialized) {
        result = pros_wait_deadline_queue_consistent(&object_wait_deadlines)
            ? (object_wait_deadlines.count == 0u ? 1 : 0) : -1;
    }
    object_irq_restore(flags);
    return result;
}

static int deadline_link_index(const struct pros_wait_registration_link *link,
                               uint32_t *index_out)
{
    if (!link || !link->registration || !index_out)
        return -1;
    struct pros_wait_registration *registration = link->registration;
    uint32_t matches = 0u, found = 0u;
    for (uint32_t i = 0u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
        if (&registration->links[i] == link) {
            ++matches;
            found = i;
        }
    }
    if (matches != 1u)
        return -1;
    *index_out = found;
    return 0;
}

static int deadline_owner_lock(void *owner, uint64_t *token)
{
    if (!owner || !token)
        return -1;
    *token = object_irq_save();
    return 0;
}

static void deadline_owner_unlock(void *owner, uint64_t token)
{
    (void)owner;
    object_irq_restore(token);
}

static int deadline_owner_retain(void *owner)
{
    return thread_wait_deferred_retain_locked(owner);
}

static int deadline_owner_release(void *owner)
{
    return thread_wait_deferred_release_locked(owner);
}

static int deadline_owner_publish_locked(
    struct pros_wait_registration_link *link)
{
    struct pros_thread *thread =
        (link && link->registration) ? link->registration->thread : 0;
    uint32_t index = 0u;
    if (!thread || link->owner != thread ||
        thread->wait_deadline_active != 1u ||
        thread->wait_deadline_reserved != 0u ||
        !object_wait_deadlines_initialized ||
        deadline_link_index(link, &index) != 0)
        return -1;
    if (pros_wait_deadline_queue_insert(&object_wait_deadlines,
            link->registration, link->generation, index,
            thread->wait_deadline_ticks) != 0) {
        /*
         * Fail closed: a full/corrupt heap must not leave an old atomic
         * deadline hint masking the worker's queue-integrity check. A corrupt
         * peek publishes zero, forcing deferred service to quarantine rather
         * than silently treating the queue as empty.
         */
        thread->wait_deadline_active = 0u;
        thread->wait_deadline_ticks = 0u;
        object_wait_deadline_refresh_next_locked();
        return -1;
    }
    object_wait_deadline_refresh_next_locked();
    return 0;
}

static int deadline_owner_validate_locked(
    const struct pros_wait_registration_link *link)
{
    struct pros_thread *thread =
        (link && link->registration) ? link->registration->thread : 0;
    uint32_t index = 0u;
    return thread && link->owner == thread &&
        link->ops == &deadline_wait_owner_ops &&
        thread->wait_deadline_active == 1u &&
        thread->wait_deadline_reserved == 0u &&
        thread->wait_generation == link->generation &&
        pros_wait_registration_link_valid(link, thread, link->generation,
            PROS_THREAD_WAIT_DEADLINE, thread) &&
        deadline_link_index(link, &index) == 0 &&
        pros_wait_deadline_queue_contains(&object_wait_deadlines,
            link->registration, link->generation, index) == 1 ? 0 : -1;
}

static int deadline_owner_claim_locked(
    struct pros_wait_registration_link *link, uint32_t outcome)
{
    if (outcome != PROS_WAIT_OUTCOME_TIMED_OUT ||
        deadline_owner_validate_locked(link) != 0)
        return -1;
    return pros_wait_registration_claim_link(link, outcome);
}

static int deadline_owner_recheck_locked(
    struct pros_wait_registration_link *link)
{
    if (deadline_owner_validate_locked(link) != 0)
        return -1;
    uint32_t state = PROS_WAIT_COORDINATOR_EMPTY;
    if (pros_wait_coordinator_read(&link->registration->coordinator,
            link->generation, &state, 0, 0) != 0)
        return -1;
    if (state >= PROS_WAIT_COORDINATOR_COMPLETED)
        return 1;
    if (state != PROS_WAIT_COORDINATOR_PENDING)
        return 0;
    if (timer_ticks() < link->registration->thread->wait_deadline_ticks)
        return 0;
    int rc = deadline_owner_claim_locked(link, PROS_WAIT_OUTCOME_TIMED_OUT);
    if (rc == 1)
        return 1;
    if (rc == 0 &&
        pros_wait_coordinator_read(&link->registration->coordinator,
            link->generation, &state, 0, 0) == 0 &&
        state >= PROS_WAIT_COORDINATOR_COMPLETED)
        return 1;
    return rc < 0 ? -1 : 0;
}

static int deadline_owner_retry(struct pros_wait_registration_link *link)
{
    return deadline_owner_validate_locked(link);
}

static int deadline_owner_preflight_cancel(
    struct pros_wait_registration_link *link)
{
    return deadline_owner_validate_locked(link);
}

static int deadline_owner_detach_locked(
    struct pros_wait_registration_link *link)
{
    struct pros_thread *thread =
        (link && link->registration) ? link->registration->thread : 0;
    uint32_t index = 0u;
    if (!thread || deadline_owner_validate_locked(link) != 0 ||
        deadline_link_index(link, &index) != 0)
        return -1;
    int rc = pros_wait_deadline_queue_remove(&object_wait_deadlines,
        link->registration, link->generation, index, 0);
    if (rc != 1)
        return -1;
    thread->wait_deadline_active = 0u;
    thread->wait_deadline_ticks = 0u;
    object_wait_deadline_refresh_next_locked();
    return 0;
}

static int deadline_owner_cancel_locked(
    struct pros_wait_registration_link *link)
{
    return deadline_owner_detach_locked(link);
}

static const struct pros_wait_owner_ops deadline_wait_owner_ops = {
    .kind = PROS_THREAD_WAIT_DEADLINE,
    .retain_owner = deadline_owner_retain,
    .release_owner = deadline_owner_release,
    .publish_locked = deadline_owner_publish_locked,
    .validate_locked = deadline_owner_validate_locked,
    .claim_locked = deadline_owner_claim_locked,
    .recheck_locked = deadline_owner_recheck_locked,
    .retry = deadline_owner_retry,
    .preflight_cancel = deadline_owner_preflight_cancel,
    .detach_locked = deadline_owner_detach_locked,
    .cancel_locked = deadline_owner_cancel_locked,
    .lock_owner = deadline_owner_lock,
    .unlock_owner = deadline_owner_unlock,
};

/*
 * Worker-side expiry arbitration. The queue entry remains published until the
 * common coordinator drain detaches it. Reserve worker capacity and pin the
 * thread before claiming TIMED_OUT, so a winning timeout can never be stranded
 * without a completion token. This routine is never called from timer IRQ.
 */
int object_wait_deadline_service(void)
{
    struct pros_wait_deferred_reservation reservation = { 0, 0u };
    struct pros_wait_deadline_entry entry;
    struct pros_wait_registration_link *link;
    struct pros_wait_registration *registration;
    struct pros_thread *thread;
    uint32_t state = PROS_WAIT_COORDINATOR_EMPTY;
    uint64_t generation;
    int claim_rc;

    uint64_t flags = object_irq_save();
    if (!object_wait_deadlines_initialized) {
        object_irq_restore(flags);
        return 0;
    }
    int peek_rc = pros_wait_deadline_queue_peek(&object_wait_deadlines, &entry);
    if (peek_rc <= 0) {
        object_irq_restore(flags);
        return peek_rc;
    }
    if (entry.deadline > timer_ticks()) {
        object_irq_restore(flags);
        return 0;
    }
    registration = (struct pros_wait_registration *)entry.registration;
    if (!registration || entry.link_index >= PROS_WAIT_REGISTRATION_MAX_LINKS ||
        !pros_wait_registration_consistent(registration)) {
        object_irq_restore(flags);
        return -1;
    }
    link = &registration->links[entry.link_index];
    thread = registration->thread;
    generation = entry.generation;
    if (!thread || registration->generation != generation ||
        link->generation != generation ||
        link->kind != PROS_THREAD_WAIT_DEADLINE ||
        link->owner != thread || link->ops != &deadline_wait_owner_ops ||
        deadline_owner_validate_locked(link) != 0 ||
        pros_wait_coordinator_read(&registration->coordinator, generation,
            &state, 0, 0) != 0) {
        object_irq_restore(flags);
        return -1;
    }
    if (state != PROS_WAIT_COORDINATOR_PENDING) {
        object_irq_restore(flags);
        return state == PROS_WAIT_COORDINATOR_ARMING ||
               state >= PROS_WAIT_COORDINATOR_COMPLETED ? 0 : -1;
    }

    if (thread_wait_worker_reserve(&reservation) != 0) {
        object_irq_restore(flags);
        return 0; /* bounded worker saturation is retried on the next tick */
    }
    if (thread_wait_deferred_retain_locked(thread) != 0) {
        (void)thread_wait_worker_cancel_reservation(&reservation);
        object_irq_restore(flags);
        return -1;
    }
    claim_rc = deadline_owner_claim_locked(link,
                                            PROS_WAIT_OUTCOME_TIMED_OUT);
    if (claim_rc != 1) {
        int release_rc = thread_wait_deferred_release_locked(thread);
        int cancel_rc = thread_wait_worker_cancel_reservation(&reservation);
        object_irq_restore(flags);
        return release_rc == 0 && cancel_rc == 0 && claim_rc == 0 ? 0 : -1;
    }
    object_irq_restore(flags);

    for (;;) {
        int commit_rc = thread_wait_worker_commit_pre_retained(
            &reservation, thread, generation);
        if (commit_rc == -4) {
            __asm__ volatile ("pause");
            continue;
        }
        if (commit_rc == 0 || commit_rc == 1 || commit_rc == -2)
            return commit_rc == -2 ? -1 : 1;
        /* The coordinator has already committed TIMED_OUT: quarantine rather
         * than dropping the pin or pretending the wait can be retried. */
        return -1;
    }
}


static int event_cancel_reservation(
    struct pros_wait_deferred_reservation *reservation)
{
    if (!reservation)
        return -1;
    int rc;
    do {
        rc = thread_wait_worker_cancel_reservation(reservation);
        if (rc == -4)
            __asm__ volatile ("pause");
    } while (rc == -4);
    return rc;
}

static int event_commit_notice(struct event_deferred_notice *notice)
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
            notice->thread = 0;
            notice->generation = 0u;
            return rc == -2 ? -1 : 0;
        }

        /*
         * A non-retryable commit error leaves reservation and thread-pin
         * ownership with this producer. Roll both back after the owner lock
         * has been dropped; never silently abandon a reserved queue slot.
         */
        int cancel_rc = event_cancel_reservation(&notice->reservation);
        if (cancel_rc == 0) {
            thread_wait_deferred_release(notice->thread);
            notice->thread = 0;
            notice->generation = 0u;
        }
        return -1;
    }
}

static int object_event_valid_locked(const struct pros_event_object *event) {
    if (!event || event->object.type != PROS_OBJECT_EVENT ||
        event->object.subtype != PROS_OBJECT_SUBTYPE_GENERIC ||
        event->object.reserved != 0u || event->object.refcount == 0u ||
        (event->object.flags & ~PROS_OBJECT_FLAG_REVOKED) != 0u ||
        event->manual_reset > 1u || event->signaled > 1u ||
        event->waiter_count > PROS_EVENT_WAITERS_MAX)
        return 0;
    if (event->reserved[0] > 1u || event->reserved[1] != 0u)
        return 0;
    for (uint32_t i = 0u; i < event->waiter_count; ++i) {
        struct pros_wait_registration_link *link = event->waiters[i];
        struct pros_thread *waiter =
            (link && link->registration) ? link->registration->thread : 0;
        int coordinated = link && link->ops == &event_coordinated_wait_ops;
        int legacy = link && link->ops == 0;
        if (!link || !waiter ||
            !pros_wait_registration_link_valid(link, waiter,
                waiter->wait_generation, PROS_THREAD_WAIT_EVENT, event) ||
            (!coordinated && !legacy) ||
            (coordinated &&
             ((waiter->state != PROS_THREAD_RUNNING &&
               waiter->state != PROS_THREAD_BLOCKED) ||
              waiter->wait_kind != PROS_THREAD_WAIT_NONE ||
              waiter->wait_channel || waiter->wait_ops ||
              !link->registration->coordinator_bound)) ||
            (legacy && (waiter->state != PROS_THREAD_BLOCKED ||
                        waiter->wait_kind != PROS_THREAD_WAIT_EVENT ||
                        waiter->wait_channel != event ||
                        waiter->wait_ops != &event_waiter_ops ||
                        !waiter->wait_ops->validate ||
                        !waiter->wait_ops->retry ||
                        !waiter->wait_ops->cancel)) ||
            event->wake_pending[i] > 1u)
            return 0;
        for (uint32_t j = i + 1u; j < event->waiter_count; ++j) {
            if (event->waiters[j] == link)
                return 0;
        }
    }
    for (uint32_t i = event->waiter_count;
         i < PROS_EVENT_WAITERS_MAX; ++i) {
        if (event->waiters[i] != 0 || event->wake_pending[i] != 0u)
            return 0;
    }
    return 1;
}

static int event_waiter_find_locked(const struct pros_event_object *event,
                                    const struct pros_thread *thread,
                                    uint32_t *index_out) {
    uint32_t matches = 0u;
    uint32_t found = 0u;
    for (uint32_t i = 0u; i < event->waiter_count; ++i) {
        struct pros_wait_registration_link *link = event->waiters[i];
        if (link && link->registration &&
            link->registration->thread == thread &&
            pros_wait_registration_link_valid(link, thread,
                thread->wait_generation, PROS_THREAD_WAIT_EVENT, event)) {
            ++matches;
            found = i;
        }
    }
    if (matches != 1u)
        return -1;
    if (index_out)
        *index_out = found;
    return 0;
}

static int event_coordinated_publish_locked(
    struct pros_wait_registration_link *link)
{
    struct pros_event_object *event =
        link ? (struct pros_event_object *)link->owner : 0;
    if (!event || !object_event_valid_locked(event) ||
        event->waiter_count >= PROS_EVENT_WAITERS_MAX)
        return -1;
    for (uint32_t i = 0u; i < event->waiter_count; ++i)
        if (event->waiters[i] == link)
            return -1;
    event->waiters[event->waiter_count] = link;
    event->wake_pending[event->waiter_count] = 0u;
    ++event->waiter_count;
    return 0;
}

static int event_coordinated_validate_locked(
    const struct pros_wait_registration_link *link)
{
    struct pros_event_object *event =
        link ? (struct pros_event_object *)link->owner : 0;
    struct pros_thread *thread =
        (link && link->registration) ? link->registration->thread : 0;
    uint32_t index = 0u;
    return event && thread && link->ops == &event_coordinated_wait_ops &&
           object_event_valid_locked(event) &&
           pros_wait_registration_link_valid(link, thread, link->generation,
               PROS_THREAD_WAIT_EVENT, event) &&
           thread->wait_generation == link->generation &&
           thread->wait_kind == PROS_THREAD_WAIT_NONE &&
           !thread->wait_channel && !thread->wait_ops &&
           event_waiter_find_locked(event, thread, &index) == 0 ? 0 : -1;
}

static int event_coordinated_claim_locked(
    struct pros_wait_registration_link *link, uint32_t outcome)
{
    if (event_coordinated_validate_locked(link) != 0)
        return -1;
    return pros_wait_registration_claim_link(link, outcome);
}

static int event_coordinated_recheck_locked(
    struct pros_wait_registration_link *link)
{
    struct pros_event_object *event =
        link ? (struct pros_event_object *)link->owner : 0;
    uint32_t index = 0u;
    if (!event || event_coordinated_validate_locked(link) != 0 ||
        event_waiter_find_locked(event, link->registration->thread,
                                 &index) != 0)
        return -1;
    uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
    if (event->object.flags & PROS_OBJECT_FLAG_REVOKED)
        outcome = PROS_WAIT_OUTCOME_REVOKED;
    else if (event->wake_pending[index] || event->signaled)
        outcome = PROS_WAIT_OUTCOME_SIGNALED;
    else
        return 0;
    int rc = event_coordinated_claim_locked(link, outcome);
    if (rc == 1) {
        if (outcome == PROS_WAIT_OUTCOME_SIGNALED &&
            !event->manual_reset && event->signaled)
            event->signaled = 0u;
        return 1;
    }
    if (rc == 2 && outcome == PROS_WAIT_OUTCOME_SIGNALED) {
        /*
         * A partial WaitAll member is reserved, not consumed. Manual-reset
         * readiness is represented by the event state; auto-reset readiness
         * is moved from the shared signaled bit to this waiter's wake_pending.
         */
        if (event->manual_reset) {
            event->wake_pending[index] = 0u;
        } else if (event->signaled) {
            event->signaled = 0u;
            event->wake_pending[index] = 1u;
            event->reserved[0] = 1u;
        }
        return 0;
    }
    uint32_t state = PROS_WAIT_COORDINATOR_EMPTY;
    if (pros_wait_coordinator_read(&link->registration->coordinator,
            link->generation, &state, 0, 0) == 0 &&
        state >= PROS_WAIT_COORDINATOR_COMPLETED)
        return 1;
    return rc < 0 ? -1 : 0;
}

static int event_coordinated_preflight_cancel(
    struct pros_wait_registration_link *link)
{
    struct pros_event_object *event =
        link ? (struct pros_event_object *)link->owner : 0;
    uint32_t index = 0u;
    if (!event || event_coordinated_validate_locked(link) != 0 ||
        event_waiter_find_locked(event, link->registration->thread,
                                 &index) != 0)
        return -1;
    if (!event->manual_reset && event->wake_pending[index] &&
        !(event->object.flags & PROS_OBJECT_FLAG_REVOKED) &&
        link->registration->coordinator.wait_mode != PROS_WAIT_SET_ALL)
        return -1;
    return 0;
}

static int event_coordinated_detach_locked(
    struct pros_wait_registration_link *link)
{
    struct pros_event_object *event =
        link ? (struct pros_event_object *)link->owner : 0;
    uint32_t index = 0u;
    if (!event || event_coordinated_validate_locked(link) != 0 ||
        event_waiter_find_locked(event, link->registration->thread,
                                 &index) != 0)
        return -1;
    if (!event->manual_reset && event->wake_pending[index] &&
        !(event->object.flags & PROS_OBJECT_FLAG_REVOKED))
        event->reserved[0] = 1u;
    for (uint32_t i = index + 1u; i < event->waiter_count; ++i) {
        event->waiters[i - 1u] = event->waiters[i];
        event->wake_pending[i - 1u] = event->wake_pending[i];
    }
    --event->waiter_count;
    event->waiters[event->waiter_count] = 0;
    event->wake_pending[event->waiter_count] = 0u;
    return 0;
}

static int event_coordinated_cancel_locked(
    struct pros_wait_registration_link *link)
{
    return event_coordinated_detach_locked(link);
}

static int event_coordinated_lock_owner(void *owner, uint64_t *token)
{
    if (!owner || !token)
        return -1;
    *token = object_irq_save();
    return 0;
}

static void event_coordinated_unlock_owner(void *owner, uint64_t token)
{
    (void)owner;
    object_irq_restore(token);
}

static int event_coordinated_retain_owner(void *owner)
{
    struct pros_event_object *event = (struct pros_event_object *)owner;
    return event ? object_retain_locked(&event->object) : -1;
}

static int event_coordinated_release_owner(void *owner)
{
    struct pros_event_object *event = (struct pros_event_object *)owner;
    return event ? object_release_locked_nonfinalizing(&event->object) : -1;
}

static int event_coordinated_notify_locked(
    struct pros_wait_registration_link *link, uint32_t outcome,
    struct event_deferred_notice *notice)
{
    struct pros_event_object *event =
        link ? (struct pros_event_object *)link->owner : 0;
    if (!notice || !event || event_coordinated_validate_locked(link) != 0)
        return -1;
    notice->reservation.queue = 0;
    notice->reservation.active = 0u;
    notice->thread = 0;
    notice->generation = 0u;
    if (thread_wait_worker_reserve(&notice->reservation) != 0)
        return -1;
    struct pros_thread *thread = link->registration->thread;
    /*
     * Pin the waiter before claiming a terminal outcome. If reference
     * acquisition fails, the coordinator must remain claimable by a later
     * retry; never leave COMPLETED without an owned worker token.
     */
    if (thread_wait_deferred_retain_locked(thread) != 0) {
        (void)event_cancel_reservation(&notice->reservation);
        return -1;
    }

    int claimed = event_coordinated_claim_locked(link, outcome);
    if (claimed == 2) {
        /*
         * WaitAll has reserved this signal for one member of the set. Manual
         * reset is level-triggered, so its wake_pending marker is unnecessary;
         * auto reset remains reserved on the link until terminal detach.
         */
        if (event->manual_reset) {
            uint32_t index = 0u;
            if (event_waiter_find_locked(event, thread, &index) != 0) {
                (void)thread_wait_deferred_release_locked(thread);
                (void)event_cancel_reservation(&notice->reservation);
                return -1;
            }
            event->wake_pending[index] = 0u;
        } else {
            /* One auto-reset signal is reserved until this WaitAll detaches. */
            event->reserved[0] = 1u;
        }
        int release_rc = thread_wait_deferred_release_locked(thread);
        int cancel_rc = event_cancel_reservation(&notice->reservation);
        return release_rc == 0 && cancel_rc == 0 ? 0 : -1;
    }
    if (claimed == 0) {
        uint32_t state = PROS_WAIT_COORDINATOR_EMPTY;
        if (outcome == PROS_WAIT_OUTCOME_SIGNALED &&
            !((struct pros_event_object *)link->owner)->manual_reset &&
            pros_wait_coordinator_read(&link->registration->coordinator,
                link->generation, &state, 0, 0) == 0 &&
            state >= PROS_WAIT_COORDINATOR_COMPLETED) {
            struct pros_event_object *event =
                (struct pros_event_object *)link->owner;
            uint32_t index = 0u;
            if (event_waiter_find_locked(event, link->registration->thread,
                                         &index) == 0 &&
                !event->reserved[0]) {
                event->wake_pending[index] = 0u;
                event->signaled = 1u;
            }
        }
        int release_rc = thread_wait_deferred_release_locked(thread);
        int cancel_rc = event_cancel_reservation(
            &notice->reservation);
        return release_rc == 0 && cancel_rc == 0 ? 0 : -1;
    }
    if (claimed != 1) {
        (void)thread_wait_deferred_release_locked(thread);
        (void)event_cancel_reservation(&notice->reservation);
        return -1;
    }
    notice->thread = thread;
    notice->generation = link->generation;
    return 1;
}

static int event_coordinated_retry(struct pros_wait_registration_link *link)
{
    struct pros_event_object *event =
        link ? (struct pros_event_object *)link->owner : 0;
    struct event_deferred_notice notice = { { 0, 0u }, 0, 0u };
    if (!event)
        return -1;
    uint64_t flags = object_irq_save();
    if (event_coordinated_validate_locked(link) != 0) {
        object_irq_restore(flags);
        return -1;
    }
    uint32_t index = 0u;
    if (event_waiter_find_locked(event, link->registration->thread,
                                 &index) != 0) {
        object_irq_restore(flags);
        return -1;
    }
    uint32_t outcome =
        (event->object.flags & PROS_OBJECT_FLAG_REVOKED) ?
            PROS_WAIT_OUTCOME_REVOKED :
        (event->wake_pending[index] || event->signaled) ?
            PROS_WAIT_OUTCOME_SIGNALED : PROS_WAIT_OUTCOME_NONE;
    int rc = outcome == PROS_WAIT_OUTCOME_NONE ? 0 :
        event_coordinated_notify_locked(link, outcome, &notice);
    object_irq_restore(flags);
    return rc > 0 ? event_commit_notice(&notice) : rc;
}

static void event_coordinated_post_detach(
    void *owner, struct pros_thread *thread, uint64_t generation,
    uint32_t kind, uint32_t link_index, uint32_t outcome,
    uint32_t winner_index)
{
    (void)thread;
    (void)generation;
    (void)kind;
    (void)link_index;
    (void)winner_index;
    struct pros_event_object *event = (struct pros_event_object *)owner;
    struct event_deferred_notice notice = { { 0, 0u }, 0, 0u };
    struct pros_object_finalize_event finalize = { 0, 0, 0 };
    uint64_t flags = object_irq_save();
    if (event) {
        int assigned_signal_cancelled = event->reserved[0] != 0u &&
            outcome != PROS_WAIT_OUTCOME_SIGNALED;
        int queued_signal_waiting = outcome == PROS_WAIT_OUTCOME_SIGNALED &&
            !event->manual_reset && event->signaled != 0u;
        event->reserved[0] = 0u;
        if ((assigned_signal_cancelled || queued_signal_waiting) &&
            !(event->object.flags & PROS_OBJECT_FLAG_REVOKED)) {
            if (event->waiter_count == 0u) {
                event->signaled = 1u;
            } else {
                event->signaled = 0u;
                event->wake_pending[0] = 1u;
                struct pros_wait_registration_link *next = event->waiters[0];
                if (next && next->ops == &event_coordinated_wait_ops) {
                    (void)event_coordinated_notify_locked(
                        next, PROS_WAIT_OUTCOME_SIGNALED, &notice);
                } else {
                    (void)event_wake_waiters_locked(event, 0, &finalize);
                }
            }
        }
    }
    object_irq_restore(flags);
    if (notice.thread)
        (void)event_commit_notice(&notice);
    object_finalize_dispatch(&finalize);
}

static const struct pros_wait_owner_ops event_coordinated_wait_ops = {
    .kind = PROS_THREAD_WAIT_EVENT,
    .retain_owner = event_coordinated_retain_owner,
    .release_owner = event_coordinated_release_owner,
    .publish_locked = event_coordinated_publish_locked,
    .validate_locked = event_coordinated_validate_locked,
    .claim_locked = event_coordinated_claim_locked,
    .recheck_locked = event_coordinated_recheck_locked,
    .retry = event_coordinated_retry,
    .preflight_cancel = event_coordinated_preflight_cancel,
    .detach_locked = event_coordinated_detach_locked,
    .cancel_locked = event_coordinated_cancel_locked,
    .lock_owner = event_coordinated_lock_owner,
    .unlock_owner = event_coordinated_unlock_owner,
    .post_detach = event_coordinated_post_detach,
};

const struct pros_wait_owner_ops *object_event_coordinated_wait_ops(void)
{
    return &event_coordinated_wait_ops;
}


static int event_wake_coordinated_locked(
    struct pros_event_object *event, struct event_deferred_notice *notices,
    uint32_t *notice_count)
{
    if (!event || !notices || !notice_count)
        return -1;
    for (uint32_t i = 0u; i < event->waiter_count; ++i) {
        struct pros_wait_registration_link *link = event->waiters[i];
        if (!link || link->ops != &event_coordinated_wait_ops)
            continue;
        if (!(event->object.flags & PROS_OBJECT_FLAG_REVOKED) &&
            !event->wake_pending[i])
            continue;
        if (*notice_count >= PROS_EVENT_WAITERS_MAX)
            return -1;
        int rc = event_coordinated_notify_locked(link,
            (event->object.flags & PROS_OBJECT_FLAG_REVOKED) ?
                PROS_WAIT_OUTCOME_REVOKED : PROS_WAIT_OUTCOME_SIGNALED,
            &notices[*notice_count]);
        if (rc < 0)
            return -1;
        if (rc > 0)
            ++*notice_count;
    }
    return 0;
}

static int event_commit_notices(struct event_deferred_notice *notices,
                                uint32_t count)
{
    int rc = 0;
    for (uint32_t i = 0u; i < count; ++i)
        if (event_commit_notice(&notices[i]) != 0)
            rc = -1;
    return rc;
}

static int event_waiter_detach_locked(struct pros_event_object *event,
                                      uint32_t index,
                                      struct pros_object_finalize_event *finalize) {
    if (!event || index >= event->waiter_count || !finalize)
        return -1;
    struct pros_wait_registration_link *link = event->waiters[index];
    struct pros_thread *thread =
        (link && link->registration) ? link->registration->thread : 0;
    if (!thread ||
        !pros_wait_registration_link_valid(link, thread,
            thread->wait_generation, PROS_THREAD_WAIT_EVENT, event))
        return -1;
    /*
     * Prove the retained waiter reference exists, then detach the generation-
     * bound registration before mutating the queue. If unpin validation fails,
     * the waiter remains discoverable in the EVENT queue and its strong object
     * reference remains intact; callers can quarantine/retry without creating
     * an orphaned registration or a READY thread with stale wait metadata.
     */
    if (event->object.refcount < 2u ||
        thread_wait_registration_unpin(thread, PROS_THREAD_WAIT_EVENT,
                                        event) != 0)
        return -1;

    for (uint32_t i = index + 1u; i < event->waiter_count; ++i) {
        event->waiters[i - 1u] = event->waiters[i];
        event->wake_pending[i - 1u] = event->wake_pending[i];
    }
    --event->waiter_count;
    event->waiters[event->waiter_count] = 0;
    event->wake_pending[event->waiter_count] = 0u;
    return object_release_unlocked(&event->object, finalize);
}

static int event_waiter_validate_locked(struct pros_thread *thread,
                                        struct pros_event_object *event)
{
    uint32_t index = 0u;
    int valid = object_event_valid_locked(event) && thread &&
                thread->state == PROS_THREAD_BLOCKED &&
                thread->wait_kind == PROS_THREAD_WAIT_EVENT &&
                thread->wait_channel == event &&
                pros_wait_registration_has_link(&thread->wait_registration,
                    thread, thread->wait_generation,
                    PROS_THREAD_WAIT_EVENT, event) &&
                event_waiter_find_locked(event, thread, &index) == 0;
    (void)index;
    return valid ? 0 : -1;
}

/* Compatibility callback: acquire the EVENT lock exactly once. */
static int event_waiter_validate(struct pros_thread *thread, void *owner)
{
    struct pros_event_object *event = (struct pros_event_object *)owner;
    uint64_t irq_flags = object_irq_save();
    int rc = event_waiter_validate_locked(thread, event);
    object_irq_restore(irq_flags);
    return rc;
}

static int event_waiter_retry_locked(
    struct pros_thread *thread, struct pros_event_object *event,
    struct pros_object_finalize_event *finalize)
{
    uint32_t index = 0u;
    if (!finalize || !object_event_valid_locked(event) || !thread ||
        event_waiter_find_locked(event, thread, &index) != 0)
        return -1;
    int revoked = (event->object.flags & PROS_OBJECT_FLAG_REVOKED) != 0u;
    if (!revoked && !event->wake_pending[index])
        return 0;
    int rc = thread_wake_from_wait_owner_outcome(
        thread, PROS_THREAD_WAIT_EVENT, event,
        revoked ? PROS_WAIT_OUTCOME_REVOKED : PROS_WAIT_OUTCOME_SIGNALED);
    if (rc == 0 &&
        event_waiter_detach_locked(event, index, finalize) != 0)
        return -1;
    return rc;
}

static int event_waiter_retry(struct pros_thread *thread, void *owner)
{
    struct pros_event_object *event = (struct pros_event_object *)owner;
    struct pros_object_finalize_event finalize = {0, 0, 0};
    uint64_t irq_flags = object_irq_save();
    int rc = event_waiter_retry_locked(thread, event, &finalize);
    object_irq_restore(irq_flags);
    object_finalize_dispatch(&finalize);
    return rc;
}

/*
 * Process teardown must not cancel an auto-reset waiter after its signal has
 * been assigned but before the wake has been published. Cancellation would
 * hand that signal to the next waiter, which may belong to the same process
 * being torn down and would invalidate the all-thread preflight. Let the
 * normal owner retry publish/detach this waiter first.
 */
static int event_waiter_preflight_cancel_locked(
    struct pros_thread *thread, struct pros_event_object *event,
    int *assigned_auto_signal_out)
{
    uint32_t index = 0u;
    if (!assigned_auto_signal_out || !object_event_valid_locked(event) ||
        !thread || event_waiter_find_locked(event, thread, &index) != 0)
        return -1;
    *assigned_auto_signal_out = !event->manual_reset &&
        event->wake_pending[index] != 0u &&
        (event->object.flags & PROS_OBJECT_FLAG_REVOKED) == 0u;
    return 0;
}

static int event_waiter_preflight_cancel(struct pros_thread *thread,
                                         void *owner)
{
    struct pros_event_object *event = (struct pros_event_object *)owner;
    int assigned_auto_signal = 0;
    uint64_t irq_flags = object_irq_save();
    int rc = event_waiter_preflight_cancel_locked(
        thread, event, &assigned_auto_signal);
    object_irq_restore(irq_flags);
    return rc != 0 || assigned_auto_signal ? -1 : 0;
}

static int event_waiter_cancel_locked(
    struct pros_thread *thread, struct pros_event_object *event,
    struct pros_object_finalize_event *finalize)
{
    uint32_t index = 0u;
    if (!finalize || !object_event_valid_locked(event) || !thread ||
        event_waiter_find_locked(event, thread, &index) != 0)
        return -1;
    /*
     * Cancellation is a terminal owner transition: retire the typed thread
     * registration while the EVENT lock still protects exact queue membership.
     * The detach below is non-failing after object_event_valid_locked() and
     * the retained waiter reference have been established.
     */
    if (thread_retire_wait_from_owner(thread, PROS_THREAD_WAIT_EVENT,
                                      event) != 0)
        return -1;
    int pending_auto = !event->manual_reset &&
                       event->wake_pending[index] != 0u &&
                       (event->object.flags & PROS_OBJECT_FLAG_REVOKED) == 0u;
    int rc = event_waiter_detach_locked(event, index, finalize);
    if (rc == 0 && pending_auto) {
        if (event->waiter_count != 0u) {
            event->wake_pending[0] = 1u;
            (void)event_wake_waiters_locked(event, 0, finalize);
        } else {
            event->signaled = 1u;
        }
    }
    return rc;
}

static int event_waiter_cancel(struct pros_thread *thread, void *owner)
{
    struct pros_event_object *event = (struct pros_event_object *)owner;
    struct pros_object_finalize_event finalize = {0, 0, 0};
    uint64_t irq_flags = object_irq_save();
    int rc = event_waiter_cancel_locked(thread, event, &finalize);
    object_irq_restore(irq_flags);
    object_finalize_dispatch(&finalize);
    return rc;
}

static const struct pros_thread_wait_ops event_waiter_ops = {
    .validate = event_waiter_validate,
    .preflight_cancel = event_waiter_preflight_cancel,
    .retry = event_waiter_retry,
    .cancel = event_waiter_cancel,
};

int thread_event_wait_ops_match(const struct pros_thread *thread)
{
    if (!thread)
        return 0;
    if (thread->wait_ops == &event_waiter_ops)
        return 1;
    const struct pros_wait_registration *registration =
        &thread->wait_registration;
    if (!registration->coordinator_bound ||
        registration->thread != thread ||
        registration->generation != thread->wait_generation)
        return 0;
    for (uint32_t i = 0u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
        const struct pros_wait_registration_link *link =
            &registration->links[i];
        if (link->linked && link->kind == PROS_THREAD_WAIT_EVENT &&
            link->ops == &event_coordinated_wait_ops &&
            link->generation == thread->wait_generation)
            return 1;
    }
    return 0;
}

/* Caller holds object_handle_lock. Failed enqueue leaves the waiter linked. */
static int event_wake_waiters_locked(struct pros_event_object *event,
                                     int force_wake,
                                     struct pros_object_finalize_event *finalize) {
    if (!event || !finalize || !object_event_valid_locked(event))
        return -1;
    int revoked = (event->object.flags & PROS_OBJECT_FLAG_REVOKED) != 0u;
    uint32_t i = 0u;
    while (i < event->waiter_count) {
        struct pros_wait_registration_link *link = event->waiters[i];
        struct pros_thread *thread =
            (link && link->registration) ? link->registration->thread : 0;
        if (!thread ||
            !pros_wait_registration_link_valid(link, thread,
                thread->wait_generation, PROS_THREAD_WAIT_EVENT, event))
            return -1;
        if (link->ops == &event_coordinated_wait_ops) {
            ++i;
            continue;
        }
        if (!force_wake && !revoked && !event->wake_pending[i]) {
            ++i;
            continue;
        }
        int rc = thread_wake_from_wait_owner_outcome(
            thread, PROS_THREAD_WAIT_EVENT, event,
            revoked ? PROS_WAIT_OUTCOME_REVOKED :
                      PROS_WAIT_OUTCOME_SIGNALED);
        if (rc != 0) {
            ++i;
            if (!event->manual_reset)
                break;
            continue;
        }
        if (event_waiter_detach_locked(event, i, finalize) != 0)
            return -1;
        if (!event->manual_reset && !revoked)
            break;
    }
    return 0;
}

int object_event_init(struct pros_event_object *event, int manual_reset,
                      int initially_signaled) {
    if (!event || (manual_reset != 0 && manual_reset != 1) ||
        (initially_signaled != 0 && initially_signaled != 1))
        return -1;
    object_init(&event->object, PROS_OBJECT_EVENT);
    uint64_t irq_flags = object_irq_save();
    event->manual_reset = (uint8_t)manual_reset;
    event->signaled = (uint8_t)initially_signaled;
    for (uint32_t i = 0u; i < sizeof(event->reserved); ++i)
        event->reserved[i] = 0u;
    event->waiter_count = 0u;
    for (uint32_t i = 0u; i < PROS_EVENT_WAITERS_MAX; ++i) {
        event->waiters[i] = 0;
        event->wake_pending[i] = 0u;
    }
    object_irq_restore(irq_flags);
    return 0;
}

/*
 * Attach the shared deadline owner to an already-ARMING coordinated wait.
 * The primary owner publishes its link first; this helper adds the deadline
 * link under the same object lock used by the heap and thread wait metadata.
 */
int object_wait_deadline_attach(struct pros_thread *thread,
                                uint64_t deadline_ticks)
{
    struct pros_wait_owner_release release = {
        0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
    };
    if (!thread)
        return -1;
    uint64_t irq_flags = object_irq_save();
    if (thread_current() != thread || thread->state != PROS_THREAD_RUNNING ||
        thread->wait_deadline_active != 0u ||
        thread->wait_deadline_reserved != 0u ||
        thread->wait_registration.state != PROS_WAIT_REGISTRATION_ACTIVE ||
        thread->wait_registration.link_count != 1u ||
        thread->wait_registration.thread != thread ||
        thread->wait_registration.generation == 0u) {
        object_irq_restore(irq_flags);
        return -1;
    }
    if (!object_wait_deadlines_initialized) {
        pros_wait_deadline_queue_init(&object_wait_deadlines);
        object_wait_deadlines_initialized = 1u;
        object_wait_deadline_refresh_next_locked();
    }
    thread->wait_deadline_ticks = deadline_ticks;
    thread->wait_deadline_active = 1u;
    int rc = thread_wait_registration_publish_link_with_ops(
        thread, PROS_THREAD_WAIT_DEADLINE, thread,
        &deadline_wait_owner_ops, &release);
    if (rc != 0) {
        thread->wait_deadline_active = 0u;
        thread->wait_deadline_ticks = 0u;
    }
    object_irq_restore(irq_flags);
    if (release.state == PROS_WAIT_OWNER_RELEASE_PENDING &&
        thread_wait_owner_release_dispatch(&release) != 0)
        return -1;
    return rc == 0 ? 0 : -1;
}

static int object_event_wait_block_internal(
    struct pros_event_object *event, int finite_deadline,
    uint64_t deadline_ticks)
{
    struct pros_thread *thread;
    uint64_t irq_flags = object_irq_save();
    thread = thread_current();
    if (!thread) {
        object_irq_restore(irq_flags);
        return -1;
    }
    if (!object_event_valid_locked(event) ||
        (event->object.flags & PROS_OBJECT_FLAG_REVOKED) != 0u) {
        object_irq_restore(irq_flags);
        return -1;
    }
    if (event->signaled) {
        if (!event->manual_reset)
            event->signaled = 0u;
        object_irq_restore(irq_flags);
        return 1;
    }
    if (!thread_wait_worker_is_started() || !thread_wait_worker_is_ready()) {
        object_irq_restore(irq_flags);
        return -1;
    }
    if (event->waiter_count >= PROS_EVENT_WAITERS_MAX ||
        event->object.refcount == UINT32_MAX ||
        thread->wait_deadline_active != 0u ||
        thread->wait_deadline_reserved != 0u ||
        thread->wait_deadline_ticks != 0u) {
        object_irq_restore(irq_flags);
        return -1;
    }
    if (finite_deadline) {
        if (!object_wait_deadlines_initialized) {
            pros_wait_deadline_queue_init(&object_wait_deadlines);
            object_wait_deadlines_initialized = 1u;
            object_wait_deadline_refresh_next_locked();
        }
        thread->wait_deadline_ticks = deadline_ticks;
        thread->wait_deadline_active = 1u;
    }
    if (thread_wait_registration_begin_coordinated(
            thread, finite_deadline ? 2u : 1u) != 0) {
        thread->wait_deadline_ticks = 0u;
        thread->wait_deadline_active = 0u;
        object_irq_restore(irq_flags);
        return -1;
    }

    struct pros_wait_owner_release release = {
        0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
    };
    int publish_rc = thread_wait_registration_publish_link_with_ops(
        thread, PROS_THREAD_WAIT_EVENT, event,
        &event_coordinated_wait_ops, &release);
    if (publish_rc == 0 && finite_deadline) {
        publish_rc = thread_wait_registration_publish_link_with_ops(
            thread, PROS_THREAD_WAIT_DEADLINE, thread,
            &deadline_wait_owner_ops, &release);
    }
    object_irq_restore(irq_flags);
    if (publish_rc != 0) {
        if (release.state == PROS_WAIT_OWNER_RELEASE_PENDING)
            (void)thread_wait_owner_release_dispatch(&release);
        if (thread->wait_registration.link_count == 0u) {
            if (thread->wait_registration.state ==
                PROS_WAIT_REGISTRATION_ACTIVE)
                (void)thread_wait_registration_abort_coordinated(thread);
        } else {
            (void)thread_wait_registration_abort_and_drain_coordinated(thread);
        }
        thread->wait_deadline_ticks = 0u;
        thread->wait_deadline_active = 0u;
        return -1;
    }
    int arm_rc = thread_wait_registration_arm_and_block_coordinated(thread);
    if (arm_rc == 0 || arm_rc == 1)
        return arm_rc;
    (void)thread_wait_registration_cancel_and_drain_coordinated(thread);
    return -1;
}

int object_event_wait_block(struct pros_event_object *event)
{
    return object_event_wait_block_internal(event, 0, 0u);
}

int object_event_wait_block_until(struct pros_event_object *event,
                                  uint64_t deadline_ticks)
{
    return object_event_wait_block_internal(event, 1, deadline_ticks);
}

/*
 * Register one thread against a bounded set of EVENT objects. The owner lock
 * spans validation, all queue publications, and the final condition snapshot;
 * no object can disappear or change signal state between those steps.
 * Returns 1 for an immediate completion, 0 when blocked, and -1 on failure.
 */
static int object_event_wait_many_internal(
    struct pros_event_object *const *events, uint32_t count,
    uint32_t wait_mode, int finite_deadline, uint64_t deadline_ticks,
    uint32_t *winner_index_out)
{
    struct pros_thread *thread;
    uint64_t irq_flags;
    int all_signaled = 1;
    uint32_t first_signaled = PROS_WAIT_WINNER_NONE;
    if (winner_index_out)
        *winner_index_out = PROS_WAIT_WINNER_NONE;
    if (!events || count == 0u || count > PROS_WAIT_SET_MAX_OBJECTS ||
        (wait_mode != PROS_WAIT_SET_ANY && wait_mode != PROS_WAIT_SET_ALL))
        return -1;

    irq_flags = object_irq_save();
    for (uint32_t i = 0u; i < count; ++i) {
        struct pros_event_object *event = events[i];
        if (!object_event_valid_locked(event) ||
            (event->object.flags & PROS_OBJECT_FLAG_REVOKED) != 0u) {
            object_irq_restore(irq_flags);
            return -1;
        }
        for (uint32_t j = 0u; j < i; ++j) {
            if (events[j] == event) {
                object_irq_restore(irq_flags);
                return -1;
            }
        }
        if (event->signaled) {
            if (first_signaled == PROS_WAIT_WINNER_NONE)
                first_signaled = i;
        } else {
            all_signaled = 0;
        }
    }
    if (wait_mode == PROS_WAIT_SET_ANY &&
        first_signaled != PROS_WAIT_WINNER_NONE) {
        struct pros_event_object *event = events[first_signaled];
        if (!event->manual_reset)
            event->signaled = 0u;
        if (winner_index_out)
            *winner_index_out = first_signaled;
        object_irq_restore(irq_flags);
        return 1;
    }
    if (wait_mode == PROS_WAIT_SET_ALL && all_signaled) {
        for (uint32_t i = 0u; i < count; ++i)
            if (!events[i]->manual_reset)
                events[i]->signaled = 0u;
        object_irq_restore(irq_flags);
        return 1;
    }
    thread = thread_current();
    if (!thread || !thread_wait_worker_is_started() ||
        !thread_wait_worker_is_ready() ||
        thread->wait_deadline_active != 0u ||
        thread->wait_deadline_reserved != 0u) {
        object_irq_restore(irq_flags);
        return -1;
    }
    for (uint32_t i = 0u; i < count; ++i) {
        if (events[i]->waiter_count >= PROS_EVENT_WAITERS_MAX ||
            events[i]->object.refcount == UINT32_MAX) {
            object_irq_restore(irq_flags);
            return -1;
        }
    }
    if (finite_deadline) {
        if (!object_wait_deadlines_initialized) {
            pros_wait_deadline_queue_init(&object_wait_deadlines);
            object_wait_deadlines_initialized = 1u;
            object_wait_deadline_refresh_next_locked();
        }
        thread->wait_deadline_ticks = deadline_ticks;
        thread->wait_deadline_active = 1u;
    }
    uint32_t expected_links = count + (finite_deadline ? 1u : 0u);
    if (thread_wait_registration_begin_coordinated_mode(
            thread, expected_links, wait_mode, count) != 0) {
        thread->wait_deadline_ticks = 0u;
        thread->wait_deadline_active = 0u;
        object_irq_restore(irq_flags);
        return -1;
    }

    uint32_t published = 0u;
    struct pros_wait_owner_release pending_release = {
        0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
    };
    for (; published < count; ++published) {
        if (thread_wait_registration_publish_link_with_ops(
                thread, PROS_THREAD_WAIT_EVENT, events[published],
                &event_coordinated_wait_ops, &pending_release) != 0)
            break;
    }
    int publish_failed = published != count;
    if (!publish_failed && finite_deadline &&
        thread_wait_registration_publish_link_with_ops(
            thread, PROS_THREAD_WAIT_DEADLINE, thread,
            &deadline_wait_owner_ops, &pending_release) != 0)
        publish_failed = 1;
    object_irq_restore(irq_flags);

    uint32_t expected_published = count + (finite_deadline ? 1u : 0u);
    if (publish_failed ||
        thread->wait_registration.link_count != expected_published) {
        if (pending_release.state == PROS_WAIT_OWNER_RELEASE_PENDING)
            (void)thread_wait_owner_release_dispatch(&pending_release);
        if (thread->wait_registration.link_count == 0u)
            (void)thread_wait_registration_abort_coordinated(thread);
        else
            (void)thread_wait_registration_abort_and_drain_coordinated(thread);
        thread->wait_deadline_ticks = 0u;
        thread->wait_deadline_active = 0u;
        return -1;
    }

    int arm_rc = thread_wait_registration_arm_and_block_coordinated(thread);
    if (arm_rc < 0) {
        (void)thread_wait_registration_cancel_and_drain_coordinated(thread);
        return -1;
    }
    if (arm_rc == 1 && winner_index_out &&
        wait_mode == PROS_WAIT_SET_ANY) {
        uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
        uint32_t winner = PROS_WAIT_WINNER_NONE;
        if (pros_wait_completion_read(&thread->wait_completion,
                &outcome, &winner) != 1)
            return -1;
        if (outcome == PROS_WAIT_OUTCOME_SIGNALED) {
            if (winner >= count)
                return -1;
            *winner_index_out = winner;
        } else if (outcome != PROS_WAIT_OUTCOME_TIMED_OUT) {
            return -1;
        }
    }
    return arm_rc;
}

/*
 * Resolve the stable owner address and typed operations for a waitable object.
 * PROCESS embeds its object at offset zero; THREAD embeds it after the
 * assembly-sensitive scheduler prefix, so use offsetof rather than a cast.
 */
static int object_waitable_owner_info(
    struct pros_object *object, void **owner_out, uint32_t *kind_out,
    const struct pros_wait_owner_ops **ops_out)
{
    if (!object || !owner_out || !kind_out || !ops_out)
        return -1;
    *owner_out = 0;
    *kind_out = PROS_THREAD_WAIT_NONE;
    *ops_out = 0;

    switch (object->type) {
    case PROS_OBJECT_EVENT:
        *owner_out = (struct pros_event_object *)object;
        *kind_out = PROS_THREAD_WAIT_EVENT;
        *ops_out = object_event_coordinated_wait_ops();
        break;
    case PROS_OBJECT_PROCESS:
        *owner_out = (struct pros_process *)(
            (uint8_t *)object - offsetof(struct pros_process, object));
        *kind_out = PROS_THREAD_WAIT_PROCESS;
        *ops_out = process_coordinated_wait_ops();
        break;
    case PROS_OBJECT_THREAD:
        *owner_out = (struct pros_thread *)(
            (uint8_t *)object - offsetof(struct pros_thread, waitable_object));
        *kind_out = PROS_THREAD_WAIT_THREAD;
        *ops_out = thread_coordinated_wait_ops();
        break;
    default:
        return -1;
    }
    return *owner_out && pros_wait_owner_ops_valid(*ops_out, *kind_out)
        ? 0 : -1;
}

/*
 * Generic PROCESS/THREAD/EVENT WaitAny/WaitAll implementation. Immediate
 * readiness is sampled under the UP object IRQ gate; PROCESS/THREAD queries
 * use their matching IRQ gates (which preserve the already-disabled IF).
 * Blocking registration then publishes one generation-bound owner link per
 * object and, when finite, one final deadline link. Owner locks are acquired
 * one at a time; no cross-owner lock nesting is introduced.
 */
int object_waitable_wait_many(struct pros_object *const *objects,
                              uint32_t count, uint32_t wait_mode,
                              uint32_t finite_deadline,
                              uint64_t deadline_ticks,
                              uint32_t *winner_index_out)
{
    struct pros_thread *thread;
    void *owners[PROS_WAIT_SET_MAX_OBJECTS];
    uint32_t kinds[PROS_WAIT_SET_MAX_OBJECTS];
    const struct pros_wait_owner_ops *ops[PROS_WAIT_SET_MAX_OBJECTS];
    uint32_t first_signaled = PROS_WAIT_WINNER_NONE;
    int all_signaled = 1;

    if (winner_index_out)
        *winner_index_out = PROS_WAIT_WINNER_NONE;
    if (!objects || count == 0u || count > PROS_WAIT_SET_MAX_OBJECTS ||
        (wait_mode != PROS_WAIT_SET_ANY && wait_mode != PROS_WAIT_SET_ALL) ||
        finite_deadline > 1u)
        return -1;

    thread = thread_current();
    if (!thread)
        return -1;

    for (uint32_t i = 0u; i < count; ++i) {
        if (object_waitable_owner_info(objects[i], &owners[i], &kinds[i],
                                       &ops[i]) != 0)
            return -1;
        for (uint32_t j = 0u; j < i; ++j)
            if (objects[j] == objects[i])
                return -1;
    }

    /*
     * Fast path preserves nonblocking waits before the deferred worker starts.
     * The object gate excludes EVENT mutation; process/thread state queries
     * enter their own IRQ-exclusion domains without acquiring another spinlock.
     */
    uint64_t flags = object_irq_save();
    for (uint32_t i = 0u; i < count; ++i) {
        int signaled;
        if (kinds[i] == PROS_THREAD_WAIT_EVENT) {
            struct pros_event_object *event =
                (struct pros_event_object *)owners[i];
            if (!object_event_valid_locked(event) ||
                (event->object.flags & PROS_OBJECT_FLAG_REVOKED) != 0u) {
                object_irq_restore(flags);
                return -1;
            }
            signaled = event->signaled ? 1 : 0;
        } else if (kinds[i] == PROS_THREAD_WAIT_PROCESS) {
            signaled = process_object_is_signaled(
                (struct pros_process *)owners[i]);
        } else {
            signaled = thread_object_is_signaled(
                (struct pros_thread *)owners[i]);
        }
        if (signaled < 0) {
            object_irq_restore(flags);
            return -1;
        }
        if (signaled) {
            if (first_signaled == PROS_WAIT_WINNER_NONE)
                first_signaled = i;
        } else {
            all_signaled = 0;
        }
    }

    if (wait_mode == PROS_WAIT_SET_ANY &&
        first_signaled != PROS_WAIT_WINNER_NONE) {
        if (kinds[first_signaled] == PROS_THREAD_WAIT_EVENT) {
            struct pros_event_object *event =
                (struct pros_event_object *)owners[first_signaled];
            if (!event->manual_reset)
                event->signaled = 0u;
        }
        if (winner_index_out)
            *winner_index_out = first_signaled;
        object_irq_restore(flags);
        return 1;
    }
    if (wait_mode == PROS_WAIT_SET_ALL && all_signaled) {
        for (uint32_t i = 0u; i < count; ++i) {
            if (kinds[i] == PROS_THREAD_WAIT_EVENT) {
                struct pros_event_object *event =
                    (struct pros_event_object *)owners[i];
                if (!event->manual_reset)
                    event->signaled = 0u;
            }
        }
        object_irq_restore(flags);
        return 1;
    }

    if (!thread_wait_worker_is_started() ||
        !thread_wait_worker_is_ready() ||
        thread->wait_deadline_active != 0u ||
        thread->wait_deadline_reserved != 0u ||
        thread->wait_deadline_ticks != 0u) {
        object_irq_restore(flags);
        return -1;
    }

    if (finite_deadline) {
        if (!object_wait_deadlines_initialized) {
            pros_wait_deadline_queue_init(&object_wait_deadlines);
            object_wait_deadlines_initialized = 1u;
            object_wait_deadline_refresh_next_locked();
        }
        thread->wait_deadline_ticks = deadline_ticks;
        thread->wait_deadline_active = 1u;
    }

    uint32_t expected_links = count + (finite_deadline ? 1u : 0u);
    if (thread_wait_registration_begin_coordinated_mode(
            thread, expected_links, wait_mode, count) != 0) {
        thread->wait_deadline_ticks = 0u;
        thread->wait_deadline_active = 0u;
        object_irq_restore(flags);
        return -1;
    }
    object_irq_restore(flags);

    struct pros_wait_owner_release pending_release = {
        0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
    };
    uint32_t published = 0u;
    for (; published < count; ++published) {
        uint64_t owner_token = 0u;
        if (ops[published]->lock_owner(owners[published],
                                       &owner_token) != 0)
            break;
        int publish_rc = thread_wait_registration_publish_link_with_ops(
            thread, kinds[published], owners[published], ops[published],
            &pending_release);
        ops[published]->unlock_owner(owners[published], owner_token);
        int release_rc = 0;
        if (pending_release.state == PROS_WAIT_OWNER_RELEASE_PENDING)
            release_rc = thread_wait_owner_release_dispatch(&pending_release);
        if (publish_rc != 0 || release_rc != 0)
            break;
    }

    int publish_failed = published != count;
    if (!publish_failed && finite_deadline) {
        uint64_t deadline_token = 0u;
        if (deadline_wait_owner_ops.lock_owner(thread, &deadline_token) != 0) {
            publish_failed = 1;
        } else {
            int publish_rc = thread_wait_registration_publish_link_with_ops(
                thread, PROS_THREAD_WAIT_DEADLINE, thread,
                &deadline_wait_owner_ops, &pending_release);
            deadline_wait_owner_ops.unlock_owner(thread, deadline_token);
            int release_rc = 0;
            if (pending_release.state == PROS_WAIT_OWNER_RELEASE_PENDING)
                release_rc =
                    thread_wait_owner_release_dispatch(&pending_release);
            if (publish_rc != 0 || release_rc != 0)
                publish_failed = 1;
        }
    }

    uint32_t expected_published = count + (finite_deadline ? 1u : 0u);
    if (publish_failed ||
        thread->wait_registration.link_count != expected_published) {
        if (pending_release.state == PROS_WAIT_OWNER_RELEASE_PENDING &&
            thread_wait_owner_release_dispatch(&pending_release) != 0)
            return -1;
        if (thread->wait_registration.link_count == 0u) {
            if (thread_wait_registration_abort_coordinated(thread) != 0)
                return -1;
        } else if (thread_wait_registration_abort_and_drain_coordinated(
                       thread) != 0) {
            return -1;
        }
        thread->wait_deadline_ticks = 0u;
        thread->wait_deadline_active = 0u;
        return -1;
    }

    int arm_rc = thread_wait_registration_arm_and_block_coordinated(thread);
    if (arm_rc < 0) {
        if (thread_wait_registration_cancel_and_drain_coordinated(thread) != 0)
            return -1;
        return -1;
    }
    if (arm_rc == 1 && winner_index_out &&
        wait_mode == PROS_WAIT_SET_ANY) {
        uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
        uint32_t winner = PROS_WAIT_WINNER_NONE;
        if (pros_wait_completion_read(&thread->wait_completion,
                &outcome, &winner) != 1)
            return -1;
        if (outcome == PROS_WAIT_OUTCOME_SIGNALED) {
            if (winner >= count)
                return -1;
            *winner_index_out = winner;
        } else if (outcome != PROS_WAIT_OUTCOME_TIMED_OUT) {
            return -1;
        }
    }
    return arm_rc;
}

int object_event_wait_many(struct pros_event_object *const *events,
                           uint32_t count, uint32_t wait_mode,
                           uint32_t *winner_index_out)
{
    return object_event_wait_many_internal(events, count, wait_mode, 0, 0u,
                                           winner_index_out);
}

int object_event_wait_many_until(struct pros_event_object *const *events,
                                 uint32_t count, uint32_t wait_mode,
                                 uint64_t deadline_ticks,
                                 uint32_t *winner_index_out)
{
    return object_event_wait_many_internal(events, count, wait_mode, 1,
                                           deadline_ticks, winner_index_out);
}

int object_event_set(struct pros_event_object *event) {
    struct pros_object_finalize_event finalize = {0, 0, 0};
    struct event_deferred_notice notices[PROS_EVENT_WAITERS_MAX] = { 0 };
    uint32_t notice_count = 0u;
    uint64_t irq_flags = object_irq_save();
    if (!object_event_valid_locked(event) ||
        (event->object.flags & PROS_OBJECT_FLAG_REVOKED) != 0u) {
        object_irq_restore(irq_flags);
        return -1;
    }
    /* Boolean state prevents repeated auto-reset sets from accumulating. */
    event->signaled = 1u;
    if (!event->manual_reset && event->waiter_count != 0u) {
        /*
         * Do not accumulate a second SetEvent while an auto-reset signal is
         * already reserved for a partial WaitAll registration.
         */
        if (!event->reserved[0])
            event->wake_pending[0] = 1u;
        event->signaled = 0u; /* Signal has been assigned/reserved. */
    } else if (event->manual_reset) {
        for (uint32_t i = 0u; i < event->waiter_count; ++i)
            event->wake_pending[i] = 1u;
    }
    int rc = event_wake_waiters_locked(event, 0, &finalize);
    if (event_wake_coordinated_locked(event, notices, &notice_count) != 0)
        rc = -1;
    object_irq_restore(irq_flags);
    object_finalize_dispatch(&finalize);
    if (event_commit_notices(notices, notice_count) != 0)
        rc = -1;
    return rc;
}

int object_event_reset(struct pros_event_object *event) {
    uint64_t irq_flags = object_irq_save();
    if (!object_event_valid_locked(event) ||
        (event->object.flags & PROS_OBJECT_FLAG_REVOKED) != 0u) {
        object_irq_restore(irq_flags);
        return -1;
    }
    /*
     * A manual-reset event may have contributed a partial WaitAll signal.
     * Reset retracts that readiness while the shared coordinator is pending;
     * completed waits are immutable and are left untouched.
     */
    if (event->manual_reset) {
        for (uint32_t i = 0u; i < event->waiter_count; ++i) {
            struct pros_wait_registration_link *link = event->waiters[i];
            uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
            if (!link || link->ops != &event_coordinated_wait_ops)
                continue;
            if (pros_wait_coordinator_read(&link->registration->coordinator,
                    link->generation, &coordinator_state, 0, 0) != 0) {
                object_irq_restore(irq_flags);
                return -1;
            }
            if (coordinator_state == PROS_WAIT_COORDINATOR_PENDING &&
                link->registration->coordinator.wait_mode ==
                    PROS_WAIT_SET_ALL &&
                pros_wait_registration_clear_link_signal(link) != 0) {
                object_irq_restore(irq_flags);
                return -1;
            }
            /* Reset retracts every pending level-triggered notification. */
            event->wake_pending[i] = 0u;
        }
    }
    event->signaled = 0u;
    object_irq_restore(irq_flags);
    return 0;
}

int object_event_try_acquire(struct pros_event_object *event) {
    uint64_t irq_flags = object_irq_save();
    if (!object_event_valid_locked(event) ||
        (event->object.flags & PROS_OBJECT_FLAG_REVOKED) != 0u) {
        object_irq_restore(irq_flags);
        return -1;
    }
    if (!event->signaled) {
        object_irq_restore(irq_flags);
        return 0;
    }
    if (!event->manual_reset)
        event->signaled = 0u;
    object_irq_restore(irq_flags);
    return 1;
}

int object_event_is_signaled(struct pros_event_object *event) {
    uint64_t irq_flags = object_irq_save();
    if (!object_event_valid_locked(event) ||
        (event->object.flags & PROS_OBJECT_FLAG_REVOKED) != 0u) {
        object_irq_restore(irq_flags);
        return -1;
    }
    int signaled = event->signaled ? 1 : 0;
    object_irq_restore(irq_flags);
    return signaled;
}

void handle_table_init(struct pros_handle_table *table) {
    if (!table) return;
    uint64_t irq_flags = object_irq_save();

    for (uint32_t i = 0; i < PROSENJIT_HANDLE_MAX; ++i) {
        table->entries[i].object = 0;
        table->entries[i].generation = 1;
        table->entries[i].reserved = 0;
        table->entries[i].rights = 0;
    }
    object_irq_restore(irq_flags);
}

static uint64_t handle_alloc_unlocked(struct pros_handle_table *table,
                                      struct pros_object *object,
                                      uint64_t rights) {
    if (!table || !object || object->type == PROS_OBJECT_NONE ||
        object->subtype != PROS_OBJECT_SUBTYPE_GENERIC ||
        object->reserved != 0u || object->flags != 0u || object->refcount == 0u ||
        object->refcount == UINT32_MAX || rights == 0u ||
        (rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u)
        return PROSENJIT_HANDLE_INVALID;
    for (uint32_t i = 1; i < PROSENJIT_HANDLE_MAX; ++i) {
        struct pros_handle_entry *entry = &table->entries[i];
        if (!entry->object && entry->reserved == 0u &&
            entry->rights == 0u && entry->generation != 0u &&
            entry->generation != UINT16_MAX) {
            ++object->refcount;
            entry->object = object;
            entry->rights = rights;
            return make_handle(i, entry->generation);
        }
    }
    return PROSENJIT_HANDLE_INVALID;
}

uint64_t handle_alloc(struct pros_handle_table *table,
                      struct pros_object *object,
                      uint64_t rights) {
    uint64_t irq_flags = object_irq_save();
    if (!table || !object || object->type == PROS_OBJECT_NONE ||
        object->subtype != PROS_OBJECT_SUBTYPE_GENERIC ||
        object->reserved != 0u || object->flags != 0u || object->refcount == 0u ||
        rights == 0u || (rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u) {
        object_irq_restore(irq_flags);
        return PROSENJIT_HANDLE_INVALID;
    }

    for (uint32_t i = 1; i < PROSENJIT_HANDLE_MAX; ++i) {
        struct pros_handle_entry *entry = &table->entries[i];
        if (!entry->object && entry->reserved == 0u &&
            entry->rights == 0u && entry->generation != 0u &&
            entry->generation != UINT16_MAX) {
            if (object->refcount == UINT32_MAX) {
                object_irq_restore(irq_flags);
                return PROSENJIT_HANDLE_INVALID;
            }
            ++object->refcount;
            entry->object = object;
            entry->rights = rights;
            uint64_t handle = make_handle(i, entry->generation);
            object_irq_restore(irq_flags);
            return handle;
        }
    }

    object_irq_restore(irq_flags);
    return PROSENJIT_HANDLE_INVALID;
}

int handle_check(const struct pros_handle_table *table,
                 uint64_t handle,
                 uint64_t required_rights,
                 uint16_t expected_type) {
    uint64_t irq_flags = object_irq_save();
    uint32_t slot;
    uint16_t generation;
    int rc = -1;
    if (!table || (required_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        handle_decode(handle, &slot, &generation) != 0)
        goto out;

    const struct pros_handle_entry *entry = &table->entries[slot];
    if (!entry->object || entry->generation != generation ||
        entry->reserved != 0u || entry->rights == 0u ||
        (entry->rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        entry->object->type == PROS_OBJECT_NONE ||
        entry->object->flags != 0u || entry->object->refcount == 0u)
        goto out;

    if (expected_type != PROS_OBJECT_NONE &&
        entry->object->type != expected_type)
        goto out;
    if ((entry->rights & required_rights) != required_rights)
        goto out;
    rc = 0;
out:
    object_irq_restore(irq_flags);
    return rc;
}

static int handle_table_can_close_all_unlocked(
    const struct pros_handle_table *table) {
    if (!table)
        return -1;
    for (uint32_t i = 0; i < PROSENJIT_HANDLE_MAX; ++i) {
        const struct pros_handle_entry *entry = &table->entries[i];
        if (entry->reserved != 0u || entry->generation == 0u)
            return -1;
        if (i == 0u) {
            if (entry->object || entry->rights != 0u)
                return -1;
            continue;
        }
        if (!entry->object) {
            if (entry->rights != 0u)
                return -1;
            continue;
        }
        if (entry->object->type == PROS_OBJECT_NONE ||
            (entry->object->flags & ~PROS_OBJECT_FLAGS_ALL) != 0u ||
            entry->object->refcount == 0u || entry->rights == 0u ||
            (entry->rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u)
            return -1;
        uint32_t table_refs = 0u;
        for (uint32_t j = 1; j < PROSENJIT_HANDLE_MAX; ++j)
            if (table->entries[j].object == entry->object)
                ++table_refs;
        if (entry->object->refcount < table_refs)
            return -1;
    }
    return 0;
}

int handle_table_can_close_all(const struct pros_handle_table *table) {
    uint64_t irq_flags = object_irq_save();
    int rc = -1;
    if (!table)
        goto out;

    /* Validate the complete table before dropping any object reference. */
    for (uint32_t i = 0; i < PROSENJIT_HANDLE_MAX; ++i) {
        const struct pros_handle_entry *entry = &table->entries[i];
        if (entry->reserved != 0u || entry->generation == 0u)
            goto out;
        if (i == 0u) {
            if (entry->object || entry->rights != 0u)
                goto out;
            continue;
        }
        if (!entry->object) {
            if (entry->rights != 0u)
                goto out;
            continue;
        }
        if (entry->object->type == PROS_OBJECT_NONE ||
            (entry->object->flags & ~PROS_OBJECT_FLAGS_ALL) != 0u ||
            entry->object->refcount == 0u ||
            entry->rights == 0u ||
            (entry->rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u)
            goto out;

        uint32_t table_refs = 0u;
        for (uint32_t j = 1; j < PROSENJIT_HANDLE_MAX; ++j)
            if (table->entries[j].object == entry->object)
                ++table_refs;
        if (entry->object->refcount < table_refs)
            goto out;
    }
    rc = 0;
out:
    object_irq_restore(irq_flags);
    return rc;
}

int handle_table_close_all(struct pros_handle_table *table) {
    struct pros_object_finalize_event events[PROSENJIT_HANDLE_MAX];
    uint32_t event_count = 0u;
    uint64_t irq_flags = object_irq_save();
    if (handle_table_can_close_all_unlocked(table) != 0) {
        object_irq_restore(irq_flags);
        return -1;
    }

    /* The global SMP spin lock keeps preflight and commit indivisible. */
    for (uint32_t i = 1; i < PROSENJIT_HANDLE_MAX; ++i) {
        if (table->entries[i].object) {
            uint64_t handle = make_handle(i, table->entries[i].generation);
            struct pros_object_finalize_event event = {0, 0, 0};
            if (handle_close_unlocked(table, handle, &event) != 0) {
                object_irq_restore(irq_flags);
                return -1;
            }
            if (event.callback)
                events[event_count++] = event;
        }
    }
    object_irq_restore(irq_flags);
    for (uint32_t i = 0; i < event_count; ++i)
        object_finalize_dispatch(&events[i]);
    return 0;
}

static int handle_close_unlocked(struct pros_handle_table *table,
                                 uint64_t handle,
                                 struct pros_object_finalize_event *event) {
    uint32_t slot;
    uint16_t generation;
    if (!table || handle_decode(handle, &slot, &generation) != 0)
        return -1;

    struct pros_handle_entry *entry = &table->entries[slot];
    if (!entry->object || entry->generation != generation ||
        entry->reserved != 0u || entry->rights == 0u ||
        (entry->rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        entry->object->type == PROS_OBJECT_NONE ||
        (entry->object->flags & ~PROS_OBJECT_FLAGS_ALL) != 0u || entry->object->refcount == 0u) {
        return -1;
    }

    struct pros_object *object = entry->object;
    entry->object = 0;
    entry->rights = 0;
    /*
     * Never wrap a handle generation. A wrapped generation would allow a
     * very old stale handle value to become valid again after enough reuse.
     * Retire that slot permanently instead; other slots remain available.
     */
    if (entry->generation != UINT16_MAX)
        ++entry->generation;

    return object_release_unlocked(object, event);
}

int handle_close(struct pros_handle_table *table, uint64_t handle) {
    struct pros_object_finalize_event event = {0, 0, 0};
    uint64_t irq_flags = object_irq_save();
    int rc = handle_close_unlocked(table, handle, &event);
    object_irq_restore(irq_flags);
    object_finalize_dispatch(&event);
    return rc;
}

uint64_t handle_duplicate(struct pros_handle_table *table,
                          uint64_t source_handle,
                          uint64_t requested_rights) {
    uint64_t irq_flags = object_irq_save();
    uint32_t slot;
    uint16_t generation;
    uint64_t result = PROSENJIT_HANDLE_INVALID;
    if (!table || requested_rights == 0u ||
        (requested_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        handle_decode(source_handle, &slot, &generation) != 0)
        goto out;

    struct pros_handle_entry *source = &table->entries[slot];
    if (!source->object || source->generation != generation ||
        source->reserved != 0u || source->rights == 0u ||
        (source->rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        source->object->type == PROS_OBJECT_NONE ||
        source->object->flags != 0u || source->object->refcount == 0u)
        goto out;

    /* Duplication can only attenuate authority; it can never add rights. */
    if ((source->rights & PROSENJIT_CAP_DUPLICATE) == 0u ||
        (requested_rights & ~source->rights) != 0u)
        goto out;

    result = handle_alloc_unlocked(table, source->object, requested_rights);
out:
    object_irq_restore(irq_flags);
    return result;
}

uint64_t handle_transfer_copy(struct pros_handle_table *source_table,
                              struct pros_handle_table *target_table,
                              uint64_t source_handle,
                              uint64_t requested_rights) {
    uint64_t irq_flags = object_irq_save();
    uint32_t slot;
    uint16_t generation;
    uint64_t result = PROSENJIT_HANDLE_INVALID;
    if (!source_table || !target_table || requested_rights == 0u ||
        (requested_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        handle_decode(source_handle, &slot, &generation) != 0)
        goto out;

    struct pros_handle_entry *source = &source_table->entries[slot];
    if (!source->object || source->generation != generation ||
        source->reserved != 0u || source->rights == 0u ||
        (source->rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        source->object->type == PROS_OBJECT_NONE ||
        source->object->flags != 0u || source->object->refcount == 0u)
        goto out;

    /* Copy-transfer attenuates authority; the source remains valid. */
    if ((source->rights & PROSENJIT_CAP_TRANSFER) == 0u ||
        (requested_rights & ~source->rights) != 0u)
        goto out;

    result = handle_alloc_unlocked(target_table, source->object, requested_rights);
out:
    object_irq_restore(irq_flags);
    return result;
}

uint64_t handle_transfer_move(struct pros_handle_table *source_table,
                              struct pros_handle_table *target_table,
                              uint64_t source_handle,
                              uint64_t requested_rights) {
    struct pros_object_finalize_event events[2] = {{0, 0, 0}, {0, 0, 0}};
    uint32_t event_count = 0u;
    uint64_t irq_flags = object_irq_save();
    uint32_t slot;
    uint16_t generation;
    uint64_t result = PROSENJIT_HANDLE_INVALID;
    if (!source_table || !target_table || source_table == target_table ||
        requested_rights == 0u ||
        (requested_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        handle_decode(source_handle, &slot, &generation) != 0)
        goto out;

    struct pros_handle_entry *source = &source_table->entries[slot];
    if (!source->object || source->generation != generation ||
        source->reserved != 0u || source->rights == 0u ||
        (source->rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        source->object->type == PROS_OBJECT_NONE ||
        source->object->flags != 0u || source->object->refcount == 0u)
        goto out;

    /*
     * Move-transfer requires TRANSFER authority and can only attenuate the
     * rights carried by the source capability. Allocate the destination
     * handle first so a full target table never destroys the source handle.
     */
    if ((source->rights & PROSENJIT_CAP_TRANSFER) == 0u ||
        (requested_rights & ~source->rights) != 0u)
        goto out;

    result = handle_alloc_unlocked(target_table, source->object, requested_rights);
    if (result == PROSENJIT_HANDLE_INVALID)
        goto out;
    if (handle_close_unlocked(source_table, source_handle,
                              &events[event_count]) != 0) {
        if (events[event_count].callback)
            ++event_count;
        (void)handle_close_unlocked(target_table, result,
                                    &events[event_count]);
        if (events[event_count].callback)
            ++event_count;
        result = PROSENJIT_HANDLE_INVALID;
    } else if (events[event_count].callback) {
        ++event_count;
    }
out:
    object_irq_restore(irq_flags);
    for (uint32_t i = 0; i < event_count; ++i)
        object_finalize_dispatch(&events[i]);
    return result;
}



/* Guest namespace lock is separate from the native object/handle lock. */
static volatile uint8_t guest_namespace_lock;

static uint64_t guest_namespace_lock_acquire(void) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    while (__atomic_test_and_set(&guest_namespace_lock, __ATOMIC_ACQUIRE))
        __asm__ volatile ("pause");
    return flags;
}

static void guest_namespace_lock_release(uint64_t flags) {
    __atomic_clear(&guest_namespace_lock, __ATOMIC_RELEASE);
    if (flags & (1ULL << 9))
        __asm__ volatile ("sti" ::: "memory");
}

static uint32_t guest_access_native_requirements(uint32_t access) {
    uint32_t rights = 0u;
    if (access & PROS_WIN_ACCESS_READ) rights |= PROSENJIT_CAP_READ;
    if (access & PROS_WIN_ACCESS_WRITE) rights |= PROSENJIT_CAP_WRITE;
    if (access & PROS_WIN_ACCESS_EXECUTE) rights |= PROSENJIT_CAP_EXECUTE;
    if (access & PROS_WIN_ACCESS_ADMIN) rights |= PROSENJIT_CAP_ADMIN;
    if (access & PROS_WIN_ACCESS_DUP_HANDLE) rights |= PROSENJIT_CAP_TRANSFER;
    /* Wait-state inspection is read-only; event mutation is write authority. */
    if (access & PROS_WIN_ACCESS_SYNCHRONIZE) rights |= PROSENJIT_CAP_READ;
    if (access & PROS_WIN_ACCESS_EVENT_MODIFY_STATE) rights |= PROSENJIT_CAP_WRITE;
    return rights;
}

static int guest_access_object_valid(const struct pros_object *object,
                                     uint32_t access) {
    if (!object || object->type == PROS_OBJECT_NONE ||
        object->subtype != PROS_OBJECT_SUBTYPE_GENERIC ||
        object->reserved != 0u ||
        (object->flags & ~PROS_OBJECT_FLAGS_ALL) != 0u ||
        (object->flags & PROS_OBJECT_FLAG_REVOKED) != 0u)
        return 0;
    /* PROCESS_DUP_HANDLE is not a generic file/device/socket permission. */
    if ((access & PROS_WIN_ACCESS_DUP_HANDLE) != 0u &&
        object->type != PROS_OBJECT_PROCESS)
        return 0;
    if ((access & PROS_WIN_ACCESS_SYNCHRONIZE) != 0u &&
        object->type != PROS_OBJECT_PROCESS &&
        object->type != PROS_OBJECT_THREAD &&
        object->type != PROS_OBJECT_EVENT)
        return 0;
    if ((access & PROS_WIN_ACCESS_EVENT_MODIFY_STATE) != 0u &&
        object->type != PROS_OBJECT_EVENT)
        return 0;
    return 1;
}

static uint64_t guest_win_handle_encode(uint32_t slot, uint32_t generation) {
    return ((uint64_t)generation << 32) | (uint64_t)slot;
}

static int guest_win_handle_decode(uint64_t handle, uint32_t *slot,
                                   uint32_t *generation) {
    if (!slot || !generation || handle == PROS_WIN_HANDLE_INVALID ||
        (handle & 0x00000000FFFFFF00ULL) != 0u)
        return -1;
    *slot = (uint32_t)(handle & 0xFFu);
    *generation = (uint32_t)(handle >> 32);
    if (*slot == 0u || *slot >= PROS_WIN_HANDLE_MAX || *generation == 0u)
        return -1;
    return 0;
}

void pros_win_handle_table_init(struct pros_win_handle_table *table) {
    if (!table) return;
    uint64_t flags = guest_namespace_lock_acquire();
    for (uint32_t i = 0; i < PROS_WIN_HANDLE_MAX; ++i) {
        table->entries[i].object = 0;
        table->entries[i].native_rights = 0u;
        table->entries[i].access = 0u;
        table->entries[i].generation = 1u;
        table->entries[i].inheritable = 0u;
        table->entries[i].reserved[0] = 0u;
        table->entries[i].reserved[1] = 0u;
        table->entries[i].reserved[2] = 0u;
    }
    guest_namespace_lock_release(flags);
}

uint64_t pros_win_handle_install(struct pros_win_handle_table *table,
                                 struct pros_object *object,
                                 uint32_t access, uint64_t native_rights,
                                 uint8_t inheritable) {
    uint32_t required;
    uint64_t result = PROS_WIN_HANDLE_INVALID;
    if (!table || !object || access == 0u ||
        (access & ~PROS_WIN_ACCESS_ALL) != 0u || inheritable > 1u ||
        !guest_access_object_valid(object, access) ||
        native_rights == 0u ||
        (native_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u)
        return PROS_WIN_HANDLE_INVALID;
    required = guest_access_native_requirements(access);
    if (((uint64_t)required & native_rights) != required ||
        object_retain(object) != 0)
        return PROS_WIN_HANDLE_INVALID;

    uint64_t flags = guest_namespace_lock_acquire();
    for (uint32_t i = 1u; i < PROS_WIN_HANDLE_MAX; ++i) {
        struct pros_win_handle_entry *entry = &table->entries[i];
        if (!entry->object && entry->generation != 0u &&
            entry->generation != UINT32_MAX &&
            entry->reserved[0] == 0u && entry->reserved[1] == 0u &&
            entry->reserved[2] == 0u) {
            entry->object = object;
            entry->native_rights = native_rights;
            entry->access = access;
            entry->inheritable = inheritable;
            result = guest_win_handle_encode(i, entry->generation);
            break;
        }
    }
    guest_namespace_lock_release(flags);
    if (result == PROS_WIN_HANDLE_INVALID)
        (void)object_release(object);
    return result;
}

int pros_win_handle_acquire(struct pros_win_handle_table *table,
                            uint64_t handle, uint32_t required_access,
                            uint16_t expected_type,
                            struct pros_object **object_out,
                            uint64_t *native_rights_out) {
    uint32_t slot, generation;
    int rc = -1;
    if (object_out) *object_out = 0;
    if (native_rights_out) *native_rights_out = 0u;
    if (!table || !object_out || !native_rights_out ||
        (required_access & ~PROS_WIN_ACCESS_ALL) != 0u ||
        guest_win_handle_decode(handle, &slot, &generation) != 0)
        return -1;

    uint64_t flags = guest_namespace_lock_acquire();
    struct pros_win_handle_entry *entry = &table->entries[slot];
    if (entry->object && entry->generation == generation &&
        entry->reserved[0] == 0u && entry->reserved[1] == 0u &&
        entry->reserved[2] == 0u && entry->access != 0u &&
        (entry->access & ~PROS_WIN_ACCESS_ALL) == 0u &&
        entry->inheritable <= 1u && entry->native_rights != 0u &&
        (entry->native_rights & ~PROSENJIT_CAP_RIGHTS_ALL) == 0u &&
        guest_access_object_valid(entry->object, entry->access) &&
        (((uint64_t)guest_access_native_requirements(entry->access) &
          entry->native_rights) ==
         (uint64_t)guest_access_native_requirements(entry->access)) &&
        (entry->access & required_access) == required_access &&
        (expected_type == PROS_OBJECT_NONE ||
         entry->object->type == expected_type) &&
        object_retain(entry->object) == 0) {
        *object_out = entry->object;
        *native_rights_out = entry->native_rights;
        rc = 0;
    }
    guest_namespace_lock_release(flags);
    return rc;
}

uint64_t pros_win_handle_duplicate(struct pros_win_handle_table *table,
                                   uint64_t source, uint32_t access,
                                   uint8_t inheritable) {
    uint32_t slot, generation;
    uint64_t result = PROS_WIN_HANDLE_INVALID;
    if (!table || access == 0u || (access & ~PROS_WIN_ACCESS_ALL) != 0u ||
        inheritable > 1u ||
        guest_win_handle_decode(source, &slot, &generation) != 0)
        return result;

    uint64_t flags = guest_namespace_lock_acquire();
    struct pros_win_handle_entry *src = &table->entries[slot];
    if (src->object && src->generation == generation &&
        src->reserved[0] == 0u && src->reserved[1] == 0u &&
        src->reserved[2] == 0u && src->inheritable <= 1u &&
        src->access != 0u && (src->access & ~PROS_WIN_ACCESS_ALL) == 0u &&
        src->native_rights != 0u &&
        (src->native_rights & ~PROSENJIT_CAP_RIGHTS_ALL) == 0u &&
        guest_access_object_valid(src->object, src->access) &&
        (((uint64_t)guest_access_native_requirements(src->access) &
          src->native_rights) ==
         (uint64_t)guest_access_native_requirements(src->access)) &&
        (src->native_rights & PROSENJIT_CAP_DUPLICATE) != 0u &&
        (access & ~src->access) == 0u &&
        object_retain(src->object) == 0) {
        for (uint32_t i = 1u; i < PROS_WIN_HANDLE_MAX; ++i) {
            struct pros_win_handle_entry *dst = &table->entries[i];
            if (!dst->object && dst->generation != 0u &&
                dst->generation != UINT32_MAX &&
                dst->reserved[0] == 0u && dst->reserved[1] == 0u &&
                dst->reserved[2] == 0u) {
                dst->object = src->object;
                /* Attenuate native authority to the requested guest access. */
                dst->native_rights =
                    guest_access_native_requirements(access);
                dst->access = access;
                dst->inheritable = inheritable;
                result = guest_win_handle_encode(i, dst->generation);
                break;
            }
        }
        if (result == PROS_WIN_HANDLE_INVALID)
            (void)object_release(src->object);
    }
    guest_namespace_lock_release(flags);
    return result;
}

uint64_t pros_win_handle_transfer(struct pros_win_handle_table *source_table,
                                  struct pros_win_handle_table *target_table,
                                  uint64_t source, uint32_t access,
                                  uint8_t inheritable, uint8_t close_source) {
    uint32_t slot, generation, required;
    struct pros_object *source_object = 0;
    uint64_t result = PROS_WIN_HANDLE_INVALID;

    if (!source_table || !target_table || source_table == target_table ||
        access == 0u || (access & ~PROS_WIN_ACCESS_ALL) != 0u ||
        inheritable > 1u || close_source > 1u ||
        guest_win_handle_decode(source, &slot, &generation) != 0)
        return result;

    required = guest_access_native_requirements(access);
    uint64_t flags = guest_namespace_lock_acquire();
    struct pros_win_handle_entry *src = &source_table->entries[slot];
    if (!src->object || src->generation != generation ||
        src->reserved[0] != 0u || src->reserved[1] != 0u ||
        src->reserved[2] != 0u || src->inheritable > 1u ||
        src->access == 0u || (src->access & ~PROS_WIN_ACCESS_ALL) != 0u ||
        src->native_rights == 0u ||
        (src->native_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        !guest_access_object_valid(src->object, src->access) ||
        (((uint64_t)guest_access_native_requirements(src->access) &
          src->native_rights) !=
         (uint64_t)guest_access_native_requirements(src->access)) ||
        (src->native_rights & PROSENJIT_CAP_TRANSFER) == 0u ||
        (access & ~src->access) != 0u ||
        (((uint64_t)required & src->native_rights) != required)) {
        guest_namespace_lock_release(flags);
        return result;
    }

    uint32_t target_slot = 0u;
    for (uint32_t i = 1u; i < PROS_WIN_HANDLE_MAX; ++i) {
        struct pros_win_handle_entry *dst = &target_table->entries[i];
        if (!dst->object && dst->native_rights == 0u &&
            dst->access == 0u && dst->inheritable == 0u &&
            dst->generation != 0u && dst->generation != UINT32_MAX &&
            dst->reserved[0] == 0u && dst->reserved[1] == 0u &&
            dst->reserved[2] == 0u) {
            target_slot = i;
            break;
        }
    }
    if (target_slot == 0u || object_retain(src->object) != 0) {
        guest_namespace_lock_release(flags);
        return result;
    }

    source_object = src->object;
    struct pros_win_handle_entry *dst = &target_table->entries[target_slot];
    dst->object = source_object;
    /* Do not propagate hidden native ADMIN/TRANSFER/DUPLICATE authority. */
    dst->native_rights = required;
    dst->access = access;
    dst->inheritable = inheritable;
    result = guest_win_handle_encode(target_slot, dst->generation);

    if (close_source) {
        src->object = 0;
        src->native_rights = 0u;
        src->access = 0u;
        src->inheritable = 0u;
        if (src->generation != UINT32_MAX)
            ++src->generation;
    }
    guest_namespace_lock_release(flags);

    if (close_source)
        (void)object_release(source_object);
    return result;
}

int pros_win_handle_close(struct pros_win_handle_table *table,
                          uint64_t handle) {
    uint32_t slot, generation;
    struct pros_object *object = 0;
    if (!table || guest_win_handle_decode(handle, &slot, &generation) != 0)
        return -1;
    uint64_t flags = guest_namespace_lock_acquire();
    struct pros_win_handle_entry *entry = &table->entries[slot];
    if (!entry->object || entry->generation != generation ||
        entry->reserved[0] != 0u || entry->reserved[1] != 0u ||
        entry->reserved[2] != 0u || entry->access == 0u ||
        (entry->access & ~PROS_WIN_ACCESS_ALL) != 0u ||
        entry->inheritable > 1u || entry->native_rights == 0u ||
        (entry->native_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u) {
        guest_namespace_lock_release(flags);
        return -1;
    }
    object = entry->object;
    entry->object = 0;
    entry->native_rights = 0u;
    entry->access = 0u;
    entry->inheritable = 0u;
    if (entry->generation != UINT32_MAX)
        ++entry->generation;
    guest_namespace_lock_release(flags);
    return object_release(object);
}

int pros_win_handle_table_can_close_all(
    const struct pros_win_handle_table *table) {
    if (!table) return -1;
    uint64_t flags = guest_namespace_lock_acquire();
    int rc = 0;
    for (uint32_t i = 0; i < PROS_WIN_HANDLE_MAX; ++i) {
        const struct pros_win_handle_entry *entry = &table->entries[i];
        if (entry->reserved[0] || entry->reserved[1] || entry->reserved[2] ||
            entry->generation == 0u || entry->inheritable > 1u ||
            (entry->object && (entry->access == 0u ||
             (entry->access & ~PROS_WIN_ACCESS_ALL) != 0u ||
             entry->native_rights == 0u ||
             (entry->native_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
             !guest_access_object_valid(entry->object, entry->access) ||
             (((uint64_t)guest_access_native_requirements(entry->access) &
               entry->native_rights) !=
              (uint64_t)guest_access_native_requirements(entry->access)))) ||
            (!entry->object && (entry->access != 0u ||
             entry->native_rights != 0u || entry->inheritable != 0u))) {
            rc = -1;
            break;
        }
        if (i == 0u && (entry->object || entry->access != 0u ||
                         entry->native_rights != 0u ||
                         entry->inheritable != 0u)) {
            rc = -1;
            break;
        }
    }
    guest_namespace_lock_release(flags);
    return rc;
}

int pros_win_handle_table_close_all(struct pros_win_handle_table *table) {
    struct pros_object *objects[PROS_WIN_HANDLE_MAX];
    uint32_t count = 0u;
    if (!table) return -1;
    uint64_t flags = guest_namespace_lock_acquire();
    for (uint32_t i = 0; i < PROS_WIN_HANDLE_MAX; ++i) {
        struct pros_win_handle_entry *entry = &table->entries[i];
        if (entry->reserved[0] || entry->reserved[1] || entry->reserved[2] ||
            entry->generation == 0u || entry->inheritable > 1u ||
            (entry->object && (entry->access == 0u ||
             (entry->access & ~PROS_WIN_ACCESS_ALL) != 0u ||
             entry->native_rights == 0u ||
             (entry->native_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
             !guest_access_object_valid(entry->object, entry->access) ||
             (((uint64_t)guest_access_native_requirements(entry->access) &
               entry->native_rights) !=
              (uint64_t)guest_access_native_requirements(entry->access)))) ||
            (!entry->object && (entry->access != 0u ||
             entry->native_rights != 0u || entry->inheritable != 0u)) ||
            (i == 0u && entry->object)) {
            guest_namespace_lock_release(flags);
            return -1;
        }
    }
    for (uint32_t i = 1; i < PROS_WIN_HANDLE_MAX; ++i) {
        struct pros_win_handle_entry *entry = &table->entries[i];
        if (entry->object) {
            objects[count++] = entry->object;
            entry->object = 0;
            entry->native_rights = 0u;
            entry->access = 0u;
            entry->inheritable = 0u;
            if (entry->generation != UINT32_MAX)
                ++entry->generation;
        }
    }
    guest_namespace_lock_release(flags);
    for (uint32_t i = 0; i < count; ++i)
        if (object_release(objects[i]) != 0)
            return -1;
    return 0;
}

int pros_win_handle_table_inherit(struct pros_win_handle_table *source,
                                  struct pros_win_handle_table *target) {
    struct pros_object *retained[PROS_WIN_HANDLE_MAX];
    uint32_t count = 0u;
    int rc = -1;
    if (!source || !target || source == target) return -1;
    uint64_t flags = guest_namespace_lock_acquire();
    for (uint32_t i = 0; i < PROS_WIN_HANDLE_MAX; ++i) {
        const struct pros_win_handle_entry *dst = &target->entries[i];
        const struct pros_win_handle_entry *src = &source->entries[i];
        if (dst->object || dst->access != 0u || dst->native_rights != 0u ||
            dst->inheritable != 0u || dst->generation == 0u ||
            dst->reserved[0] || dst->reserved[1] || dst->reserved[2] ||
            src->generation == 0u || src->inheritable > 1u ||
            src->reserved[0] || src->reserved[1] || src->reserved[2] ||
            (src->object && (src->access == 0u ||
             (src->access & ~PROS_WIN_ACCESS_ALL) != 0u ||
             src->native_rights == 0u ||
             (src->native_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
             !guest_access_object_valid(src->object, src->access) ||
             (((uint64_t)guest_access_native_requirements(src->access) &
               src->native_rights) !=
              (uint64_t)guest_access_native_requirements(src->access)))) ||
            (!src->object && (src->access != 0u ||
             src->native_rights != 0u || src->inheritable != 0u)) ||
            (i == 0u && src->object)) {
            guest_namespace_lock_release(flags);
            return -1;
        }
    }
    for (uint32_t i = 1; i < PROS_WIN_HANDLE_MAX; ++i) {
        struct pros_win_handle_entry *src = &source->entries[i];
        if (!src->object || !src->inheritable)
            continue;
        if (object_retain(src->object) != 0)
            goto rollback;
        target->entries[i] = *src;
        retained[count++] = src->object;
    }
    rc = 0;
    guest_namespace_lock_release(flags);
    return rc;
rollback:
    for (uint32_t i = 1; i < PROS_WIN_HANDLE_MAX; ++i) {
        if (target->entries[i].object) {
            target->entries[i].object = 0;
            target->entries[i].native_rights = 0u;
            target->entries[i].access = 0u;
            target->entries[i].inheritable = 0u;
        }
    }
    guest_namespace_lock_release(flags);
    for (uint32_t i = 0; i < count; ++i)
        (void)object_release(retained[i]);
    return -1;
}

int pros_win_handle_table_empty(const struct pros_win_handle_table *table) {
    if (!table) return -1;
    uint64_t flags = guest_namespace_lock_acquire();
    int rc = 0;
    for (uint32_t i = 0; i < PROS_WIN_HANDLE_MAX; ++i) {
        const struct pros_win_handle_entry *entry = &table->entries[i];
        if (entry->object || entry->access != 0u ||
            entry->native_rights != 0u || entry->inheritable != 0u ||
            entry->reserved[0] || entry->reserved[1] || entry->reserved[2] ||
            entry->generation == 0u) {
            rc = -1;
            break;
        }
    }
    guest_namespace_lock_release(flags);
    return rc;
}

static int linux_fd_object_type_valid(const struct pros_object *object)
{
    if (!object || object->type == PROS_OBJECT_NONE ||
        object->reserved != 0u || object->refcount == 0u ||
        (object->flags & ~PROS_OBJECT_FLAGS_ALL) != 0u)
        return 0;
    if (object->subtype == PROS_OBJECT_SUBTYPE_GENERIC)
        return object->type == PROS_OBJECT_FILE ||
               object->type == PROS_OBJECT_DEVICE ||
               object->type == PROS_OBJECT_SOCKET ||
               object->type == PROS_OBJECT_IPC;
    return object->subtype == PROS_OBJECT_SUBTYPE_LINUX_VFS_DESCRIPTION &&
           object->type == PROS_OBJECT_FILE;
}

static int linux_fd_entry_valid(const struct pros_linux_fd_entry *entry)
{
    if (!entry || entry->reserved[0] != 0u ||
        entry->reserved[1] != 0u || entry->reserved[2] != 0u)
        return 0;
    if (entry->state == PROS_LINUX_FD_ENTRY_EMPTY ||
        entry->state == PROS_LINUX_FD_ENTRY_RESERVED)
        return !entry->open_description && entry->native_rights == 0u &&
               entry->descriptor_flags == 0u;
    if (entry->state != PROS_LINUX_FD_ENTRY_OPEN &&
        entry->state != PROS_LINUX_FD_ENTRY_CLOSING)
        return 0;
    return entry->open_description &&
           entry->native_rights != 0u &&
           (entry->native_rights & ~PROSENJIT_CAP_RIGHTS_ALL) == 0u &&
           (entry->descriptor_flags & ~PROS_LINUX_FD_FLAGS_ALL) == 0u &&
           linux_fd_object_type_valid(entry->open_description);
}

static int linux_fd_retain_descriptor(struct pros_object *object)
{
    if (!linux_fd_object_type_valid(object))
        return -1;
    if (object->subtype == PROS_OBJECT_SUBTYPE_LINUX_VFS_DESCRIPTION)
        return pros_linux_vfs_description_retain_descriptor(
            (struct pros_linux_vfs_description *)object);
    return object_retain(object);
}

static int linux_fd_release_descriptor(struct pros_object *object)
{
    if (!linux_fd_object_type_valid(object))
        return -1;
    if (object->subtype == PROS_OBJECT_SUBTYPE_LINUX_VFS_DESCRIPTION)
        return pros_linux_vfs_description_release_descriptor(
            (struct pros_linux_vfs_description *)object);
    return object_release(object);
}

static void linux_fd_entry_clear(struct pros_linux_fd_entry *entry)
{
    entry->open_description = 0;
    entry->native_rights = 0u;
    entry->descriptor_flags = 0u;
    entry->state = PROS_LINUX_FD_ENTRY_EMPTY;
    entry->reserved[0] = 0u;
    entry->reserved[1] = 0u;
    entry->reserved[2] = 0u;
}

static void linux_fd_entry_publish(struct pros_linux_fd_entry *entry,
                                   struct pros_object *object,
                                   uint64_t rights, uint32_t descriptor_flags)
{
    entry->open_description = object;
    entry->native_rights = rights;
    entry->descriptor_flags = descriptor_flags;
    entry->state = PROS_LINUX_FD_ENTRY_OPEN;
    entry->reserved[0] = 0u;
    entry->reserved[1] = 0u;
    entry->reserved[2] = 0u;
}

void pros_linux_fd_table_init(struct pros_linux_fd_table *table)
{
    if (!table) return;
    uint64_t flags = guest_namespace_lock_acquire();
    for (uint32_t i = 0; i < PROS_LINUX_FD_MAX; ++i)
        linux_fd_entry_clear(&table->entries[i]);
    guest_namespace_lock_release(flags);
}

int32_t pros_linux_fd_open(struct pros_linux_fd_table *table,
                           struct pros_vfs_mount *mount, const char *path,
                           uint32_t open_flags, uint32_t descriptor_flags,
                           int32_t minimum_fd)
{
    int32_t reserved_fd = PROS_LINUX_FD_INVALID;
    uint64_t native_rights = 0u;
    if (!table || !mount || !path ||
        (open_flags & ~(PROS_VFS_O_READ | PROS_VFS_O_WRITE |
                        PROS_VFS_O_CREATE | PROS_VFS_O_APPEND)) != 0u ||
        (open_flags & (PROS_VFS_O_READ | PROS_VFS_O_WRITE)) == 0u ||
        (descriptor_flags & ~PROS_LINUX_FD_FLAGS_ALL) != 0u ||
        minimum_fd < 0 || minimum_fd >= (int32_t)PROS_LINUX_FD_MAX)
        return PROS_LINUX_FD_INVALID;
    if ((open_flags & PROS_VFS_O_READ) != 0u)
        native_rights |= PROSENJIT_CAP_READ;
    if ((open_flags & PROS_VFS_O_WRITE) != 0u)
        native_rights |= PROSENJIT_CAP_WRITE;

    /* Reserve the descriptor before lookup/open so a successful provider
     * open can always be published without a later FD-table exhaustion. */
    uint64_t flags = guest_namespace_lock_acquire();
    for (int32_t i = minimum_fd; i < (int32_t)PROS_LINUX_FD_MAX; ++i) {
        struct pros_linux_fd_entry *entry = &table->entries[i];
        if (linux_fd_entry_valid(entry) &&
            entry->state == PROS_LINUX_FD_ENTRY_EMPTY) {
            entry->state = PROS_LINUX_FD_ENTRY_RESERVED;
            reserved_fd = i;
            break;
        }
    }
    guest_namespace_lock_release(flags);
    if (reserved_fd == PROS_LINUX_FD_INVALID)
        return reserved_fd;

    struct pros_linux_vfs_description *description = 0;
    int rc = pros_linux_vfs_description_open(mount, path, open_flags,
                                              &description);
    if (rc != PROS_VFS_OK || !description) {
        flags = guest_namespace_lock_acquire();
        struct pros_linux_fd_entry *entry = &table->entries[reserved_fd];
        if (entry->state == PROS_LINUX_FD_ENTRY_RESERVED)
            linux_fd_entry_clear(entry);
        guest_namespace_lock_release(flags);
        return PROS_LINUX_FD_INVALID;
    }

    flags = guest_namespace_lock_acquire();
    struct pros_linux_fd_entry *entry = &table->entries[reserved_fd];
    if (entry->state != PROS_LINUX_FD_ENTRY_RESERVED ||
        entry->open_description || entry->native_rights != 0u ||
        entry->descriptor_flags != 0u) {
        guest_namespace_lock_release(flags);
        (void)pros_linux_vfs_description_release_descriptor(description);
        return PROS_LINUX_FD_INVALID;
    }
    linux_fd_entry_publish(entry, &description->object, native_rights,
                           descriptor_flags);
    guest_namespace_lock_release(flags);
    return reserved_fd;
}

int32_t pros_linux_fd_install(struct pros_linux_fd_table *table,
                              struct pros_object *open_description,
                              uint64_t native_rights,
                              uint32_t descriptor_flags,
                              int32_t minimum_fd)
{
    int32_t reserved_fd = PROS_LINUX_FD_INVALID;
    if (!table || !linux_fd_object_type_valid(open_description) ||
        native_rights == 0u ||
        (native_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        (descriptor_flags & ~PROS_LINUX_FD_FLAGS_ALL) != 0u ||
        minimum_fd < 0 || minimum_fd >= (int32_t)PROS_LINUX_FD_MAX)
        return PROS_LINUX_FD_INVALID;

    /* Reserve a table slot before retaining a possibly fallible VFS object. */
    uint64_t flags = guest_namespace_lock_acquire();
    for (int32_t i = minimum_fd; i < (int32_t)PROS_LINUX_FD_MAX; ++i) {
        struct pros_linux_fd_entry *entry = &table->entries[i];
        if (linux_fd_entry_valid(entry) &&
            entry->state == PROS_LINUX_FD_ENTRY_EMPTY) {
            entry->state = PROS_LINUX_FD_ENTRY_RESERVED;
            reserved_fd = i;
            break;
        }
    }
    guest_namespace_lock_release(flags);
    if (reserved_fd == PROS_LINUX_FD_INVALID)
        return reserved_fd;

    if (linux_fd_retain_descriptor(open_description) != 0) {
        flags = guest_namespace_lock_acquire();
        struct pros_linux_fd_entry *entry = &table->entries[reserved_fd];
        if (entry->state == PROS_LINUX_FD_ENTRY_RESERVED)
            linux_fd_entry_clear(entry);
        guest_namespace_lock_release(flags);
        return PROS_LINUX_FD_INVALID;
    }

    flags = guest_namespace_lock_acquire();
    struct pros_linux_fd_entry *entry = &table->entries[reserved_fd];
    if (entry->state != PROS_LINUX_FD_ENTRY_RESERVED ||
        entry->open_description || entry->native_rights != 0u ||
        entry->descriptor_flags != 0u) {
        guest_namespace_lock_release(flags);
        /* A reserved slot is not externally mutable; this is corruption. */
        (void)linux_fd_release_descriptor(open_description);
        return PROS_LINUX_FD_INVALID;
    }
    linux_fd_entry_publish(entry, open_description, native_rights,
                           descriptor_flags);
    guest_namespace_lock_release(flags);
    return reserved_fd;
}
int pros_linux_fd_acquire(struct pros_linux_fd_table *table, int32_t fd,
                          uint16_t expected_type,
                          struct pros_object **object_out,
                          uint64_t *native_rights_out,
                          uint32_t *descriptor_flags_out)
{
    int rc = -1;
    if (object_out) *object_out = 0;
    if (native_rights_out) *native_rights_out = 0u;
    if (descriptor_flags_out) *descriptor_flags_out = 0u;
    if (!table || fd < 0 || fd >= (int32_t)PROS_LINUX_FD_MAX ||
        !object_out || !native_rights_out || !descriptor_flags_out)
        return -1;

    uint64_t flags = guest_namespace_lock_acquire();
    struct pros_linux_fd_entry *entry = &table->entries[fd];
    if (linux_fd_entry_valid(entry) &&
        entry->state == PROS_LINUX_FD_ENTRY_OPEN &&
        entry->open_description->subtype == PROS_OBJECT_SUBTYPE_GENERIC &&
        (expected_type == PROS_OBJECT_NONE ||
         entry->open_description->type == expected_type) &&
        object_retain(entry->open_description) == 0) {
        *object_out = entry->open_description;
        *native_rights_out = entry->native_rights;
        *descriptor_flags_out = entry->descriptor_flags;
        rc = 0;
    }
    guest_namespace_lock_release(flags);
    return rc;
}

int pros_linux_fd_acquire_vfs(
    struct pros_linux_fd_table *table, int32_t fd, uint64_t required_rights,
    struct pros_linux_vfs_description **description_out,
    uint64_t *native_rights_out, uint32_t *descriptor_flags_out)
{
    int rc = -1;
    if (description_out) *description_out = 0;
    if (native_rights_out) *native_rights_out = 0u;
    if (descriptor_flags_out) *descriptor_flags_out = 0u;
    if (!table || fd < 0 || fd >= (int32_t)PROS_LINUX_FD_MAX ||
        !description_out || !native_rights_out || !descriptor_flags_out ||
        (required_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u)
        return -1;

    uint64_t flags = guest_namespace_lock_acquire();
    struct pros_linux_fd_entry *entry = &table->entries[fd];
    if (linux_fd_entry_valid(entry) &&
        entry->state == PROS_LINUX_FD_ENTRY_OPEN &&
        (entry->native_rights & required_rights) == required_rights &&
        entry->open_description->subtype ==
            PROS_OBJECT_SUBTYPE_LINUX_VFS_DESCRIPTION &&
        pros_linux_vfs_description_operation_begin(
            (struct pros_linux_vfs_description *)entry->open_description) ==
            PROS_VFS_OK) {
        *description_out =
            (struct pros_linux_vfs_description *)entry->open_description;
        *native_rights_out = entry->native_rights;
        *descriptor_flags_out = entry->descriptor_flags;
        rc = 0;
    }
    guest_namespace_lock_release(flags);
    return rc;
}

int32_t pros_linux_fd_dup(struct pros_linux_fd_table *table, int32_t old_fd,
                          int32_t minimum_fd)
{
    int32_t result = PROS_LINUX_FD_INVALID;
    if (!table || old_fd < 0 || old_fd >= (int32_t)PROS_LINUX_FD_MAX ||
        minimum_fd < 0 || minimum_fd >= (int32_t)PROS_LINUX_FD_MAX)
        return result;

    uint64_t flags = guest_namespace_lock_acquire();
    struct pros_linux_fd_entry *src = &table->entries[old_fd];
    if (!linux_fd_entry_valid(src) ||
        src->state != PROS_LINUX_FD_ENTRY_OPEN ||
        linux_fd_retain_descriptor(src->open_description) != 0) {
        guest_namespace_lock_release(flags);
        return result;
    }
    for (int32_t i = minimum_fd; i < (int32_t)PROS_LINUX_FD_MAX; ++i) {
        struct pros_linux_fd_entry *dst = &table->entries[i];
        if (linux_fd_entry_valid(dst) &&
            dst->state == PROS_LINUX_FD_ENTRY_EMPTY) {
            linux_fd_entry_publish(dst, src->open_description,
                                   src->native_rights, 0u);
            result = i;
            break;
        }
    }
    if (result == PROS_LINUX_FD_INVALID)
        (void)linux_fd_release_descriptor(src->open_description);
    guest_namespace_lock_release(flags);
    return result;
}

int32_t pros_linux_fd_dup2(struct pros_linux_fd_table *table, int32_t old_fd,
                           int32_t new_fd)
{
    struct pros_object *source;
    struct pros_object *target = 0;
    uint64_t source_rights;
    uint32_t source_flags;
    int target_close_phase = 0;
    if (!table || old_fd < 0 || old_fd >= (int32_t)PROS_LINUX_FD_MAX ||
        new_fd < 0 || new_fd >= (int32_t)PROS_LINUX_FD_MAX)
        return PROS_LINUX_FD_INVALID;

    uint64_t flags = guest_namespace_lock_acquire();
    struct pros_linux_fd_entry *src = &table->entries[old_fd];
    struct pros_linux_fd_entry *dst = &table->entries[new_fd];
    if (!linux_fd_entry_valid(src) ||
        src->state != PROS_LINUX_FD_ENTRY_OPEN ||
        !linux_fd_entry_valid(dst) ||
        (dst->state != PROS_LINUX_FD_ENTRY_EMPTY &&
         dst->state != PROS_LINUX_FD_ENTRY_OPEN)) {
        guest_namespace_lock_release(flags);
        return PROS_LINUX_FD_INVALID;
    }
    if (old_fd == new_fd) {
        guest_namespace_lock_release(flags);
        return new_fd;
    }

    source = src->open_description;
    source_rights = src->native_rights;
    source_flags = src->descriptor_flags;
    if (linux_fd_retain_descriptor(source) != 0) {
        guest_namespace_lock_release(flags);
        return PROS_LINUX_FD_INVALID;
    }

    if (dst->state == PROS_LINUX_FD_ENTRY_EMPTY) {
        linux_fd_entry_publish(dst, source, source_rights, 0u);
        guest_namespace_lock_release(flags);
        return new_fd;
    }

    target = dst->open_description;
    if (target->subtype == PROS_OBJECT_SUBTYPE_LINUX_VFS_DESCRIPTION) {
        target_close_phase = pros_linux_vfs_description_close_begin(
            (struct pros_linux_vfs_description *)target);
        if (target_close_phase == PROS_LINUX_VFS_CLOSE_NONFINAL) {
            linux_fd_entry_publish(dst, source, source_rights, 0u);
            guest_namespace_lock_release(flags);
            return new_fd;
        }
        if (target_close_phase != PROS_LINUX_VFS_CLOSE_FINAL) {
            (void)linux_fd_release_descriptor(source);
            guest_namespace_lock_release(flags);
            return PROS_LINUX_FD_INVALID;
        }

        /* Reserve both entries while the fallible target provider close runs. */
        src->state = PROS_LINUX_FD_ENTRY_CLOSING;
        dst->state = PROS_LINUX_FD_ENTRY_CLOSING;
        guest_namespace_lock_release(flags);

        int close_rc = pros_linux_vfs_description_close_finish(
            (struct pros_linux_vfs_description *)target);
        flags = guest_namespace_lock_acquire();
        if (close_rc != PROS_VFS_OK) {
            if (src->open_description == source &&
                src->state == PROS_LINUX_FD_ENTRY_CLOSING)
                src->state = PROS_LINUX_FD_ENTRY_OPEN;
            if (dst->open_description == target &&
                dst->state == PROS_LINUX_FD_ENTRY_CLOSING)
                dst->state = PROS_LINUX_FD_ENTRY_OPEN;
            (void)linux_fd_release_descriptor(source);
            guest_namespace_lock_release(flags);
            return PROS_LINUX_FD_INVALID;
        }
        if (src->open_description != source ||
            src->state != PROS_LINUX_FD_ENTRY_CLOSING ||
            dst->open_description != target ||
            dst->state != PROS_LINUX_FD_ENTRY_CLOSING) {
            guest_namespace_lock_release(flags);
            return PROS_LINUX_FD_INVALID;
        }
        linux_fd_entry_publish(dst, source, source_rights, 0u);
        src->state = PROS_LINUX_FD_ENTRY_OPEN;
        guest_namespace_lock_release(flags);
        if (pros_linux_vfs_description_close_commit(
                (struct pros_linux_vfs_description *)target) != PROS_VFS_OK)
            return PROS_LINUX_FD_INVALID;
        return new_fd;
    }

    linux_fd_entry_publish(dst, source, source_rights, 0u);
    guest_namespace_lock_release(flags);
    (void)source_flags;
    (void)object_release(target);
    return new_fd;
}

int pros_linux_fd_close(struct pros_linux_fd_table *table, int32_t fd)
{
    struct pros_object *object;
    if (!table || fd < 0 || fd >= (int32_t)PROS_LINUX_FD_MAX)
        return -1;

    uint64_t flags = guest_namespace_lock_acquire();
    struct pros_linux_fd_entry *entry = &table->entries[fd];
    if (!linux_fd_entry_valid(entry) ||
        entry->state != PROS_LINUX_FD_ENTRY_OPEN) {
        guest_namespace_lock_release(flags);
        return -1;
    }
    object = entry->open_description;
    if (object->subtype == PROS_OBJECT_SUBTYPE_LINUX_VFS_DESCRIPTION) {
        int phase = pros_linux_vfs_description_close_begin(
            (struct pros_linux_vfs_description *)object);
        if (phase == PROS_LINUX_VFS_CLOSE_NONFINAL) {
            linux_fd_entry_clear(entry);
            guest_namespace_lock_release(flags);
            return 0;
        }
        if (phase != PROS_LINUX_VFS_CLOSE_FINAL) {
            guest_namespace_lock_release(flags);
            return -1;
        }
        entry->state = PROS_LINUX_FD_ENTRY_CLOSING;
        guest_namespace_lock_release(flags);

        int rc = pros_linux_vfs_description_close_finish(
            (struct pros_linux_vfs_description *)object);
        flags = guest_namespace_lock_acquire();
        if (rc != PROS_VFS_OK) {
            if (entry->open_description == object &&
                entry->state == PROS_LINUX_FD_ENTRY_CLOSING)
                entry->state = PROS_LINUX_FD_ENTRY_OPEN;
            guest_namespace_lock_release(flags);
            return -1;
        }
        if (entry->open_description != object ||
            entry->state != PROS_LINUX_FD_ENTRY_CLOSING) {
            guest_namespace_lock_release(flags);
            return -1;
        }
        linux_fd_entry_clear(entry);
        guest_namespace_lock_release(flags);
        return pros_linux_vfs_description_close_commit(
            (struct pros_linux_vfs_description *)object) == PROS_VFS_OK ?
            0 : -1;
    }

    linux_fd_entry_clear(entry);
    guest_namespace_lock_release(flags);
    return object_release(object);
}

int pros_linux_fd_close_on_exec(struct pros_linux_fd_table *table)
{
    uint32_t count = 0u;
    if (pros_linux_fd_table_can_close_all(table) != 0)
        return -1;
    for (uint32_t i = 0u; i < PROS_LINUX_FD_MAX; ++i) {
        uint64_t flags = guest_namespace_lock_acquire();
        struct pros_linux_fd_entry *entry = &table->entries[i];
        int should_close = linux_fd_entry_valid(entry) &&
            entry->state == PROS_LINUX_FD_ENTRY_OPEN &&
            (entry->descriptor_flags & PROS_LINUX_FD_CLOEXEC) != 0u;
        guest_namespace_lock_release(flags);
        if (should_close) {
            if (pros_linux_fd_close(table, (int32_t)i) != 0)
                return -1;
            ++count;
        }
    }
    return (int)count;
}

int pros_linux_fd_table_can_close_all(
    const struct pros_linux_fd_table *table)
{
    if (!table) return -1;
    uint64_t flags = guest_namespace_lock_acquire();
    int rc = 0;
    for (uint32_t i = 0; i < PROS_LINUX_FD_MAX; ++i) {
        const struct pros_linux_fd_entry *entry = &table->entries[i];
        if (!linux_fd_entry_valid(entry) ||
            entry->state == PROS_LINUX_FD_ENTRY_CLOSING ||
            entry->state == PROS_LINUX_FD_ENTRY_RESERVED) {
            rc = -1;
            break;
        }
    }
    guest_namespace_lock_release(flags);
    return rc;
}

int pros_linux_fd_table_close_all(struct pros_linux_fd_table *table)
{
    if (pros_linux_fd_table_can_close_all(table) != 0)
        return -1;
    for (uint32_t i = 0; i < PROS_LINUX_FD_MAX; ++i) {
        uint64_t flags = guest_namespace_lock_acquire();
        struct pros_linux_fd_entry *entry = &table->entries[i];
        int occupied = linux_fd_entry_valid(entry) &&
                       entry->state == PROS_LINUX_FD_ENTRY_OPEN;
        guest_namespace_lock_release(flags);
        if (occupied && pros_linux_fd_close(table, (int32_t)i) != 0)
            return -1;
    }
    return 0;
}

int pros_linux_fd_table_inherit(struct pros_linux_fd_table *source,
                                struct pros_linux_fd_table *target)
{
    uint32_t retained = 0u;
    if (!source || !target || source == target)
        return -1;
    uint64_t flags = guest_namespace_lock_acquire();
    for (uint32_t i = 0; i < PROS_LINUX_FD_MAX; ++i) {
        struct pros_linux_fd_entry *src = &source->entries[i];
        struct pros_linux_fd_entry *dst = &target->entries[i];
        /*
         * Inheritance snapshots only stable OPEN/EMPTY slots. RESERVED is
         * owned by an in-flight open/install and must not be interpreted as
         * an inheritable descriptor (it has no object reference yet).
         */
        if (!linux_fd_entry_valid(src) ||
            (src->state != PROS_LINUX_FD_ENTRY_EMPTY &&
             src->state != PROS_LINUX_FD_ENTRY_OPEN) ||
            !linux_fd_entry_valid(dst) ||
            dst->state != PROS_LINUX_FD_ENTRY_EMPTY) {
            guest_namespace_lock_release(flags);
            return -1;
        }
    }
    for (uint32_t i = 0; i < PROS_LINUX_FD_MAX; ++i) {
        struct pros_linux_fd_entry *src = &source->entries[i];
        if (src->state == PROS_LINUX_FD_ENTRY_EMPTY)
            continue;
        if (linux_fd_retain_descriptor(src->open_description) != 0)
            goto rollback;
        target->entries[i] = *src;
        target->entries[i].state = PROS_LINUX_FD_ENTRY_OPEN;
        ++retained;
    }
    guest_namespace_lock_release(flags);
    return 0;

rollback:
    for (uint32_t i = 0; i < PROS_LINUX_FD_MAX; ++i) {
        struct pros_linux_fd_entry *dst = &target->entries[i];
        if (dst->state == PROS_LINUX_FD_ENTRY_OPEN)
            (void)linux_fd_release_descriptor(dst->open_description);
        linux_fd_entry_clear(dst);
    }
    guest_namespace_lock_release(flags);
    (void)retained;
    return -1;
}

int pros_linux_fd_table_empty(const struct pros_linux_fd_table *table)
{
    if (!table) return -1;
    uint64_t flags = guest_namespace_lock_acquire();
    int rc = 0;
    for (uint32_t i = 0; i < PROS_LINUX_FD_MAX; ++i) {
        const struct pros_linux_fd_entry *entry = &table->entries[i];
        if (!linux_fd_entry_valid(entry) ||
            entry->state != PROS_LINUX_FD_ENTRY_EMPTY) {
            rc = -1;
            break;
        }
    }
    guest_namespace_lock_release(flags);
    return rc;
}

static uint32_t object_finalizer_test_count;

static void object_finalizer_test_callback(struct pros_object *object,
                                           void *context) {
    uint32_t *value = (uint32_t *)context;
    if (object && object->type == PROS_OBJECT_NONE && value)
        ++*value;
}

/*
 * Boot-time native object/handle regression. This is deliberately a kernel
 * self-test, not a guest HANDLE/FD ABI. These tests validate deterministic
 * ownership, revocation and stale-token semantics under serialized access.
 */
static int object_event_selftest_register_waiter(
    struct pros_event_object *event, struct pros_thread *thread)
{
    /*
     * These boot-time fixtures are static synthetic threads, not descriptors
     * created by thread_init(). Give a fresh fixture the same empty wait
     * registration/completion invariants before using thread_register_wait().
     * A nonzero generation prevents reinitializing a fixture on duplicate
     * registration attempts.
     */
    if (thread && thread->wait_generation == 0u &&
        thread->wait_registration.thread == 0 &&
        thread->wait_registration.references == 0u &&
        thread->wait_registration.link_count == 0u &&
        thread->wait_kind == PROS_THREAD_WAIT_NONE &&
        !thread->wait_channel && !thread->wait_ops) {
        pros_wait_registration_init_empty(&thread->wait_registration);
        if (pros_wait_completion_init(&thread->wait_completion, 1u) != 0)
            return -1;
    }

    uint64_t irq_flags = object_irq_save();
    if (!object_event_valid_locked(event) || !thread ||
        event->waiter_count >= PROS_EVENT_WAITERS_MAX ||
        event->object.refcount == UINT32_MAX ||
        thread->state != PROS_THREAD_BLOCKED) {
        object_irq_restore(irq_flags);
        return -1;
    }
    if (object_retain_locked(&event->object) != 0) {
        object_irq_restore(irq_flags);
        return -1;
    }
    struct pros_wait_registration_link *published_link = 0;
    int register_rc = thread_register_wait_link(
        thread, PROS_THREAD_WAIT_EVENT, event, &event_waiter_ops,
        &published_link);
    if (register_rc != 0 || !published_link) {
        /*
         * -2 means a damaged registration may still name this EVENT. Keep the
         * strong reference as a quarantine pin; ordinary failures fully unwind.
         */
        if (register_rc != -2)
            --event->object.refcount;
        object_irq_restore(irq_flags);
        return -1;
    }
    event->waiters[event->waiter_count] = published_link;
    event->wake_pending[event->waiter_count] = 0u;
    ++event->waiter_count;
    object_irq_restore(irq_flags);
    return 0;
}

int object_selftest(void)
{
    static struct pros_object capacity_objects[PROSENJIT_HANDLE_MAX];
    static struct pros_handle_table capacity_table;
    static struct pros_object generation_object;
    static struct pros_handle_table generation_table;
    static struct pros_object revoke_object;
    static struct pros_handle_table revoke_source, revoke_target;
    struct pros_object object, final_object, finalizer_object, guest_object;
    struct pros_object transfer_object;
    static struct pros_handle_table finalizer_table;
    static struct pros_handle_table source, target;
    static struct pros_win_handle_table win_source, win_target;
    static struct pros_win_handle_table win_transfer_source, win_transfer_target;
    static struct pros_win_handle_table wait_rights_table;
    static struct pros_event_object wait_rights_event;
    static struct pros_object wait_rights_process, wait_rights_file;
    static struct pros_linux_fd_table fd_source, fd_target;
    static struct pros_object dup2_cloexec_object;
    static struct pros_linux_fd_table dup2_cloexec_table;
    static struct pros_linux_fd_table fd_corruption_table;
    static struct pros_linux_fd_table fd_corruption_target;
    static struct pros_object fd_corruption_object;
    uint64_t handle, duplicate, copied, moved, stale;
    uint64_t revoke_handle, revoke_duplicate, revoke_copy;
    uint32_t slot;
    uint16_t generation;
    uint32_t refcount_before;
    uint32_t access = 0u;

    object_init(&object, PROS_OBJECT_FILE);
    /*
     * EVENT owner transactions already hold object_handle_lock. The locked
     * retain variant must pin a live object without recursively acquiring it;
     * the matching release is deliberately performed after dropping the lock.
     */
    uint64_t retain_irq_flags = object_irq_save();
    int locked_retain_rc = object_retain_locked(&object);
    uint32_t locked_retain_count = object.refcount;
    object_irq_restore(retain_irq_flags);
    if (locked_retain_rc != 0 || locked_retain_count != 2u)
        return -468;
    retain_irq_flags = object_irq_save();
    int locked_release_rc = object_release_locked_nonfinalizing(&object);
    int final_drop_rejected = object_release_locked_nonfinalizing(&object);
    uint32_t locked_release_count = object.refcount;
    object_irq_restore(retain_irq_flags);
    if (locked_release_rc != 0 || final_drop_rejected == 0 ||
        locked_release_count != 1u || object.refcount != 1u)
        return -4681;
    retain_irq_flags = object_irq_save();
    int revoked_retain_rc = object_retain_locked(&object);
    object.flags = PROS_OBJECT_FLAG_REVOKED;
    int revoked_release_rc =
        object_release_locked_nonfinalizing(&object);
    object.flags = 0u;
    object_irq_restore(retain_irq_flags);
    if (revoked_retain_rc != 0 || revoked_release_rc != 0 ||
        object.refcount != 1u)
        return -4682;
    retain_irq_flags = object_irq_save();
    object.refcount = UINT32_MAX;
    int overflow_retain_rc = object_retain_locked(&object);
    object.refcount = 1u;
    object.flags = PROS_OBJECT_FLAG_REVOKED;
    revoked_retain_rc = object_retain_locked(&object);
    object.flags = 0u;
    int null_retain_rc = object_retain_locked(0);
    object_irq_restore(retain_irq_flags);
    if (overflow_retain_rc == 0 || revoked_retain_rc == 0 ||
        null_retain_rc == 0 || object.refcount != 1u)
        return -469;
    object_init(&final_object, PROS_OBJECT_FILE);
    object_init(&finalizer_object, PROS_OBJECT_FILE);
    handle_table_init(&source);
    handle_table_init(&target);
    handle_table_init(&finalizer_table);
    object_finalizer_test_count = 0u;
    if (object_set_finalizer(&finalizer_object,
                             object_finalizer_test_callback,
                             &object_finalizer_test_count) != 0 ||
        object_set_finalizer(&finalizer_object,
                             object_finalizer_test_callback,
                             &object_finalizer_test_count) == 0)
        return -28;
    if (handle_alloc(&finalizer_table, &finalizer_object,
                     PROSENJIT_CAP_READ) == PROSENJIT_HANDLE_INVALID ||
        handle_alloc(&finalizer_table, &finalizer_object,
                     PROSENJIT_CAP_READ) == PROSENJIT_HANDLE_INVALID ||
        object_release(&finalizer_object) != 0 ||
        finalizer_object.refcount != 2u ||
        handle_table_close_all(&finalizer_table) != 0 ||
        finalizer_object.refcount != 0u ||
        finalizer_object.type != PROS_OBJECT_NONE ||
        object_finalizer_test_count != 1u)
        return -29;

    /* Windows HANDLE tokens are a distinct generation-tagged namespace. */
    object_init(&guest_object, PROS_OBJECT_FILE);
    pros_win_handle_table_init(&win_source);
    pros_win_handle_table_init(&win_target);
    uint64_t win_handle = pros_win_handle_install(
        &win_source, &guest_object,
        PROS_WIN_ACCESS_READ | PROS_WIN_ACCESS_WRITE,
        PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE |
            PROSENJIT_CAP_DUPLICATE, 1u);
    uint64_t win_duplicate = pros_win_handle_duplicate(
        &win_source, win_handle, PROS_WIN_ACCESS_READ, 0u);
    struct pros_object *acquired_object = 0;
    uint64_t acquired_rights = 0u;
    if (win_handle == PROS_WIN_HANDLE_INVALID ||
        win_handle <= UINT32_MAX ||
        win_duplicate == PROS_WIN_HANDLE_INVALID ||
        pros_win_handle_acquire(&win_source, win_duplicate,
            PROS_WIN_ACCESS_READ, PROS_OBJECT_FILE,
            &acquired_object, &acquired_rights) != 0 ||
        acquired_object != &guest_object ||
        acquired_rights != PROSENJIT_CAP_READ ||
        object_release(acquired_object) != 0 ||
        pros_win_handle_acquire(&win_source, win_duplicate,
            PROS_WIN_ACCESS_WRITE, PROS_OBJECT_FILE,
            &acquired_object, &acquired_rights) == 0 ||
        pros_win_handle_table_inherit(&win_source, &win_target) != 0 ||
        pros_win_handle_acquire(&win_target, win_handle,
            PROS_WIN_ACCESS_WRITE, PROS_OBJECT_FILE,
            &acquired_object, &acquired_rights) != 0 ||
        object_release(acquired_object) != 0 ||
        pros_win_handle_acquire(&win_target, win_duplicate,
            PROS_WIN_ACCESS_READ, PROS_OBJECT_FILE,
            &acquired_object, &acquired_rights) == 0)
        return -30;
    if (pros_win_handle_close(&win_source, win_handle) != 0 ||
        pros_win_handle_acquire(&win_source, win_handle,
            PROS_WIN_ACCESS_READ, PROS_OBJECT_FILE,
            &acquired_object, &acquired_rights) == 0 ||
        pros_win_handle_close(&win_source, win_duplicate) != 0 ||
        pros_win_handle_table_close_all(&win_target) != 0 ||
        pros_win_handle_table_empty(&win_source) != 0 ||
        pros_win_handle_table_empty(&win_target) != 0 ||
        guest_object.refcount != 1u ||
        object_release_owner(&guest_object) != 0)
        return -31;

    /*
     * SYNCHRONIZE is distinct from event mutation and is restricted to
     * process/thread/event objects. DuplicateHandle may attenuate but not
     * amplify either right.
     */
    object_init(&wait_rights_process, PROS_OBJECT_PROCESS);
    object_init(&wait_rights_file, PROS_OBJECT_FILE);
    if (object_event_init(&wait_rights_event, 1, 0) != 0)
        return -44;
    pros_win_handle_table_init(&wait_rights_table);
    uint64_t wait_event_handle = pros_win_handle_install(
        &wait_rights_table, &wait_rights_event.object,
        PROS_WIN_ACCESS_SYNCHRONIZE | PROS_WIN_ACCESS_EVENT_MODIFY_STATE,
        PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE |
            PROSENJIT_CAP_DUPLICATE, 0u);
    uint64_t wait_process_handle = pros_win_handle_install(
        &wait_rights_table, &wait_rights_process,
        PROS_WIN_ACCESS_SYNCHRONIZE, PROSENJIT_CAP_READ, 0u);
    uint64_t wait_sync_duplicate = pros_win_handle_duplicate(
        &wait_rights_table, wait_event_handle,
        PROS_WIN_ACCESS_SYNCHRONIZE, 0u);
    if (wait_event_handle == PROS_WIN_HANDLE_INVALID ||
        wait_process_handle == PROS_WIN_HANDLE_INVALID ||
        wait_sync_duplicate == PROS_WIN_HANDLE_INVALID ||
        pros_win_handle_install(&wait_rights_table, &wait_rights_file,
            PROS_WIN_ACCESS_SYNCHRONIZE, PROSENJIT_CAP_READ, 0u) !=
                PROS_WIN_HANDLE_INVALID ||
        pros_win_handle_install(&wait_rights_table, &wait_rights_process,
            PROS_WIN_ACCESS_EVENT_MODIFY_STATE, PROSENJIT_CAP_WRITE, 0u) !=
                PROS_WIN_HANDLE_INVALID)
        return -44;

    if (pros_win_handle_acquire(&wait_rights_table, wait_process_handle,
            PROS_WIN_ACCESS_SYNCHRONIZE, PROS_OBJECT_PROCESS,
            &acquired_object, &acquired_rights) != 0 ||
        acquired_object != &wait_rights_process ||
        acquired_rights != PROSENJIT_CAP_READ ||
        object_release(acquired_object) != 0)
        return -45;
    acquired_object = 0;
    acquired_rights = 0u;
    if (pros_win_handle_acquire(&wait_rights_table, wait_event_handle,
            PROS_WIN_ACCESS_EVENT_MODIFY_STATE, PROS_OBJECT_EVENT,
            &acquired_object, &acquired_rights) != 0 ||
        acquired_object != &wait_rights_event.object ||
        acquired_rights != (PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE |
                             PROSENJIT_CAP_DUPLICATE) ||
        object_release(acquired_object) != 0)
        return -45;
    acquired_object = 0;
    acquired_rights = 0u;
    if (pros_win_handle_acquire(&wait_rights_table, wait_sync_duplicate,
            PROS_WIN_ACCESS_SYNCHRONIZE, PROS_OBJECT_EVENT,
            &acquired_object, &acquired_rights) != 0 ||
        acquired_object != &wait_rights_event.object ||
        acquired_rights != PROSENJIT_CAP_READ ||
        object_release(acquired_object) != 0)
        return -46;
    acquired_object = 0;
    acquired_rights = 0u;
    if (pros_win_handle_acquire(&wait_rights_table, wait_sync_duplicate,
            PROS_WIN_ACCESS_EVENT_MODIFY_STATE, PROS_OBJECT_EVENT,
            &acquired_object, &acquired_rights) == 0)
        return -461;
    if (acquired_object != 0 || acquired_rights != 0u)
        return -462;
    if (pros_win_handle_table_close_all(&wait_rights_table) != 0)
        return -463;
    if (wait_rights_event.object.refcount != 1u)
        return -464;
    if (wait_rights_process.refcount != 1u)
        return -465;
    if (object_release_owner(&wait_rights_event.object) != 0)
        return -466;
    if (object_release_owner(&wait_rights_process) != 0 ||
        object_release_owner(&wait_rights_file) != 0)
        return -467;

    /* Cross-process Windows handle copy/move attenuates native authority. */
    object_init(&transfer_object, PROS_OBJECT_FILE);
    pros_win_handle_table_init(&win_transfer_source);
    pros_win_handle_table_init(&win_transfer_target);
    uint64_t transfer_source = pros_win_handle_install(
        &win_transfer_source, &transfer_object,
        PROS_WIN_ACCESS_READ | PROS_WIN_ACCESS_WRITE,
        PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE |
            PROSENJIT_CAP_TRANSFER | PROSENJIT_CAP_ADMIN, 0u);
    uint64_t transfer_copy = pros_win_handle_transfer(
        &win_transfer_source, &win_transfer_target, transfer_source,
        PROS_WIN_ACCESS_READ, 1u, 0u);
    if (transfer_source == PROS_WIN_HANDLE_INVALID ||
        transfer_copy == PROS_WIN_HANDLE_INVALID ||
        pros_win_handle_acquire(&win_transfer_source, transfer_source,
            PROS_WIN_ACCESS_WRITE, PROS_OBJECT_FILE,
            &acquired_object, &acquired_rights) != 0 ||
        object_release(acquired_object) != 0)
        return -42;
    if (pros_win_handle_acquire(&win_transfer_target, transfer_copy,
            PROS_WIN_ACCESS_READ, PROS_OBJECT_FILE,
            &acquired_object, &acquired_rights) != 0 ||
        acquired_object != &transfer_object ||
        acquired_rights != PROSENJIT_CAP_READ ||
        object_release(acquired_object) != 0)
        return -42;
    if (pros_win_handle_acquire(&win_transfer_target, transfer_copy,
            PROS_WIN_ACCESS_WRITE, PROS_OBJECT_FILE,
            &acquired_object, &acquired_rights) == 0) {
        (void)object_release(acquired_object);
        return -42;
    }
    if (acquired_object != 0)
        return -42;

    uint64_t transfer_move = pros_win_handle_transfer(
        &win_transfer_source, &win_transfer_target, transfer_source,
        PROS_WIN_ACCESS_WRITE, 0u, 1u);
    if (transfer_move == PROS_WIN_HANDLE_INVALID)
        return -43;
    if (pros_win_handle_acquire(&win_transfer_source, transfer_source,
            PROS_WIN_ACCESS_READ, PROS_OBJECT_FILE,
            &acquired_object, &acquired_rights) == 0) {
        (void)object_release(acquired_object);
        return -43;
    }
    if (pros_win_handle_acquire(&win_transfer_target, transfer_move,
            PROS_WIN_ACCESS_WRITE, PROS_OBJECT_FILE,
            &acquired_object, &acquired_rights) != 0 ||
        acquired_object != &transfer_object ||
        acquired_rights != PROSENJIT_CAP_WRITE ||
        object_release(acquired_object) != 0 ||
        pros_win_handle_close(&win_transfer_target, transfer_copy) != 0 ||
        pros_win_handle_close(&win_transfer_target, transfer_move) != 0 ||
        pros_win_handle_table_empty(&win_transfer_source) != 0 ||
        pros_win_handle_table_empty(&win_transfer_target) != 0 ||
        transfer_object.refcount != 1u ||
        object_release_owner(&transfer_object) != 0)
        return -43;

    /* Linux dup shares one open-description object; CLOEXEC is per descriptor. */
    object_init(&guest_object, PROS_OBJECT_FILE);
    pros_linux_fd_table_init(&fd_source);
    pros_linux_fd_table_init(&fd_target);
    /* An in-flight RESERVED slot must abort inheritance without mutation. */
    fd_source.entries[0].state = PROS_LINUX_FD_ENTRY_RESERVED;
    if (pros_linux_fd_table_inherit(&fd_source, &fd_target) == 0 ||
        pros_linux_fd_table_empty(&fd_target) != 0)
        return -34;
    pros_linux_fd_table_init(&fd_source);
    int32_t fd0 = pros_linux_fd_install(
        &fd_source, &guest_object,
        PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE,
        PROS_LINUX_FD_CLOEXEC, 0);
    int32_t fd1 = pros_linux_fd_dup(&fd_source, fd0, 0);
    int32_t fd7 = pros_linux_fd_dup2(&fd_source, fd0, 7);
    if (fd0 != 0 || fd1 != 1 || fd7 != 7 ||
        pros_linux_fd_table_inherit(&fd_source, &fd_target) != 0 ||
        object_release(&guest_object) != 0 ||
        guest_object.refcount != 6u ||
        pros_linux_fd_acquire(&fd_source, fd0, PROS_OBJECT_FILE,
            &acquired_object, &acquired_rights, &access) != 0 ||
        acquired_object != &guest_object ||
        (access & PROS_LINUX_FD_CLOEXEC) == 0u ||
        object_release(acquired_object) != 0 ||
        pros_linux_fd_acquire(&fd_source, fd1, PROS_OBJECT_FILE,
            &acquired_object, &acquired_rights, &access) != 0 ||
        acquired_object != &guest_object || access != 0u ||
        object_release(acquired_object) != 0 ||
        pros_linux_fd_close_on_exec(&fd_source) != 1 ||
        pros_linux_fd_acquire(&fd_source, fd0, PROS_OBJECT_NONE,
            &acquired_object, &acquired_rights, &access) == 0 ||
        pros_linux_fd_acquire(&fd_target, fd0, PROS_OBJECT_FILE,
            &acquired_object, &acquired_rights, &access) != 0 ||
        object_release(acquired_object) != 0 ||
        pros_linux_fd_table_close_all(&fd_source) != 0 ||
        pros_linux_fd_table_close_all(&fd_target) != 0 ||
        pros_linux_fd_table_empty(&fd_source) != 0 ||
        pros_linux_fd_table_empty(&fd_target) != 0 ||
        guest_object.refcount != 0u ||
        guest_object.type != PROS_OBJECT_NONE)
        return -32;

    /*
     * Linux dup2 semantics: oldfd == newfd is a successful no-op, while
     * replacing a CLOEXEC target clears CLOEXEC on the new descriptor.
     */
    object_init(&dup2_cloexec_object, PROS_OBJECT_FILE);
    pros_linux_fd_table_init(&dup2_cloexec_table);
    int32_t cloexec_fd = pros_linux_fd_install(
        &dup2_cloexec_table, &dup2_cloexec_object,
        PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE,
        PROS_LINUX_FD_CLOEXEC, 0);
    int32_t plain_fd = pros_linux_fd_dup(&dup2_cloexec_table,
                                         cloexec_fd, 0);
    if (cloexec_fd != 0 || plain_fd != 1 ||
        pros_linux_fd_dup2(&dup2_cloexec_table,
                           cloexec_fd, cloexec_fd) != cloexec_fd ||
        pros_linux_fd_dup2(&dup2_cloexec_table,
                           plain_fd, cloexec_fd) != cloexec_fd ||
        pros_linux_fd_acquire(&dup2_cloexec_table, cloexec_fd,
            PROS_OBJECT_FILE, &acquired_object,
            &acquired_rights, &access) != 0 ||
        acquired_object != &dup2_cloexec_object || access != 0u ||
        object_release(acquired_object) != 0 ||
        object_release(&dup2_cloexec_object) != 0 ||
        pros_linux_fd_table_close_all(&dup2_cloexec_table) != 0 ||
        pros_linux_fd_table_empty(&dup2_cloexec_table) != 0 ||
        dup2_cloexec_object.refcount != 0u ||
        dup2_cloexec_object.type != PROS_OBJECT_NONE)
        return -33;

    /*
     * Corrupted Linux FD metadata must fail closed. Exercise each entry
     * invariant independently and verify failed operations do not consume
     * the descriptor's object reference or publish partially initialized
     * acquire outputs.
     */
    object_init(&fd_corruption_object, PROS_OBJECT_FILE);
    pros_linux_fd_table_init(&fd_corruption_table);
    int32_t corrupt_fd = pros_linux_fd_install(
        &fd_corruption_table, &fd_corruption_object,
        PROSENJIT_CAP_READ, 0u, 0);
    if (corrupt_fd != 0 || fd_corruption_object.refcount != 2u)
        return -44;
    struct pros_linux_fd_entry *corrupt_entry =
        &fd_corruption_table.entries[corrupt_fd];
    struct pros_object *corrupt_acquired = 0;
    uint64_t corrupt_rights = UINT64_MAX;
    uint32_t corrupt_flags = UINT32_MAX;

    corrupt_entry->native_rights |= (1ULL << 63);
    if (pros_linux_fd_acquire(&fd_corruption_table, corrupt_fd,
            PROS_OBJECT_FILE, &corrupt_acquired, &corrupt_rights,
            &corrupt_flags) == 0 || corrupt_acquired != 0 ||
        corrupt_rights != 0u || corrupt_flags != 0u ||
        pros_linux_fd_dup(&fd_corruption_table, corrupt_fd, 0) !=
            PROS_LINUX_FD_INVALID ||
        pros_linux_fd_close(&fd_corruption_table, corrupt_fd) == 0 ||
        pros_linux_fd_table_can_close_all(&fd_corruption_table) == 0 ||
        fd_corruption_object.refcount != 2u)
        return -45;
    corrupt_entry->native_rights = 0u;
    pros_linux_fd_table_init(&fd_corruption_target);
    if (pros_linux_fd_acquire(&fd_corruption_table, corrupt_fd,
            PROS_OBJECT_FILE, &corrupt_acquired, &corrupt_rights,
            &corrupt_flags) == 0 ||
        pros_linux_fd_dup(&fd_corruption_table, corrupt_fd, 0) !=
            PROS_LINUX_FD_INVALID ||
        pros_linux_fd_table_inherit(&fd_corruption_table,
                                    &fd_corruption_target) == 0 ||
        pros_linux_fd_table_empty(&fd_corruption_target) != 0 ||
        pros_linux_fd_close(&fd_corruption_table, corrupt_fd) == 0 ||
        fd_corruption_object.refcount != 2u)
        return -52;
    corrupt_entry->native_rights = PROSENJIT_CAP_READ;

    corrupt_entry->open_description->type = PROS_OBJECT_PROCESS;
    if (pros_linux_fd_acquire(&fd_corruption_table, corrupt_fd,
            PROS_OBJECT_FILE, &corrupt_acquired, &corrupt_rights,
            &corrupt_flags) == 0 ||
        pros_linux_fd_dup(&fd_corruption_table, corrupt_fd, 0) !=
            PROS_LINUX_FD_INVALID ||
        pros_linux_fd_table_can_close_all(&fd_corruption_table) == 0 ||
        pros_linux_fd_close(&fd_corruption_table, corrupt_fd) == 0 ||
        fd_corruption_object.refcount != 2u)
        return -53;
    corrupt_entry->open_description->type = PROS_OBJECT_FILE;

    corrupt_entry->open_description->subtype = 0xFFu;
    if (pros_linux_fd_acquire(&fd_corruption_table, corrupt_fd,
            PROS_OBJECT_FILE, &corrupt_acquired, &corrupt_rights,
            &corrupt_flags) == 0 ||
        pros_linux_fd_dup(&fd_corruption_table, corrupt_fd, 0) !=
            PROS_LINUX_FD_INVALID ||
        pros_linux_fd_table_can_close_all(&fd_corruption_table) == 0 ||
        pros_linux_fd_close(&fd_corruption_table, corrupt_fd) == 0 ||
        fd_corruption_object.refcount != 2u)
        return -54;
    corrupt_entry->open_description->subtype = PROS_OBJECT_SUBTYPE_GENERIC;

    corrupt_entry->open_description->flags |= 0x8000u;
    if (pros_linux_fd_acquire(&fd_corruption_table, corrupt_fd,
            PROS_OBJECT_FILE, &corrupt_acquired, &corrupt_rights,
            &corrupt_flags) == 0 || corrupt_acquired != 0 ||
        pros_linux_fd_dup(&fd_corruption_table, corrupt_fd, 0) !=
            PROS_LINUX_FD_INVALID ||
        pros_linux_fd_close(&fd_corruption_table, corrupt_fd) == 0 ||
        pros_linux_fd_table_can_close_all(&fd_corruption_table) == 0 ||
        fd_corruption_object.refcount != 2u)
        return -56;
    corrupt_entry->open_description->flags = 0u;

    corrupt_entry->open_description->reserved = 1u;
    if (pros_linux_fd_acquire(&fd_corruption_table, corrupt_fd,
            PROS_OBJECT_FILE, &corrupt_acquired, &corrupt_rights,
            &corrupt_flags) == 0 || corrupt_acquired != 0 ||
        pros_linux_fd_dup(&fd_corruption_table, corrupt_fd, 0) !=
            PROS_LINUX_FD_INVALID ||
        pros_linux_fd_close(&fd_corruption_table, corrupt_fd) == 0 ||
        pros_linux_fd_table_can_close_all(&fd_corruption_table) == 0 ||
        fd_corruption_object.refcount != 2u)
        return -57;
    corrupt_entry->open_description->reserved = 0u;

    corrupt_entry->descriptor_flags = 0x80000000u;
    if (pros_linux_fd_acquire(&fd_corruption_table, corrupt_fd,
            PROS_OBJECT_FILE, &corrupt_acquired, &corrupt_rights,
            &corrupt_flags) == 0 || corrupt_acquired != 0 ||
        corrupt_rights != 0u || corrupt_flags != 0u ||
        pros_linux_fd_close(&fd_corruption_table, corrupt_fd) == 0 ||
        fd_corruption_object.refcount != 2u)
        return -46;
    corrupt_entry->descriptor_flags = 0u;

    corrupt_entry->reserved[0] = 1u;
    if (pros_linux_fd_acquire(&fd_corruption_table, corrupt_fd,
            PROS_OBJECT_FILE, &corrupt_acquired, &corrupt_rights,
            &corrupt_flags) == 0 ||
        pros_linux_fd_close(&fd_corruption_table, corrupt_fd) == 0 ||
        fd_corruption_object.refcount != 2u)
        return -47;
    corrupt_entry->reserved[0] = 0u;

    corrupt_entry->state = 0xFFu;
    if (pros_linux_fd_acquire(&fd_corruption_table, corrupt_fd,
            PROS_OBJECT_FILE, &corrupt_acquired, &corrupt_rights,
            &corrupt_flags) == 0 ||
        pros_linux_fd_close(&fd_corruption_table, corrupt_fd) == 0 ||
        pros_linux_fd_table_can_close_all(&fd_corruption_table) == 0 ||
        fd_corruption_object.refcount != 2u)
        return -48;
    corrupt_entry->state = PROS_LINUX_FD_ENTRY_OPEN;

    corrupt_entry->open_description = 0;
    if (pros_linux_fd_acquire(&fd_corruption_table, corrupt_fd,
            PROS_OBJECT_FILE, &corrupt_acquired, &corrupt_rights,
            &corrupt_flags) == 0 ||
        pros_linux_fd_close(&fd_corruption_table, corrupt_fd) == 0 ||
        fd_corruption_object.refcount != 2u)
        return -49;
    corrupt_entry->open_description = &fd_corruption_object;

    /* A live-looking entry may not refer to an object with zero references. */
    fd_corruption_object.refcount = 0u;
    if (pros_linux_fd_acquire(&fd_corruption_table, corrupt_fd,
            PROS_OBJECT_FILE, &corrupt_acquired, &corrupt_rights,
            &corrupt_flags) == 0 || corrupt_acquired != 0 ||
        pros_linux_fd_dup(&fd_corruption_table, corrupt_fd, 0) !=
            PROS_LINUX_FD_INVALID ||
        pros_linux_fd_close(&fd_corruption_table, corrupt_fd) == 0 ||
        pros_linux_fd_table_can_close_all(&fd_corruption_table) == 0)
        return -51;
    fd_corruption_object.refcount = 2u;

    /* Reference saturation must not publish a duplicate or leak a slot. */
    fd_corruption_object.refcount = UINT32_MAX;
    if (pros_linux_fd_dup(&fd_corruption_table, corrupt_fd, 0) !=
            PROS_LINUX_FD_INVALID ||
        pros_linux_fd_table_empty(&fd_corruption_target) != 0 ||
        pros_linux_fd_install(&fd_corruption_target,
            &fd_corruption_object, PROSENJIT_CAP_READ, 0u, 0) !=
            PROS_LINUX_FD_INVALID ||
        pros_linux_fd_table_empty(&fd_corruption_target) != 0 ||
        fd_corruption_object.refcount != UINT32_MAX)
        return -55;
    fd_corruption_object.refcount = 2u;

    if (pros_linux_fd_close(&fd_corruption_table, corrupt_fd) != 0 ||
        pros_linux_fd_table_empty(&fd_corruption_table) != 0 ||
        fd_corruption_object.refcount != 1u ||
        object_release_owner(&fd_corruption_object) != 0 ||
        fd_corruption_object.type != PROS_OBJECT_NONE)
        return -50;

    handle = handle_alloc(&source, &object,
                          PROSENJIT_CAP_READ |
                          PROSENJIT_CAP_DUPLICATE |
                          PROSENJIT_CAP_TRANSFER);
    if (handle == PROSENJIT_HANDLE_INVALID || object.refcount != 2u ||
        handle_check(&source, handle, PROSENJIT_CAP_READ,
                     PROS_OBJECT_FILE) != 0 ||
        handle_check(&source, handle, PROSENJIT_CAP_WRITE,
                     PROS_OBJECT_FILE) == 0 ||
        handle_check(&source, handle, PROSENJIT_CAP_READ,
                     PROS_OBJECT_DEVICE) == 0)
        return -1;

    /* No unused upper bits may alias a valid capability token. */
    if (handle_check(&source, handle | (1ULL << 32),
                     PROSENJIT_CAP_READ, PROS_OBJECT_FILE) == 0 ||
        handle_close(&source, handle | (1ULL << 32)) == 0 ||
        handle_duplicate(&source, handle | (1ULL << 32),
                         PROSENJIT_CAP_READ) != PROSENJIT_HANDLE_INVALID ||
        handle_transfer_copy(&source, &target, handle | (1ULL << 32),
                             PROSENJIT_CAP_READ) != PROSENJIT_HANDLE_INVALID ||
        handle_transfer_move(&source, &target, handle | (1ULL << 32),
                             PROSENJIT_CAP_READ) != PROSENJIT_HANDLE_INVALID ||
        object.refcount != 2u)
        return -2;

    duplicate = handle_duplicate(&source, handle, PROSENJIT_CAP_READ);
    if (duplicate == PROSENJIT_HANDLE_INVALID || object.refcount != 3u ||
        handle_check(&source, duplicate, PROSENJIT_CAP_READ,
                     PROS_OBJECT_FILE) != 0 ||
        handle_check(&source, duplicate, PROSENJIT_CAP_DUPLICATE,
                     PROS_OBJECT_FILE) == 0 ||
        handle_duplicate(&source, duplicate, PROSENJIT_CAP_WRITE) !=
            PROSENJIT_HANDLE_INVALID)
        return -3;

    copied = handle_transfer_copy(&source, &target, handle,
                                  PROSENJIT_CAP_READ);
    if (copied == PROSENJIT_HANDLE_INVALID || object.refcount != 4u ||
        handle_check(&source, handle, PROSENJIT_CAP_TRANSFER,
                     PROS_OBJECT_FILE) != 0 ||
        handle_check(&target, copied, PROSENJIT_CAP_READ,
                     PROS_OBJECT_FILE) != 0)
        return -4;

    moved = handle_transfer_move(&source, &target, handle,
                                 PROSENJIT_CAP_READ);
    if (moved == PROSENJIT_HANDLE_INVALID || object.refcount != 4u ||
        handle_check(&source, handle, 0u, PROS_OBJECT_NONE) == 0 ||
        handle_check(&target, moved, PROSENJIT_CAP_READ,
                     PROS_OBJECT_FILE) != 0)
        return -5;

    refcount_before = object.refcount;
    if (handle_close(&source, handle) == 0 ||
        handle_close(&source, handle | (1ULL << 40)) == 0 ||
        object.refcount != refcount_before ||
        handle_close(&source, duplicate) != 0 ||
        object.refcount != refcount_before - 1u ||
        handle_close(&source, duplicate) == 0 ||
        handle_close(&target, copied) != 0 ||
        handle_close(&target, moved) != 0 ||
        object.refcount != 1u)
        return -6;

    /* Reuse increments generation; the old token never names the new entry. */
    stale = handle_alloc(&source, &object, PROSENJIT_CAP_READ);
    if (stale == PROSENJIT_HANDLE_INVALID ||
        handle_close(&source, stale) != 0)
        return -7;
    handle = handle_alloc(&source, &object, PROSENJIT_CAP_READ);
    if (handle == PROSENJIT_HANDLE_INVALID || handle == stale ||
        handle_check(&source, stale, 0u, PROS_OBJECT_NONE) == 0 ||
        handle_check(&source, handle, PROSENJIT_CAP_READ,
                     PROS_OBJECT_FILE) != 0)
        return -8;

    if (handle_decode(handle, &slot, &generation) != 0)
        return -9;
    refcount_before = object.refcount;
    source.entries[slot].reserved = 1u;
    if (handle_close(&source, handle) == 0 ||
        source.entries[slot].object != &object ||
        object.refcount != refcount_before)
        return -10;
    source.entries[slot].reserved = 0u;

    /* A corrupt zero refcount must not cause close to discard the handle. */
    object.refcount = 0u;
    if (handle_close(&source, handle) == 0 ||
        source.entries[slot].object != &object)
        return -11;
    object.refcount = refcount_before;
    if (handle_close(&source, handle) != 0 || object.refcount != 1u)
        return -12;

    /* Close-all validates the entire table before releasing any reference. */
    handle = handle_alloc(&source, &object, PROSENJIT_CAP_READ);
    duplicate = handle_alloc(&source, &object, PROSENJIT_CAP_READ);
    if (handle == PROSENJIT_HANDLE_INVALID ||
        duplicate == PROSENJIT_HANDLE_INVALID || object.refcount != 3u ||
        handle_decode(duplicate, &slot, &generation) != 0)
        return -13;
    source.entries[slot].reserved = 1u;
    if (handle_table_close_all(&source) == 0 ||
        object.refcount != 3u ||
        handle_check(&source, handle, PROSENJIT_CAP_READ,
                     PROS_OBJECT_FILE) != 0)
        return -14;
    source.entries[slot].reserved = 0u;
    if (handle_table_close_all(&source) != 0 || object.refcount != 1u)
        return -15;

    /* Corrupt empty slots are skipped, never used to mint a handle. */
    handle_table_init(&source);
    source.entries[1].reserved = 1u;
    handle = handle_alloc(&source, &object, PROSENJIT_CAP_READ);
    if (handle == PROSENJIT_HANDLE_INVALID ||
        (handle & HANDLE_SLOT_MASK) != 2u ||
        source.entries[1].reserved != 1u ||
        handle_close(&source, handle) != 0)
        return -23;
    source.entries[1].reserved = 0u;

    /* Generation exhaustion retires a slot instead of wrapping into ABA. */
    handle_table_init(&generation_table);
    object_init(&generation_object, PROS_OBJECT_FILE);
    generation_table.entries[1].generation = UINT16_MAX;
    handle = handle_alloc(&generation_table, &generation_object,
                          PROSENJIT_CAP_READ);
    if (handle == PROSENJIT_HANDLE_INVALID ||
        (handle & HANDLE_SLOT_MASK) != 2u ||
        handle_close(&generation_table, handle) != 0 ||
        generation_object.refcount != 1u)
        return -16;

    /* Full-table exhaustion is fail-closed and close-all releases every ref. */
    handle_table_init(&capacity_table);
    for (uint32_t i = 0u; i < PROSENJIT_HANDLE_MAX; ++i)
        object_init(&capacity_objects[i], PROS_OBJECT_FILE);
    for (uint32_t i = 1u; i < PROSENJIT_HANDLE_MAX; ++i) {
        if (handle_alloc(&capacity_table, &capacity_objects[i],
                         PROSENJIT_CAP_READ) == PROSENJIT_HANDLE_INVALID)
            return -17;
    }
    if (handle_alloc(&capacity_table, &capacity_objects[0],
                     PROSENJIT_CAP_READ) != PROSENJIT_HANDLE_INVALID ||
        handle_table_close_all(&capacity_table) != 0)
        return -18;
    for (uint32_t i = 0u; i < PROSENJIT_HANDLE_MAX; ++i)
        if (capacity_objects[i].refcount != 1u ||
            capacity_objects[i].type != PROS_OBJECT_FILE)
            return -19;

    /* Owners cannot destroy backing storage while a handle still exists. */
    handle = handle_alloc(&source, &final_object, PROSENJIT_CAP_READ);
    if (handle == PROSENJIT_HANDLE_INVALID ||
        final_object.refcount != 2u ||
        object_release_owner(&final_object) == 0 ||
        final_object.refcount != 2u ||
        handle_close(&source, handle) != 0 ||
        final_object.refcount != 1u ||
        object_release_owner(&final_object) != 0 ||
        final_object.refcount != 0u ||
        final_object.type != PROS_OBJECT_NONE ||
        object_retain(&final_object) == 0 ||
        object_release(&final_object) == 0 ||
        handle_alloc(&source, &final_object, PROSENJIT_CAP_READ) !=
            PROSENJIT_HANDLE_INVALID)
        return -20;

    /* Refcount overflow and corrupted reserved state are fail-closed. */
    object.refcount = UINT32_MAX;
    if (object_retain(&object) == 0 || object.refcount != UINT32_MAX)
        return -21;
    object.refcount = 1u;
    object.flags = 0x8000u;
    if (object_retain(&object) == 0 ||
        handle_alloc(&source, &object, PROSENJIT_CAP_READ) !=
            PROSENJIT_HANDLE_INVALID)
        return -22;
    object.flags = 0u;

    /* Object-wide revocation invalidates all copies but preserves close. */
    object_init(&revoke_object, PROS_OBJECT_FILE);
    handle_table_init(&revoke_source);
    handle_table_init(&revoke_target);
    revoke_handle = handle_alloc(
        &revoke_source, &revoke_object,
        PROSENJIT_CAP_READ | PROSENJIT_CAP_DUPLICATE |
            PROSENJIT_CAP_TRANSFER);
    if (revoke_handle == PROSENJIT_HANDLE_INVALID)
        return -25;
    revoke_duplicate = handle_duplicate(&revoke_source, revoke_handle,
                                        PROSENJIT_CAP_READ);
    revoke_copy = handle_transfer_copy(&revoke_source, &revoke_target,
                                       revoke_handle, PROSENJIT_CAP_READ);
    if (revoke_duplicate == PROSENJIT_HANDLE_INVALID ||
        revoke_copy == PROSENJIT_HANDLE_INVALID ||
        revoke_object.refcount != 4u ||
        object_revoke_all(&revoke_object) != 0 ||
        object_revoke_all(&revoke_object) == 0 ||
        handle_check(&revoke_source, revoke_handle, PROSENJIT_CAP_READ,
                     PROS_OBJECT_FILE) == 0 ||
        handle_check(&revoke_source, revoke_duplicate, PROSENJIT_CAP_READ,
                     PROS_OBJECT_FILE) == 0 ||
        handle_check(&revoke_target, revoke_copy, PROSENJIT_CAP_READ,
                     PROS_OBJECT_FILE) == 0 ||
        object_retain(&revoke_object) == 0 ||
        handle_alloc(&revoke_target, &revoke_object,
                     PROSENJIT_CAP_READ) != PROSENJIT_HANDLE_INVALID ||
        handle_duplicate(&revoke_source, revoke_handle,
                         PROSENJIT_CAP_READ) != PROSENJIT_HANDLE_INVALID ||
        handle_transfer_copy(&revoke_source, &revoke_target, revoke_handle,
                             PROSENJIT_CAP_READ) != PROSENJIT_HANDLE_INVALID ||
        handle_transfer_move(&revoke_source, &revoke_target, revoke_handle,
                             PROSENJIT_CAP_READ) != PROSENJIT_HANDLE_INVALID)
        return -26;
    if (handle_table_close_all(&revoke_source) != 0 ||
        handle_table_close_all(&revoke_target) != 0 ||
        revoke_object.refcount != 1u ||
        object_release_owner(&revoke_object) != 0 ||
        revoke_object.refcount != 0u ||
        revoke_object.type != PROS_OBJECT_NONE)
        return -27;

    if (object_release_owner(&object) != 0 ||
        object.refcount != 0u || object.type != PROS_OBJECT_NONE)
        return -24;


    /* Multi-event immediate WaitAny/WaitAll validates the entire set first. */
    {
        static struct pros_event_object wait_many_a, wait_many_b, invalid_event;
        struct pros_event_object *wait_many[2] = {
            &wait_many_a, &wait_many_b
        };
        uint32_t wait_many_winner = PROS_WAIT_WINNER_NONE;
        if (object_event_init(&wait_many_a, 0, 0) != 0 ||
            object_event_init(&wait_many_b, 0, 0) != 0 ||
            object_event_set(&wait_many_a) != 0 ||
            object_event_set(&wait_many_b) != 0 ||
            object_event_wait_many(wait_many, 2u, PROS_WAIT_SET_ANY,
                                   &wait_many_winner) != 1 ||
            wait_many_winner != 0u ||
            object_event_is_signaled(&wait_many_a) != 0 ||
            object_event_is_signaled(&wait_many_b) != 1)
            return -28;
        if (object_event_wait_many(wait_many, 2u, PROS_WAIT_SET_ALL, 0) != -1)
            return -28; /* no current thread: the remaining set is not ready */
        if (object_event_set(&wait_many_a) != 0 ||
            object_event_wait_many(wait_many, 2u, PROS_WAIT_SET_ALL, 0) != 1 ||
            object_event_is_signaled(&wait_many_a) != 0 ||
            object_event_is_signaled(&wait_many_b) != 0)
            return -28;
        if (object_event_set(&wait_many_a) != 0 ||
            object_event_wait_many(
                (struct pros_event_object *const[2]){
                    &wait_many_a, &invalid_event
                }, 2u, PROS_WAIT_SET_ANY, &wait_many_winner) != -1 ||
            object_event_is_signaled(&wait_many_a) != 1 ||
            object_event_wait_many(
                (struct pros_event_object *const[2]){
                    &wait_many_a, &wait_many_a
                }, 2u, PROS_WAIT_SET_ANY, 0) != -1 ||
            object_event_is_signaled(&wait_many_a) != 1)
            return -28;
        if (object_release_owner(&wait_many_a.object) != 0 ||
            object_release_owner(&wait_many_b.object) != 0)
            return -28;
    }

    /* Manual-reset events stay signaled until explicitly reset. */
    {
        static struct pros_event_object manual_event;
        if (object_event_init(&manual_event, 1, 0) != 0 ||
            object_event_try_acquire(&manual_event) != 0 ||
            object_event_set(&manual_event) != 0 ||
            object_event_try_acquire(&manual_event) != 1 ||
            object_event_try_acquire(&manual_event) != 1 ||
            object_event_is_signaled(&manual_event) != 1 ||
            object_event_reset(&manual_event) != 0 ||
            object_event_try_acquire(&manual_event) != 0 ||
            object_release_owner(&manual_event.object) != 0)
            return -29;
    }

    /* Auto-reset events retain at most one signal and consume it once. */
    {
        static struct pros_event_object auto_event;
        if (object_event_init(&auto_event, 0, 0) != 0 ||
            object_event_set(&auto_event) != 0 ||
            object_event_set(&auto_event) != 0 ||
            object_event_is_signaled(&auto_event) != 1 ||
            object_event_try_acquire(&auto_event) != 1 ||
            object_event_try_acquire(&auto_event) != 0 ||
            object_event_set(&auto_event) != 0 ||
            object_revoke_all(&auto_event.object) != 0 ||
            object_event_try_acquire(&auto_event) != -1 ||
            object_event_set(&auto_event) == 0 ||
            object_event_reset(&auto_event) == 0 ||
            object_release_owner(&auto_event.object) != 0)
            return -30;
    }

    /*
     * Scheduler-backed event waiter regressions use kernel-owned synthetic
     * threads so wake, enqueue rollback, reset-after-set, cancellation handoff
     * and revocation are exercised without a guest syscall dependency.
     */
    {
        static struct pros_event_object auto_wait_event;
        static struct pros_thread auto_waiter_a, auto_waiter_b;
        auto_waiter_a = (struct pros_thread){0};
        auto_waiter_b = (struct pros_thread){0};
        auto_waiter_a.owner_kind = PROS_THREAD_OWNER_KERNEL;
        auto_waiter_b.owner_kind = PROS_THREAD_OWNER_KERNEL;
        auto_waiter_a.state = PROS_THREAD_BLOCKED;
        auto_waiter_b.state = PROS_THREAD_BLOCKED;
        if (object_event_init(&auto_wait_event, 0, 0) != 0 ||
            object_event_selftest_register_waiter(&auto_wait_event,
                                                   &auto_waiter_a) != 0 ||
            object_event_selftest_register_waiter(&auto_wait_event,
                                                   &auto_waiter_b) != 0)
            return -50;
        thread_test_fail_enqueue_once();
        if (object_event_set(&auto_wait_event) != 0 ||
            auto_wait_event.waiter_count != 2u ||
            auto_wait_event.wake_pending[0] != 1u ||
            auto_wait_event.signaled != 0u ||
            event_waiter_preflight_cancel(&auto_waiter_a,
                                          &auto_wait_event) == 0 ||
            event_waiter_cancel(&auto_waiter_a, &auto_wait_event) == 0 ||
            auto_wait_event.waiter_count != 2u ||
            auto_wait_event.waiters[0] != pros_wait_registration_find_link(&auto_waiter_a.wait_registration, PROS_THREAD_WAIT_EVENT, &auto_wait_event) ||
            auto_waiter_a.state != PROS_THREAD_BLOCKED)
            return -51;
        /* The already-committed auto-reset signal must retry the same waiter. */
        if (event_waiter_retry(&auto_waiter_a, &auto_wait_event) != 0 ||
            auto_wait_event.waiter_count != 1u ||
            auto_wait_event.waiters[0] != pros_wait_registration_find_link(&auto_waiter_b.wait_registration, PROS_THREAD_WAIT_EVENT, &auto_wait_event) ||
            auto_waiter_a.state != PROS_THREAD_READY ||
            auto_waiter_b.state != PROS_THREAD_BLOCKED ||
            auto_wait_event.signaled != 0u ||
            !thread_is_queued(&auto_waiter_a) ||
            thread_remove_queued(&auto_waiter_a) != 0 ||
            event_waiter_preflight_cancel(&auto_waiter_b,
                                          &auto_wait_event) != 0 ||
            event_waiter_cancel(&auto_waiter_b, &auto_wait_event) != 0 ||
            auto_wait_event.waiter_count != 0u ||
            object_release_owner(&auto_wait_event.object) != 0)
            return -52;
        auto_waiter_a.state = PROS_THREAD_DEAD;
        auto_waiter_b.state = PROS_THREAD_DEAD;
    }

    /*
     * EVENT cancellation must fail closed if the typed registration tuple is
     * damaged: preserve the waiter link and its retained object reference.
     */
    {
        static struct pros_event_object cancel_guard_event;
        static struct pros_thread cancel_guard_waiter;
        cancel_guard_waiter = (struct pros_thread){0};
        cancel_guard_waiter.owner_kind = PROS_THREAD_OWNER_KERNEL;
        cancel_guard_waiter.state = PROS_THREAD_BLOCKED;
        if (object_event_init(&cancel_guard_event, 1, 0) != 0 ||
            object_event_selftest_register_waiter(&cancel_guard_event,
                                                   &cancel_guard_waiter) != 0)
            return -53;
        const struct pros_thread_wait_ops *saved_ops =
            cancel_guard_waiter.wait_ops;
        cancel_guard_waiter.wait_ops = 0;
        if (event_waiter_cancel(&cancel_guard_waiter,
                                &cancel_guard_event) == 0 ||
            cancel_guard_event.waiter_count != 1u ||
            cancel_guard_event.waiters[0] != pros_wait_registration_find_link(&cancel_guard_waiter.wait_registration, PROS_THREAD_WAIT_EVENT, &cancel_guard_event) ||
            cancel_guard_event.object.refcount != 2u ||
            cancel_guard_waiter.wait_kind != PROS_THREAD_WAIT_EVENT ||
            cancel_guard_waiter.wait_channel != &cancel_guard_event) {
            cancel_guard_waiter.wait_ops = saved_ops;
            return -53;
        }
        cancel_guard_waiter.wait_ops = saved_ops;

        /* A non-NULL but incomplete operations table must also fail closed. */
        struct pros_thread_wait_ops malformed_ops = *saved_ops;
        malformed_ops.retry = 0;
        cancel_guard_waiter.wait_ops = &malformed_ops;
        if (object_event_set(&cancel_guard_event) == 0 ||
            event_waiter_cancel(&cancel_guard_waiter,
                                &cancel_guard_event) == 0 ||
            cancel_guard_event.waiter_count != 1u ||
            cancel_guard_event.waiters[0] != pros_wait_registration_find_link(&cancel_guard_waiter.wait_registration, PROS_THREAD_WAIT_EVENT, &cancel_guard_event) ||
            cancel_guard_event.object.refcount != 2u) {
            cancel_guard_waiter.wait_ops = saved_ops;
            return -53;
        }
        cancel_guard_waiter.wait_ops = saved_ops;

        /* A complete but foreign backend must not operate on this EVENT. */
        struct pros_thread_wait_ops foreign_ops = *saved_ops;
        cancel_guard_waiter.wait_ops = &foreign_ops;
        if (object_event_set(&cancel_guard_event) == 0 ||
            event_waiter_cancel(&cancel_guard_waiter,
                                &cancel_guard_event) == 0 ||
            cancel_guard_event.waiter_count != 1u ||
            cancel_guard_event.waiters[0] != pros_wait_registration_find_link(&cancel_guard_waiter.wait_registration, PROS_THREAD_WAIT_EVENT, &cancel_guard_event) ||
            cancel_guard_event.object.refcount != 2u) {
            cancel_guard_waiter.wait_ops = saved_ops;
            return -53;
        }
        cancel_guard_waiter.wait_ops = saved_ops;

        if (event_waiter_cancel(&cancel_guard_waiter,
                                &cancel_guard_event) != 0 ||
            cancel_guard_event.waiter_count != 0u ||
            cancel_guard_event.object.refcount != 1u ||
            cancel_guard_waiter.wait_kind != PROS_THREAD_WAIT_NONE ||
            cancel_guard_waiter.wait_channel || cancel_guard_waiter.wait_ops ||
            object_release_owner(&cancel_guard_event.object) != 0)
            return -54;
        cancel_guard_waiter.state = PROS_THREAD_DEAD;
    }

    {
        static struct pros_event_object manual_wait_event;
        static struct pros_thread manual_waiter;
        manual_waiter = (struct pros_thread){0};
        manual_waiter.owner_kind = PROS_THREAD_OWNER_KERNEL;
        manual_waiter.state = PROS_THREAD_BLOCKED;
        if (object_event_init(&manual_wait_event, 1, 0) != 0 ||
            object_event_selftest_register_waiter(&manual_wait_event,
                                                   &manual_waiter) != 0)
            return -53;
        thread_test_fail_enqueue_once();
        if (object_event_set(&manual_wait_event) != 0 ||
            manual_wait_event.wake_pending[0] != 1u ||
            object_event_reset(&manual_wait_event) != 0 ||
            manual_wait_event.signaled != 0u ||
            event_waiter_retry(&manual_waiter, &manual_wait_event) != 0 ||
            manual_wait_event.waiter_count != 0u ||
            manual_waiter.state != PROS_THREAD_READY ||
            !thread_is_queued(&manual_waiter) ||
            thread_remove_queued(&manual_waiter) != 0 ||
            object_release_owner(&manual_wait_event.object) != 0)
            return -54;
    }

    {
        static struct pros_event_object revoked_wait_event;
        static struct pros_thread revoked_waiter;
        revoked_waiter = (struct pros_thread){0};
        revoked_waiter.owner_kind = PROS_THREAD_OWNER_KERNEL;
        revoked_waiter.state = PROS_THREAD_BLOCKED;
        if (object_event_init(&revoked_wait_event, 1, 0) != 0 ||
            object_event_selftest_register_waiter(&revoked_wait_event,
                                                   &revoked_waiter) != 0 ||
            object_revoke_all(&revoked_wait_event.object) != 0 ||
            revoked_wait_event.waiter_count != 0u ||
            revoked_waiter.state != PROS_THREAD_READY ||
            !thread_is_queued(&revoked_waiter) ||
            thread_remove_queued(&revoked_waiter) != 0 ||
            object_release_owner(&revoked_wait_event.object) != 0)
            return -55;
    }


    /*
     * Bounded EVENT queue hardening: duplicate registration and capacity
     * exhaustion must not leak the strong reference acquired for a waiter.
     */
    {
        static struct pros_event_object capacity_event;
        static struct pros_thread capacity_waiters[PROS_EVENT_WAITERS_MAX + 1u];
        for (uint32_t i = 0u; i < PROS_EVENT_WAITERS_MAX + 1u; ++i) {
            capacity_waiters[i] = (struct pros_thread){0};
            capacity_waiters[i].owner_kind = PROS_THREAD_OWNER_KERNEL;
            capacity_waiters[i].state = PROS_THREAD_BLOCKED;
        }
        if (object_event_init(&capacity_event, 1, 0) != 0 ||
            object_event_selftest_register_waiter(&capacity_event,
                                                    &capacity_waiters[0]) != 0 ||
            capacity_event.waiter_count != 1u ||
            capacity_event.object.refcount != 2u)
            return -56;

        /* Re-registering the same thread is rejected without retaining a ref. */
        if (object_event_selftest_register_waiter(&capacity_event,
                                                   &capacity_waiters[0]) == 0 ||
            capacity_event.waiter_count != 1u ||
            capacity_event.object.refcount != 2u ||
            capacity_event.waiters[0] != pros_wait_registration_find_link(&capacity_waiters[0].wait_registration, PROS_THREAD_WAIT_EVENT, &capacity_event))
            return -57;

        for (uint32_t i = 1u; i < PROS_EVENT_WAITERS_MAX; ++i) {
            if (object_event_selftest_register_waiter(
                    &capacity_event, &capacity_waiters[i]) != 0)
                return -58;
        }
        if (capacity_event.waiter_count != PROS_EVENT_WAITERS_MAX ||
            capacity_event.object.refcount != PROS_EVENT_WAITERS_MAX + 1u ||
            object_event_selftest_register_waiter(
                &capacity_event,
                &capacity_waiters[PROS_EVENT_WAITERS_MAX]) == 0 ||
            capacity_event.waiter_count != PROS_EVENT_WAITERS_MAX ||
            capacity_event.object.refcount != PROS_EVENT_WAITERS_MAX + 1u)
            return -59;

        for (uint32_t i = 0u; i < PROS_EVENT_WAITERS_MAX; ++i) {
            if (event_waiter_cancel(&capacity_waiters[i],
                                    &capacity_event) != 0 ||
                capacity_event.waiter_count !=
                    PROS_EVENT_WAITERS_MAX - i - 1u ||
                capacity_event.object.refcount !=
                    PROS_EVENT_WAITERS_MAX - i)
                return -60;
            capacity_waiters[i].state = PROS_THREAD_DEAD;
        }
        if (object_release_owner(&capacity_event.object) != 0 ||
            capacity_event.object.refcount != 0u ||
            capacity_event.object.type != PROS_OBJECT_NONE)
            return -61;
    }

    /*
     * A failed registration detach must leave the waiter discoverable and
     * keep its strong EVENT reference. Corrupt the pin count to force the
     * unpin preflight to reject the detach, then restore it and cancel cleanly.
     */
    {
        static struct pros_event_object detach_guard_event;
        static struct pros_thread detach_guard_waiter;
        struct pros_object_finalize_event finalize = {0, 0, 0};
        detach_guard_waiter = (struct pros_thread){0};
        detach_guard_waiter.owner_kind = PROS_THREAD_OWNER_KERNEL;
        detach_guard_waiter.state = PROS_THREAD_BLOCKED;
        if (object_event_init(&detach_guard_event, 1, 0) != 0 ||
            object_event_selftest_register_waiter(&detach_guard_event,
                                                   &detach_guard_waiter) != 0)
            return -62;
        struct pros_wait_registration_link *saved_link =
            detach_guard_event.waiters[0];
        detach_guard_waiter.wait_registration_pins = 0u;
        uint64_t irq_flags = object_irq_save();
        int detach_rc = event_waiter_detach_locked(
            &detach_guard_event, 0u, &finalize);
        object_irq_restore(irq_flags);
        if (detach_rc == 0 || detach_guard_event.waiter_count != 1u ||
            detach_guard_event.waiters[0] != saved_link ||
            detach_guard_event.object.refcount != 2u ||
            finalize.object || finalize.callback || finalize.context)
            return -63;
        detach_guard_waiter.wait_registration_pins = 1u;
        if (event_waiter_cancel(&detach_guard_waiter,
                                &detach_guard_event) != 0 ||
            detach_guard_event.waiter_count != 0u ||
            detach_guard_event.object.refcount != 1u ||
            object_release_owner(&detach_guard_event.object) != 0)
            return -64;
        detach_guard_waiter.state = PROS_THREAD_DEAD;
    }

    /*
     * A signal observed while a coordinated registration is still ARMING
     * must remain available for the arming recheck. In particular, an
     * auto-reset EVENT must not consume the signal when coordinator_claim()
     * deliberately declines an early notification.
     */
    {
        static struct pros_event_object arming_event;
        static struct pros_thread arming_waiter;
        arming_waiter = (struct pros_thread){0};
        arming_waiter.owner_kind = PROS_THREAD_OWNER_KERNEL;
        arming_waiter.state = PROS_THREAD_RUNNING;
        /*
         * Unlike the legacy synthetic wait fixtures above, a coordinated
         * registration validates the complete canonical registration and
         * completion records. Initialize both explicitly as thread_init()
         * would before starting a real wait generation.
         */
        pros_wait_registration_init_empty(&arming_waiter.wait_registration);
        if (pros_wait_completion_init(&arming_waiter.wait_completion, 1u) != 0 ||
            object_event_init(&arming_event, 0, 0) != 0)
            return -65;
        if (thread_wait_registration_begin_coordinated(
                &arming_waiter, 1u) != 0)
            return -68;

        struct pros_wait_owner_release release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        uint64_t flags = object_irq_save();
        int publish_rc = thread_wait_registration_publish_link_with_ops(
            &arming_waiter, PROS_THREAD_WAIT_EVENT, &arming_event,
            &event_coordinated_wait_ops, &release);
        object_irq_restore(flags);
        if (publish_rc != 0) {
            if (release.state == PROS_WAIT_OWNER_RELEASE_PENDING)
                (void)thread_wait_owner_release_dispatch(&release);
            if (arming_waiter.wait_registration.link_count != 0u)
                (void)thread_wait_registration_abort_and_drain_coordinated(
                    &arming_waiter);
            else
                (void)thread_wait_registration_abort_coordinated(
                    &arming_waiter);
            return -66;
        }

        struct pros_wait_registration_link *link =
            pros_wait_registration_find_link(
                &arming_waiter.wait_registration,
                PROS_THREAD_WAIT_EVENT, &arming_event);
        flags = object_irq_save();
        arming_event.signaled = 1u;
        int recheck_rc = event_coordinated_recheck_locked(link);
        int signal_preserved = arming_event.signaled == 1u;
        object_irq_restore(flags);

        /*
         * Once the complete link set is armed, the same persistent signal
         * must win and be consumed exactly once by this auto-reset waiter.
         */
        int arm_rc = pros_wait_coordinator_arm(
            &arming_waiter.wait_registration.coordinator,
            arming_waiter.wait_generation);
        flags = object_irq_save();
        int armed_recheck_rc = arm_rc == 0 ?
            event_coordinated_recheck_locked(link) : -1;
        int signal_consumed = arming_event.signaled == 0u;
        object_irq_restore(flags);
        int drain_rc = armed_recheck_rc == 1 ?
            thread_wait_registration_drain_coordinated(&arming_waiter) : -1;
        if (recheck_rc != 0 || !signal_preserved || arm_rc != 0 ||
            armed_recheck_rc != 1 || !signal_consumed || drain_rc != 0 ||
            arming_event.waiter_count != 0u ||
            arming_event.object.refcount != 1u ||
            arming_event.signaled != 0u ||
            object_release_owner(&arming_event.object) != 0)
            return -67;
        arming_waiter.state = PROS_THREAD_DEAD;
    }

    /*
     * Repeat the mixed legacy/coordinated auto-reset cancellation handoff
     * with deterministic pseudo-random generation values. This stresses
     * registration reuse, stale-generation rejection, queue detach, and
     * reference accounting across many consecutive mixed-owner cycles.
     */
    for (uint32_t mixed_iteration = 0u; mixed_iteration < 64u;
         ++mixed_iteration) {
        static uint32_t mixed_prng = 0x6D697865u;
        mixed_prng ^= mixed_prng << 13;
        mixed_prng ^= mixed_prng >> 17;
        mixed_prng ^= mixed_prng << 5;
        static struct pros_event_object mixed_event;
        static struct pros_thread mixed_coordinated_waiter;
        static struct pros_thread mixed_legacy_waiter;
        mixed_coordinated_waiter = (struct pros_thread){0};
        mixed_legacy_waiter = (struct pros_thread){0};
        mixed_coordinated_waiter.owner_kind = PROS_THREAD_OWNER_KERNEL;
        mixed_coordinated_waiter.state = PROS_THREAD_RUNNING;
        mixed_legacy_waiter.owner_kind = PROS_THREAD_OWNER_KERNEL;
        mixed_legacy_waiter.state = PROS_THREAD_BLOCKED;
        pros_wait_registration_init_empty(
            &mixed_coordinated_waiter.wait_registration);
        mixed_coordinated_waiter.wait_generation =
            1u + (mixed_prng & 0xFFFFu);

        if (pros_wait_completion_init(
                &mixed_coordinated_waiter.wait_completion, 1u) != 0 ||
            object_event_init(&mixed_event, 0, 0) != 0 ||
            thread_wait_registration_begin_coordinated(
                &mixed_coordinated_waiter, 1u) != 0)
            return -69;

        struct pros_wait_owner_release mixed_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        uint64_t mixed_flags = object_irq_save();
        int mixed_publish_rc = thread_wait_registration_publish_link_with_ops(
            &mixed_coordinated_waiter, PROS_THREAD_WAIT_EVENT, &mixed_event,
            &event_coordinated_wait_ops, &mixed_release);
        object_irq_restore(mixed_flags);
        if (mixed_publish_rc != 0) {
            if (mixed_release.state == PROS_WAIT_OWNER_RELEASE_PENDING)
                (void)thread_wait_owner_release_dispatch(&mixed_release);
            if (mixed_coordinated_waiter.wait_registration.link_count != 0u)
                (void)thread_wait_registration_abort_and_drain_coordinated(
                    &mixed_coordinated_waiter);
            else
                (void)thread_wait_registration_abort_coordinated(
                    &mixed_coordinated_waiter);
            return -70;
        }

        if (pros_wait_coordinator_arm(
                &mixed_coordinated_waiter.wait_registration.coordinator,
                mixed_coordinated_waiter.wait_generation) != 0 ||
            object_event_selftest_register_waiter(
                &mixed_event, &mixed_legacy_waiter) != 0)
            return -71;

        mixed_flags = object_irq_save();
        if (!object_event_valid_locked(&mixed_event) ||
            mixed_event.waiter_count != 2u ||
            mixed_event.waiters[0] != pros_wait_registration_find_link(
                &mixed_coordinated_waiter.wait_registration,
                PROS_THREAD_WAIT_EVENT, &mixed_event) ||
            mixed_event.waiters[1] != pros_wait_registration_find_link(
                &mixed_legacy_waiter.wait_registration,
                PROS_THREAD_WAIT_EVENT, &mixed_event)) {
            object_irq_restore(mixed_flags);
            return -72;
        }
        mixed_event.wake_pending[0] = 1u;
        mixed_event.signaled = 0u;
        object_irq_restore(mixed_flags);

        if (pros_wait_coordinator_claim(
                &mixed_coordinated_waiter.wait_registration.coordinator,
                mixed_coordinated_waiter.wait_generation,
                PROS_WAIT_OUTCOME_CANCELLED, PROS_WAIT_WINNER_NONE) != 1 ||
            thread_wait_registration_drain_coordinated(
                &mixed_coordinated_waiter) != 0 ||
            mixed_event.waiter_count != 0u ||
            mixed_event.waiters[0] != 0 ||
            mixed_event.wake_pending[0] != 0u ||
            mixed_event.reserved[0] != 0u ||
            mixed_event.signaled != 0u ||
            mixed_event.object.refcount != 1u ||
            mixed_legacy_waiter.state != PROS_THREAD_READY ||
            !thread_is_queued(&mixed_legacy_waiter) ||
            !pros_wait_registration_idle(
                &mixed_coordinated_waiter.wait_registration) ||
            mixed_coordinated_waiter.wait_registration_pins != 0u ||
            thread_remove_queued(&mixed_legacy_waiter) != 0 ||
            object_release_owner(&mixed_event.object) != 0)
            return -73;

        mixed_coordinated_waiter.state = PROS_THREAD_DEAD;
        mixed_legacy_waiter.state = PROS_THREAD_DEAD;
    }

    return 0;
}
