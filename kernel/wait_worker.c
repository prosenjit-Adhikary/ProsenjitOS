#include "wait_worker.h"

#include "thread.h"
#include "object.h"
#include "wait_completion.h"
#include "timer.h"

#define PROS_WAIT_WORKER_TID 0xD0F3u
#define PROS_WAIT_WORKER_RETRY_LIMIT 64u

enum {
    WAIT_WORKER_UNINITIALIZED = 0u,
    WAIT_WORKER_STARTED = 1u,
    WAIT_WORKER_FAILED = 2u,
};

static struct pros_wait_deferred_queue wait_worker_queue;
static struct pros_wait_worker_gate wait_worker_gate;
static struct pros_thread wait_worker_thread;
static struct pros_wait_deferred_token wait_worker_pending_token;
static volatile uint32_t wait_worker_lifecycle;
static volatile uint32_t wait_worker_pending_valid;
static volatile uint32_t wait_worker_stopped;

static uint64_t wait_worker_irq_save(void)
{
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static void wait_worker_irq_restore(uint64_t flags)
{
    __asm__ volatile ("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
}

/* Caller has local IRQs disabled. Contention is retried by the worker. */
static int wait_worker_queue_empty(void)
{
    if (!pros_wait_deferred_queue_try_lock(&wait_worker_queue))
        return -1;
    if (!pros_wait_deferred_queue_consistent_locked(&wait_worker_queue)) {
        pros_wait_deferred_queue_unlock(&wait_worker_queue);
        return -1;
    }
    int empty = wait_worker_queue.count == 0u &&
                 wait_worker_queue.reserved_count == 0u;
    pros_wait_deferred_queue_unlock(&wait_worker_queue);
    return empty;
}

static void wait_worker_quarantine(void)
{
    __atomic_store_n(&wait_worker_lifecycle, WAIT_WORKER_FAILED,
                     __ATOMIC_RELEASE);
    (void)pros_wait_worker_gate_fail(&wait_worker_gate);
    /* Keep any in-flight token pinned: corrupted ownership is never reaped. */
    if (thread_current() == &wait_worker_thread)
        wait_worker_thread.state = PROS_THREAD_BLOCKED;
    for (;;)
        __asm__ volatile ("sti; hlt" ::: "memory");
}

static int wait_worker_load_pending(void)
{
    if (__atomic_load_n(&wait_worker_pending_valid, __ATOMIC_ACQUIRE))
        return 1;

    struct pros_wait_deferred_token token = {0, 0u, 0};
    uint64_t flags = wait_worker_irq_save();
    int rc = pros_wait_deferred_queue_pop(&wait_worker_queue, &token);
    wait_worker_irq_restore(flags);
    if (rc == 1) {
        wait_worker_pending_token = token;
        __atomic_store_n(&wait_worker_pending_valid, 1u, __ATOMIC_RELEASE);
        return 1;
    }
    return rc;
}

#define PROS_WAIT_DEADLINE_CAPACITY PROS_WAIT_DEFERRED_QUEUE_CAPACITY

struct wait_deadline_queue {
    volatile uint8_t lock;
    uint32_t count;
    struct pros_wait_registration_link *links[
        PROS_WAIT_DEADLINE_CAPACITY];
};

static struct wait_deadline_queue wait_deadline_queue;
static volatile uint32_t wait_deadline_count;
static const struct pros_wait_owner_ops wait_deadline_owner_ops;

static int wait_deadline_lock_owner(void *owner, uint64_t *lock_token)
{
    if (owner != &wait_deadline_queue || !lock_token)
        return -1;
    uint64_t flags = wait_worker_irq_save();
    while (__atomic_test_and_set(&wait_deadline_queue.lock,
                                 __ATOMIC_ACQUIRE))
        __asm__ volatile ("pause");
    *lock_token = flags;
    return 0;
}

static void wait_deadline_unlock_owner(void *owner, uint64_t lock_token)
{
    if (owner != &wait_deadline_queue)
        return;
    __atomic_clear(&wait_deadline_queue.lock, __ATOMIC_RELEASE);
    wait_worker_irq_restore(lock_token);
}

/* Caller holds the deadline queue lock. */
static int wait_deadline_queue_consistent_locked(void)
{
    if (wait_deadline_queue.count > PROS_WAIT_DEADLINE_CAPACITY ||
        __atomic_load_n(&wait_deadline_count, __ATOMIC_ACQUIRE) !=
            wait_deadline_queue.count)
        return 0;
    for (uint32_t i = 0u; i < wait_deadline_queue.count; ++i) {
        if (!wait_deadline_queue.links[i])
            return 0;
        for (uint32_t j = i + 1u; j < wait_deadline_queue.count; ++j)
            if (wait_deadline_queue.links[i] ==
                wait_deadline_queue.links[j])
                return 0;
    }
    for (uint32_t i = wait_deadline_queue.count;
         i < PROS_WAIT_DEADLINE_CAPACITY; ++i)
        if (wait_deadline_queue.links[i])
            return 0;
    return 1;
}

static int wait_deadline_retain_owner(void *owner)
{
    return owner == &wait_deadline_queue ? 0 : -1;
}

static int wait_deadline_release_owner(void *owner)
{
    return owner == &wait_deadline_queue ? 0 : -1;
}

/* Caller holds the deadline queue lock. */
static int wait_deadline_validate_locked(
    const struct pros_wait_registration_link *link)
{
    struct pros_thread *thread =
        (link && link->registration) ? link->registration->thread : 0;
    uint32_t matches = 0u;
    if (!wait_deadline_queue_consistent_locked() ||
        !link || !thread || link->owner != &wait_deadline_queue ||
        link->ops != &wait_deadline_owner_ops ||
        link->kind != PROS_THREAD_WAIT_TIMEOUT ||
        !link->registration->coordinator_bound ||
        !pros_wait_registration_link_valid(link, thread, link->generation,
            PROS_THREAD_WAIT_TIMEOUT, &wait_deadline_queue) ||
        thread->wait_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_channel || thread->wait_ops ||
        thread->wait_deadline_active != 1u ||
        (thread->state != PROS_THREAD_RUNNING &&
         thread->state != PROS_THREAD_BLOCKED) ||
        wait_deadline_queue.count > PROS_WAIT_DEADLINE_CAPACITY)
        return -1;
    for (uint32_t i = 0u; i < wait_deadline_queue.count; ++i)
        if (wait_deadline_queue.links[i] == link)
            ++matches;
    return matches == 1u ? 0 : -1;
}

static int wait_deadline_publish_locked(
    struct pros_wait_registration_link *link)
{
    if (!link || !link->registration ||
        !link->registration->thread ||
        link->owner != &wait_deadline_queue ||
        link->kind != PROS_THREAD_WAIT_TIMEOUT ||
        !link->linked ||
        !wait_deadline_queue_consistent_locked() ||
        wait_deadline_queue.count >= PROS_WAIT_DEADLINE_CAPACITY ||
        link->registration->thread->wait_deadline_active != 1u)
        return -1;
    for (uint32_t i = 0u; i < wait_deadline_queue.count; ++i)
        if (wait_deadline_queue.links[i] == link)
            return -1;
    wait_deadline_queue.links[wait_deadline_queue.count++] = link;
    __atomic_add_fetch(&wait_deadline_count, 1u, __ATOMIC_RELEASE);
    return 0;
}

static int wait_deadline_claim_locked(
    struct pros_wait_registration_link *link, uint32_t outcome)
{
    if (outcome != PROS_WAIT_OUTCOME_TIMED_OUT ||
        wait_deadline_validate_locked(link) != 0)
        return -1;
    return pros_wait_coordinator_claim(
        &link->registration->coordinator, link->generation,
        PROS_WAIT_OUTCOME_TIMED_OUT, PROS_WAIT_WINNER_NONE);
}

static int wait_deadline_recheck_locked(
    struct pros_wait_registration_link *link)
{
    if (wait_deadline_validate_locked(link) != 0)
        return -1;
    struct pros_thread *thread = link->registration->thread;
    if (thread->wait_deadline_tick > timer_ticks())
        return 0;
    int rc = wait_deadline_claim_locked(link, PROS_WAIT_OUTCOME_TIMED_OUT);
    if (rc == 1)
        return 1;
    uint32_t state = PROS_WAIT_COORDINATOR_EMPTY;
    if (pros_wait_coordinator_read(&link->registration->coordinator,
            link->generation, &state, 0, 0) == 0 &&
        (state == PROS_WAIT_COORDINATOR_COMPLETED ||
         state == PROS_WAIT_COORDINATOR_DRAINING ||
         state == PROS_WAIT_COORDINATOR_RETIRED))
        return 1;
    return rc < 0 ? -1 : 0;
}

static int wait_deadline_retry(struct pros_wait_registration_link *link)
{
    return wait_deadline_validate_locked(link);
}

static int wait_deadline_preflight_cancel(
    struct pros_wait_registration_link *link)
{
    return wait_deadline_validate_locked(link);
}

/* Caller holds the deadline queue lock. */
static int wait_deadline_detach_locked(
    struct pros_wait_registration_link *link)
{
    struct pros_thread *thread =
        (link && link->registration) ? link->registration->thread : 0;
    if (wait_deadline_validate_locked(link) != 0 || !thread)
        return -1;
    uint32_t index = wait_deadline_queue.count;
    for (uint32_t i = 0u; i < wait_deadline_queue.count; ++i) {
        if (wait_deadline_queue.links[i] == link) {
            index = i;
            break;
        }
    }
    if (index == wait_deadline_queue.count)
        return -1;
    for (uint32_t i = index + 1u; i < wait_deadline_queue.count; ++i)
        wait_deadline_queue.links[i - 1u] = wait_deadline_queue.links[i];
    --wait_deadline_queue.count;
    wait_deadline_queue.links[wait_deadline_queue.count] = 0;
    __atomic_sub_fetch(&wait_deadline_count, 1u, __ATOMIC_RELEASE);
    if (!wait_deadline_queue_consistent_locked())
        return -1;
    thread->wait_deadline_active = 0u;
    thread->wait_deadline_tick = 0u;
    return 0;
}

static int wait_deadline_cancel_locked(
    struct pros_wait_registration_link *link)
{
    return wait_deadline_detach_locked(link);
}

static const struct pros_wait_owner_ops wait_deadline_owner_ops = {
    .kind = PROS_THREAD_WAIT_TIMEOUT,
    .retain_owner = wait_deadline_retain_owner,
    .release_owner = wait_deadline_release_owner,
    .publish_locked = wait_deadline_publish_locked,
    .validate_locked = wait_deadline_validate_locked,
    .claim_locked = wait_deadline_claim_locked,
    .recheck_locked = wait_deadline_recheck_locked,
    .retry = wait_deadline_retry,
    .preflight_cancel = wait_deadline_preflight_cancel,
    .detach_locked = wait_deadline_detach_locked,
    .cancel_locked = wait_deadline_cancel_locked,
    .lock_owner = wait_deadline_lock_owner,
    .unlock_owner = wait_deadline_unlock_owner,
};

int thread_wait_worker_deadline_publish(struct pros_thread *thread,
                                        uint64_t deadline_tick)
{
    struct pros_wait_owner_release release = {
        0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
    };
    uint64_t lock_token = 0u;
    if (!thread || deadline_tick == UINT64_MAX ||
        !thread_wait_worker_is_ready() ||
        thread->state != PROS_THREAD_RUNNING ||
        !thread->wait_registration.coordinator_bound ||
        thread->wait_registration.state != PROS_WAIT_REGISTRATION_ACTIVE ||
        thread->wait_deadline_active != 0u ||
        thread->wait_deadline_tick != 0u ||
        wait_deadline_lock_owner(&wait_deadline_queue, &lock_token) != 0)
        return -1;

    thread->wait_deadline_tick = deadline_tick;
    thread->wait_deadline_active = 1u;
    int rc = thread_wait_registration_publish_link_with_ops(
        thread, PROS_THREAD_WAIT_TIMEOUT, &wait_deadline_queue,
        &wait_deadline_owner_ops, &release);
    if (rc != 0 &&
        !pros_wait_registration_find_link(&thread->wait_registration,
            PROS_THREAD_WAIT_TIMEOUT, &wait_deadline_queue)) {
        thread->wait_deadline_tick = 0u;
        thread->wait_deadline_active = 0u;
    }
    wait_deadline_unlock_owner(&wait_deadline_queue, lock_token);
    if (release.state == PROS_WAIT_OWNER_RELEASE_PENDING &&
        thread_wait_owner_release_dispatch(&release) != 0)
        return -1;
    return rc;
}

/*
 * The worker owns timeout completion just like signal completion. Reserve
 * deferred capacity and retain the thread before claiming TIMED_OUT; a full
 * queue leaves the coordinator PENDING and the deadline linked for retry.
 */
static int wait_worker_cancel_reservation_retry(
    struct pros_wait_deferred_reservation *reservation)
{
    int rc;
    do {
        rc = thread_wait_worker_cancel_reservation(reservation);
        if (rc == -4)
            __asm__ volatile ("pause");
    } while (rc == -4);
    return rc;
}

static int wait_worker_expire_due_deadline(void)
{
    if (__atomic_load_n(&wait_deadline_count, __ATOMIC_ACQUIRE) == 0u)
        return 0;
    struct pros_wait_deferred_reservation reservation = {0, 0u};
    uint64_t lock_token = 0u;
    struct pros_thread *thread = 0;
    uint64_t generation = 0u;
    int retained = 0;
    int claim_rc = 0;
    int reserve_rc = thread_wait_worker_reserve(&reservation);
    if (reserve_rc != 0)
        return 0;
    if (wait_deadline_lock_owner(&wait_deadline_queue, &lock_token) != 0) {
        (void)wait_worker_cancel_reservation_retry(&reservation);
        return -1;
    }

    if (!wait_deadline_queue_consistent_locked()) {
        wait_deadline_unlock_owner(&wait_deadline_queue, lock_token);
        (void)wait_worker_cancel_reservation_retry(&reservation);
        return -1;
    }
    uint64_t now = timer_ticks();
    for (uint32_t i = 0u; i < wait_deadline_queue.count; ++i) {
        struct pros_wait_registration_link *link =
            wait_deadline_queue.links[i];
        if (wait_deadline_validate_locked(link) != 0) {
            wait_deadline_unlock_owner(&wait_deadline_queue, lock_token);
            (void)wait_worker_cancel_reservation_retry(&reservation);
            return -1;
        }
        thread = link->registration->thread;
        if (thread->wait_deadline_tick > now)
            continue;
        uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
        if (pros_wait_coordinator_read(&link->registration->coordinator,
                link->generation, &coordinator_state, 0, 0) != 0) {
            wait_deadline_unlock_owner(&wait_deadline_queue, lock_token);
            (void)wait_worker_cancel_reservation_retry(&reservation);
            return -1;
        }
        if (coordinator_state != PROS_WAIT_COORDINATOR_PENDING)
            continue;
        generation = link->generation;
        if (thread_wait_deferred_retain(thread) != 0) {
            wait_deadline_unlock_owner(&wait_deadline_queue, lock_token);
            (void)wait_worker_cancel_reservation_retry(&reservation);
            return -1;
        }
        retained = 1;
        claim_rc = wait_deadline_claim_locked(
            link, PROS_WAIT_OUTCOME_TIMED_OUT);
        break;
    }
    wait_deadline_unlock_owner(&wait_deadline_queue, lock_token);

    if (!thread || !generation || claim_rc == 0) {
        if (retained)
            thread_wait_deferred_release(thread);
        int cancel_rc = wait_worker_cancel_reservation_retry(&reservation);
        return cancel_rc == 0 ? 0 : -1;
    }
    if (claim_rc != 1) {
        if (retained)
            thread_wait_deferred_release(thread);
        (void)wait_worker_cancel_reservation_retry(&reservation);
        return -1;
    }

    for (;;) {
        int commit_rc = thread_wait_worker_commit_pre_retained(
            &reservation, thread, generation);
        if (commit_rc == -4) {
            __asm__ volatile ("pause");
            continue;
        }
        if (commit_rc == 0 || commit_rc == 1)
            return 1;
        if (commit_rc == -2)
            return -1; /* The queue owns the pin; quarantine the failed gate. */
        int cancel_rc = wait_worker_cancel_reservation_retry(&reservation);
        if (cancel_rc == 0)
            thread_wait_deferred_release(thread);
        return -1;
    }
}

/*
 * A token remains in the worker's private pending slot until the complete
 * detach-before-READY transaction succeeds. Transient detach/enqueue failures
 * are retried without dropping the strong thread reference.
 */
static int wait_worker_consume_pending(void)
{
    struct pros_wait_deferred_token *token = &wait_worker_pending_token;
    struct pros_thread *thread = (struct pros_thread *)token->thread;
    if (!thread || token->generation == 0u || !token->release)
        return -1;

    if (thread->wait_generation != token->generation) {
        if (pros_wait_deferred_token_release(token) != 0)
            return -1;
        __atomic_store_n(&wait_worker_pending_valid, 0u, __ATOMIC_RELEASE);
        return 0;
    }

    uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
    if (!thread->wait_registration.coordinator_bound ||
        thread->wait_registration.generation != token->generation ||
        pros_wait_coordinator_read(&thread->wait_registration.coordinator,
            token->generation, &coordinator_state, 0, 0) != 0)
        return -1;

    if (coordinator_state == PROS_WAIT_COORDINATOR_RETIRED &&
        pros_wait_registration_idle(&thread->wait_registration)) {
        if (thread->state == PROS_THREAD_DEAD) {
            /* Process teardown may retire a cancelled wait without publishing
             * a resumable syscall completion record. The DEAD commit wins. */
            if (pros_wait_deferred_token_release(token) != 0)
                return -1;
            __atomic_store_n(&wait_worker_pending_valid, 0u,
                             __ATOMIC_RELEASE);
            return 0;
        }
        if (thread->state == PROS_THREAD_READY ||
            thread->state == PROS_THREAD_RUNNING) {
            uint32_t coordinator_outcome = PROS_WAIT_OUTCOME_NONE;
            uint32_t coordinator_winner = PROS_WAIT_WINNER_NONE;
            uint32_t completion_outcome = PROS_WAIT_OUTCOME_NONE;
            uint32_t completion_winner = PROS_WAIT_WINNER_NONE;
            int completion_read = pros_wait_completion_read(
                &thread->wait_completion, &completion_outcome,
                &completion_winner);
            if (pros_wait_coordinator_read(
                    &thread->wait_registration.coordinator,
                    token->generation, 0, &coordinator_outcome,
                    &coordinator_winner) != 0 ||
                completion_read != 1 ||
                completion_outcome != coordinator_outcome ||
                completion_winner != coordinator_winner ||
                (thread->state == PROS_THREAD_READY &&
                 !thread_is_queued(thread)))
                return -1;
            if (pros_wait_deferred_token_release(token) != 0)
                return -1;
            __atomic_store_n(&wait_worker_pending_valid, 0u,
                             __ATOMIC_RELEASE);
            return 0;
        }
    }

    if (thread->state != PROS_THREAD_BLOCKED &&
        thread->state != PROS_THREAD_RUNNING)
        return -1;
    if (coordinator_state != PROS_WAIT_COORDINATOR_COMPLETED &&
        coordinator_state != PROS_WAIT_COORDINATOR_DRAINING &&
        coordinator_state != PROS_WAIT_COORDINATOR_RETIRED)
        return -1;

    for (uint32_t attempt = 0u;
         attempt < PROS_WAIT_WORKER_RETRY_LIMIT; ++attempt) {
        int rc = thread_wait_registration_complete_coordinated(thread);
        if (rc == 0 || rc == 1) {
            if (pros_wait_deferred_token_release(token) != 0)
                return -1;
            __atomic_store_n(&wait_worker_pending_valid, 0u,
                             __ATOMIC_RELEASE);
            return 0;
        }
        __asm__ volatile ("pause");
    }

    return -1;
}

static void wait_worker_entry(void)
{
    if (thread_current() != &wait_worker_thread ||
        thread_state(&wait_worker_thread) != PROS_THREAD_RUNNING ||
        thread_scheduler_enable_preemption() != 0)
        wait_worker_quarantine();

    for (;;) {
        uint64_t observed = pros_wait_worker_gate_observe(&wait_worker_gate);
        int made_progress = 0;
        int timeout_progress = wait_worker_expire_due_deadline();
        if (timeout_progress < 0)
            wait_worker_quarantine();
        if (timeout_progress > 0)
            made_progress = 1;

        for (;;) {
            int loaded = wait_worker_load_pending();
            if (loaded == 0)
                break;
            if (loaded == -2) {
                __asm__ volatile ("pause");
                continue;
            }
            if (loaded < 0)
                wait_worker_quarantine();
            if (wait_worker_consume_pending() != 0)
                wait_worker_quarantine();
            made_progress = 1;
        }

        int owner_retry = object_wait_retry_pending_notifications();
        if (owner_retry < 0)
            wait_worker_quarantine();
        if (owner_retry > 0)
            made_progress = 1;

        /*
         * Yield before preparing the park handshake. Otherwise the empty
         * queue path reaches STI;HLT and continues on the next IRQ, bypassing
         * the cooperative yield that must resume kernel continuations.
         */
        if (made_progress) {
            (void)thread_schedule_preempt();
            continue;
        }

        uint64_t flags = wait_worker_irq_save();
        int empty = wait_worker_queue_empty();
        uint32_t gate_state =
            __atomic_load_n(&wait_worker_gate.state, __ATOMIC_ACQUIRE);

        if (empty < 0) {
            wait_worker_irq_restore(flags);
            __asm__ volatile ("pause");
            continue;
        }

        if (empty && gate_state == PROS_WAIT_WORKER_GATE_STOPPING &&
            __atomic_load_n(&wait_deadline_count, __ATOMIC_ACQUIRE) == 0u &&
            object_wait_pending_notifications() == 0u) {
            __atomic_store_n(&wait_worker_stopped, 1u, __ATOMIC_RELEASE);
            wait_worker_thread.state = PROS_THREAD_BLOCKED;
            wait_worker_irq_restore(flags);
            /* The next timer IRQ switches away; this thread is now reapable. */
            for (;;)
                __asm__ volatile ("sti; hlt" ::: "memory");
        }

        if (empty) {
            int park_rc = pros_wait_worker_gate_prepare_park(
                &wait_worker_gate, observed);
            if (park_rc == 0) {
                /* Keep STI and HLT adjacent to close the lost-wakeup window. */
                __asm__ volatile ("sti; hlt" ::: "memory");
                int resume_rc =
                    pros_wait_worker_gate_resume(&wait_worker_gate);
                wait_worker_irq_restore(flags);
                if (resume_rc < 0)
                    wait_worker_quarantine();
                continue;
            }
        }

        wait_worker_irq_restore(flags);
        __asm__ volatile ("pause");
    }
}

int thread_wait_worker_is_started(void)
{
    return __atomic_load_n(&wait_worker_lifecycle, __ATOMIC_ACQUIRE) !=
           WAIT_WORKER_UNINITIALIZED;
}

uint32_t thread_wait_worker_debug_state(void)
{
    return (uint32_t)thread_state(&wait_worker_thread);
}

uint32_t thread_wait_worker_debug_pending(void)
{
    return __atomic_load_n(&wait_worker_queue.count, __ATOMIC_ACQUIRE);
}

uint32_t thread_wait_worker_debug_reserved(void)
{
    return __atomic_load_n(&wait_worker_queue.reserved_count, __ATOMIC_ACQUIRE);
}

uint32_t thread_wait_worker_debug_lock(void)
{
    return __atomic_load_n(&wait_worker_queue.lock, __ATOMIC_ACQUIRE);
}

int thread_wait_worker_kick(void)
{
    uint64_t flags = wait_worker_irq_save();
    if (__atomic_load_n(&wait_worker_lifecycle, __ATOMIC_ACQUIRE) != WAIT_WORKER_STARTED ||
        __atomic_load_n(&wait_worker_gate.state, __ATOMIC_ACQUIRE) != PROS_WAIT_WORKER_GATE_RUNNING) {
        wait_worker_irq_restore(flags);
        return -1;
    }
    int rc = pros_wait_worker_gate_signal(&wait_worker_gate);
    wait_worker_irq_restore(flags);
    return rc < 0 ? -1 : 0;
}

int thread_wait_worker_is_ready(void)
{
    return __atomic_load_n(&wait_worker_lifecycle, __ATOMIC_ACQUIRE) ==
               WAIT_WORKER_STARTED &&
           __atomic_load_n(&wait_worker_stopped, __ATOMIC_ACQUIRE) == 0u &&
           __atomic_load_n(&wait_worker_gate.state, __ATOMIC_ACQUIRE) ==
               PROS_WAIT_WORKER_GATE_RUNNING;
}

int thread_wait_worker_start(void)
{
    uint64_t flags = wait_worker_irq_save();
    if (__atomic_load_n(&wait_worker_lifecycle, __ATOMIC_ACQUIRE) !=
        WAIT_WORKER_UNINITIALIZED) {
        wait_worker_irq_restore(flags);
        return -1;
    }

    if (pros_wait_deferred_queue_init(&wait_worker_queue) != 0 ||
        pros_wait_worker_gate_init(&wait_worker_gate) != 0) {
        wait_worker_irq_restore(flags);
        return -1;
    }

    wait_worker_pending_token =
        (struct pros_wait_deferred_token){0, 0u, 0};
    __atomic_store_n(&wait_worker_pending_valid, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&wait_worker_stopped, 0u, __ATOMIC_RELEASE);

    if (thread_init_kernel(&wait_worker_thread, PROS_WAIT_WORKER_TID,
            (uint64_t)(uintptr_t)wait_worker_entry) != 0) {
        wait_worker_irq_restore(flags);
        return -1;
    }
    if (thread_set_state(&wait_worker_thread, PROS_THREAD_READY) != 0 ||
        thread_enqueue(&wait_worker_thread) != 0) {
        wait_worker_thread.state = PROS_THREAD_DEAD;
        (void)thread_reap_kernel(&wait_worker_thread);
        wait_worker_irq_restore(flags);
        return -1;
    }

    __atomic_store_n(&wait_worker_lifecycle, WAIT_WORKER_STARTED,
                     __ATOMIC_RELEASE);
    wait_worker_irq_restore(flags);
    return 0;
}

/*
 * Reserve completion-queue capacity before an owner claims a terminal wait
 * result. This lets EVENT/IPC producers guarantee that a claimed completion
 * can be handed to the worker after releasing the owner lock.
 *
 * Initialize the caller's reservation to {0, 0}. A successful reservation
 * owns capacity only; the caller must still acquire the thread's strong
 * reference while its owner lock protects the waiter pointer.
 */
int thread_wait_worker_reserve(struct pros_wait_deferred_reservation *reservation)
{
    if (!reservation || reservation->active || reservation->queue)
        return -1;

    uint64_t flags = wait_worker_irq_save();
    if (__atomic_load_n(&wait_worker_lifecycle, __ATOMIC_ACQUIRE) !=
            WAIT_WORKER_STARTED ||
        __atomic_load_n(&wait_worker_gate.state, __ATOMIC_ACQUIRE) !=
            PROS_WAIT_WORKER_GATE_RUNNING) {
        wait_worker_irq_restore(flags);
        return -1;
    }
    int rc = pros_wait_deferred_queue_reserve(&wait_worker_queue,
                                               reservation);
    wait_worker_irq_restore(flags);
    return rc;
}

/* Cancellation is retryable on queue-lock contention (-4). */
int thread_wait_worker_cancel_reservation(
    struct pros_wait_deferred_reservation *reservation)
{
    if (!reservation)
        return -1;
    uint64_t flags = wait_worker_irq_save();
    int rc = pros_wait_deferred_queue_cancel_reservation(reservation);
    wait_worker_irq_restore(flags);
    return rc;
}

/*
 * Commit a previously reserved slot with a thread pin acquired under the
 * backend owner lock. Return 0 for queued, 1 for duplicate (pin released),
 * -4 for retryable queue contention, -1 for invalid/corrupt state (ownership
 * remains with caller), and -2 if the token was committed but the worker gate
 * failed. On -2 the queue owns the pin; callers must not release it.
 */
int thread_wait_worker_commit_pre_retained(
    struct pros_wait_deferred_reservation *reservation,
    struct pros_thread *thread, uint64_t generation)
{
    if (!reservation || !reservation->active || !reservation->queue ||
        !thread || generation == 0u)
        return -1;

    uint64_t flags = wait_worker_irq_save();
    if (__atomic_load_n(&wait_worker_lifecycle, __ATOMIC_ACQUIRE) !=
            WAIT_WORKER_STARTED ||
        __atomic_load_n(&wait_worker_gate.state, __ATOMIC_ACQUIRE) !=
            PROS_WAIT_WORKER_GATE_RUNNING) {
        wait_worker_irq_restore(flags);
        return -1;
    }

    int rc = pros_wait_deferred_queue_commit_pre_retained(
        reservation, thread, generation, thread_wait_deferred_release);
    if (rc == 0 || rc == 1) {
        int signal_rc = pros_wait_worker_gate_signal(&wait_worker_gate);
        if (signal_rc < 0) {
            (void)pros_wait_worker_gate_fail(&wait_worker_gate);
            __atomic_store_n(&wait_worker_lifecycle, WAIT_WORKER_FAILED,
                             __ATOMIC_RELEASE);
            rc = -2; /* queue owns the pin; worker is quarantined */
        }
    }
    wait_worker_irq_restore(flags);
    return rc;
}

int thread_wait_worker_submit_pre_retained(struct pros_thread *thread,
                                              uint64_t generation)
{
    /*
     * The producer must acquire this strong reference while its owner lock
     * still stabilizes the waiter pointer. This function consumes the pin on
     * every path and never calls object_retain under an owner lock.
     */
    if (!thread || generation == 0u) {
        if (thread)
            thread_wait_deferred_release(thread);
        return -1;
    }

    uint64_t flags = wait_worker_irq_save();
    if (__atomic_load_n(&wait_worker_lifecycle, __ATOMIC_ACQUIRE) !=
            WAIT_WORKER_STARTED ||
        __atomic_load_n(&wait_worker_gate.state, __ATOMIC_ACQUIRE) !=
            PROS_WAIT_WORKER_GATE_RUNNING) {
        wait_worker_irq_restore(flags);
        thread_wait_deferred_release(thread);
        return -1;
    }

    int rc = pros_wait_deferred_queue_push_pre_retained(
        &wait_worker_queue, thread, generation, thread_wait_deferred_release);
    if (rc == 0 || rc == 1) {
        int signal_rc = pros_wait_worker_gate_signal(&wait_worker_gate);
        if (signal_rc < 0) {
            (void)pros_wait_worker_gate_fail(&wait_worker_gate);
            __atomic_store_n(&wait_worker_lifecycle, WAIT_WORKER_FAILED,
                             __ATOMIC_RELEASE);
            rc = -1;
        } else {
            rc = 0; /* duplicate means an existing token already owns the work */
        }
    }
    wait_worker_irq_restore(flags);
    return rc;
}

int thread_wait_worker_preemption_allowed(const struct pros_thread *current)
{
    if (!current || current->owner_kind != PROS_THREAD_OWNER_PROCESS ||
        !current->process ||
        current->state != PROS_THREAD_RUNNING ||
        __atomic_load_n(&wait_worker_lifecycle, __ATOMIC_ACQUIRE) !=
            WAIT_WORKER_STARTED ||
        __atomic_load_n(&wait_worker_stopped, __ATOMIC_ACQUIRE))
        return 0;

    uint64_t flags = wait_worker_irq_save();
    int pending = object_wait_pending_notifications() != 0u ||
        __atomic_load_n(&wait_worker_pending_valid,
                                    __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&wait_deadline_count, __ATOMIC_ACQUIRE) != 0u;
    if (pros_wait_deferred_queue_try_lock(&wait_worker_queue)) {
        if (pros_wait_deferred_queue_consistent_locked(&wait_worker_queue))
            pending = pending || wait_worker_queue.count != 0u;
        pros_wait_deferred_queue_unlock(&wait_worker_queue);
    }
    int worker_ready = wait_worker_thread.state == PROS_THREAD_READY &&
                       thread_is_queued(&wait_worker_thread);
    uint32_t gate_state =
        __atomic_load_n(&wait_worker_gate.state, __ATOMIC_ACQUIRE);
    int allowed = worker_ready &&
        (pending || gate_state == PROS_WAIT_WORKER_GATE_STOPPING);
    wait_worker_irq_restore(flags);
    return allowed;
}

int thread_wait_worker_shutdown(void)
{
    uint64_t flags = wait_worker_irq_save();
    if (__atomic_load_n(&wait_worker_lifecycle, __ATOMIC_ACQUIRE) !=
        WAIT_WORKER_STARTED) {
        wait_worker_irq_restore(flags);
        return -1;
    }
    /*
     * Do not enter STOPPING while a producer owns a capacity reservation.
     * Such a producer may already have claimed a wait result and must still
     * be able to commit its token. The caller may retry shutdown after all
     * reservations have been committed or cancelled.
     */
    if (!pros_wait_deferred_queue_try_lock(&wait_worker_queue)) {
        wait_worker_irq_restore(flags);
        return -1;
    }
    int reservations_clear =
        pros_wait_deferred_queue_consistent_locked(&wait_worker_queue) &&
        wait_worker_queue.reserved_count == 0u;
    pros_wait_deferred_queue_unlock(&wait_worker_queue);
    if (!reservations_clear ||
        __atomic_load_n(&wait_deadline_count, __ATOMIC_ACQUIRE) != 0u ||
        object_wait_pending_notifications() != 0u) {
        wait_worker_irq_restore(flags);
        return -1;
    }
    int rc = pros_wait_worker_gate_stop(&wait_worker_gate);
    wait_worker_irq_restore(flags);
    return rc < 0 ? -1 : 0;
}

/*
 * Reclaim the stopped worker only after its BLOCKED state proves it has left
 * its owned stack and every accepted completion token has been consumed.
 */
int thread_wait_worker_reap(void)
{
    uint64_t flags = wait_worker_irq_save();
    if (__atomic_load_n(&wait_worker_stopped, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&wait_worker_pending_valid, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&wait_deadline_count, __ATOMIC_ACQUIRE) != 0u ||
        object_wait_pending_notifications() != 0u ||
        thread_current() == &wait_worker_thread ||
        wait_worker_thread.state != PROS_THREAD_BLOCKED ||
        thread_is_queued(&wait_worker_thread)) {
        wait_worker_irq_restore(flags);
        return -1;
    }

    int empty = wait_worker_queue_empty();
    if (empty != 1) {
        wait_worker_irq_restore(flags);
        return -1;
    }

    /*
     * The scheduler may have saved the worker's final HLT interrupt frame
     * after it entered BLOCKED. STOPPING is terminal and the worker is not
     * resumable, so retire that saved continuation before releasing its stack.
     */
    wait_worker_thread.state = PROS_THREAD_DEAD;
    wait_worker_thread.interrupt_frame = 0;
    wait_worker_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    wait_worker_thread.continuation_kind = PROS_THREAD_CONTINUATION_NONE;
    int rc = thread_reap_kernel(&wait_worker_thread);
    if (rc == 0)
        __atomic_store_n(&wait_worker_lifecycle, WAIT_WORKER_UNINITIALIZED,
                         __ATOMIC_RELEASE);
    wait_worker_irq_restore(flags);
    return rc;
}
