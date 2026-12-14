#include "wait_worker.h"

#include "thread.h"
#include "process.h"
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

static void wait_worker_debug_marker(char marker)
{
    const uint16_t status_port = 0x3FDu;
    const uint16_t data_port = 0x3F8u;
    const char prefix[3] = { '[', marker, ']' };
    for (uint32_t i = 0u; i < 3u; ++i) {
        uint8_t status;
        do {
            __asm__ volatile ("inb %1, %0"
                : "=a"(status) : "Nd"(status_port));
        } while ((status & 0x20u) == 0u);
        __asm__ volatile ("outb %0, %1"
            : : "a"((uint8_t)prefix[i]), "Nd"(data_port));
    }
}

static struct pros_wait_deferred_queue wait_worker_queue;
static struct pros_wait_worker_gate wait_worker_gate;
static struct pros_thread wait_worker_thread;
static struct pros_wait_deferred_token wait_worker_pending_token;
static volatile uint32_t wait_worker_lifecycle;
static volatile uint32_t wait_worker_pending_valid;
static volatile uint32_t wait_worker_stopped;

/*
 * A live worker is ready to accept work while running or parked. PARKING and
 * PARKED are normal idle states: the producer publishes the token first, then
 * gate_signal atomically cancels the park and makes the worker runnable.
 */
static int wait_worker_gate_accepts_work(void)
{
    uint32_t state = __atomic_load_n(&wait_worker_gate.state,
                                     __ATOMIC_ACQUIRE);
    return state == PROS_WAIT_WORKER_GATE_RUNNING ||
           state == PROS_WAIT_WORKER_GATE_PARKING ||
           state == PROS_WAIT_WORKER_GATE_PARKED;
}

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

        /*
         * Persistent PROCESS/THREAD terminal states are level-triggered. Retry
         * notification here if a prior producer could not reserve bounded
         * deferred-worker capacity. Snapshot helpers pin every descriptor.
         */
        if (process_waitable_service() != 0 ||
            thread_waitable_service() != 0)
            wait_worker_quarantine();

        /*
         * Finite wait deadlines are polled in worker context. The PIT IRQ
         * only advances the monotonic clock; it never walks the heap, takes
         * object locks, claims completions, or releases references.
         */
        int deadline_rc = object_wait_deadline_service();
        if (deadline_rc < 0) {
            wait_worker_debug_marker('F');
            wait_worker_quarantine();
        }
        if (deadline_rc > 0) {
            wait_worker_debug_marker('S');
            made_progress = 1;
        }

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

        /*
         * First offer a cooperative handoff to a READY kernel continuation.
         * The boot EVENT lifecycle fixture deliberately waits from a kernel
         * continuation, which cannot be restored by the interrupt dispatcher.
         * thread_schedule_preempt() only selects cooperative continuations;
         * if the READY waiter is a CPL3 interrupt-frame continuation, it
         * returns without switching and the timer path below handles it.
         *
         * STI;HLT remains the production user-wait handoff: a pending PIT IRQ
         * enters thread_schedule_interrupt(), saves this worker's CPL0 frame
         * on its owned stack, and dispatches a READY CPL3 waiter. Keeping both
         * paths preserves continuation-type isolation.
         */
        if (made_progress) {
            timer_request_preemption();
            if (thread_schedule_preempt() == 0)
                continue;
            __asm__ volatile ("sti; hlt" ::: "memory");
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

        if (empty && gate_state == PROS_WAIT_WORKER_GATE_STOPPING) {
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

/*
 * Called from the PIT IRQ after the monotonic tick advances. This path only
 * reads the lock-free earliest-deadline hint and updates the atomic worker
 * gate; it never takes object locks, walks the deadline heap, claims a wait,
 * or releases references. The IRQ itself wakes a worker parked in STI;HLT.
 */
void thread_wait_worker_deadline_tick(void)
{
    static volatile uint32_t deadline_tick_trace_count;
    if (__atomic_load_n(&wait_worker_lifecycle, __ATOMIC_ACQUIRE) !=
            WAIT_WORKER_STARTED || !object_wait_deadline_is_due())
        return;
    if (__atomic_fetch_add(&deadline_tick_trace_count, 1u,
                           __ATOMIC_ACQ_REL) < 4u)
        wait_worker_debug_marker('D');
    int signal_rc = pros_wait_worker_gate_signal(&wait_worker_gate);
    if (signal_rc == 1)
        timer_request_preemption();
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

int thread_wait_worker_is_ready(void)
{
    return __atomic_load_n(&wait_worker_lifecycle, __ATOMIC_ACQUIRE) ==
               WAIT_WORKER_STARTED &&
           __atomic_load_n(&wait_worker_stopped, __ATOMIC_ACQUIRE) == 0u &&
           wait_worker_gate_accepts_work();
}

/*
 * The boot EVENT fixture deliberately suspends this worker through the
 * cooperative ABI. That saved stack must not be reused by the production
 * CPL3 timeout service, whose worker must be dispatchable from the IRQ path.
 *
 * Retire the quiescent fixture worker while it is READY and off-CPU, discard
 * its cooperative continuation, release its owned stack, then initialize a
 * fresh worker. This is a one-time UP boot transition, not a general restart:
 * every queue, reservation, pending token, deadline, and registration must be
 * empty before the old worker can be reclaimed.
 */
int thread_wait_worker_restart_after_boot_fixture(void)
{
    uint64_t flags = wait_worker_irq_save();
    if (__atomic_load_n(&wait_worker_lifecycle, __ATOMIC_ACQUIRE) !=
            WAIT_WORKER_STARTED ||
        thread_current() == &wait_worker_thread ||
        wait_worker_thread.owner_kind != PROS_THREAD_OWNER_KERNEL ||
        wait_worker_thread.process != 0 ||
        wait_worker_thread.state != PROS_THREAD_READY ||
        wait_worker_thread.continuation_kind !=
            PROS_THREAD_CONTINUATION_COOPERATIVE ||
        wait_worker_thread.interrupt_frame != 0 ||
        wait_worker_thread.interrupt_frame_kind !=
            PROS_INTERRUPT_FRAME_NONE ||
        wait_worker_thread.wait_kind != PROS_THREAD_WAIT_NONE ||
        wait_worker_thread.wait_channel != 0 ||
        wait_worker_thread.wait_ops != 0 ||
        wait_worker_thread.wait_registration_pins != 0u ||
        wait_worker_thread.wait_pin_kind != PROS_THREAD_WAIT_NONE ||
        wait_worker_thread.wait_pin_owner != 0 ||
        !pros_wait_registration_idle(&wait_worker_thread.wait_registration) ||
        wait_worker_thread.waitable_object.refcount != 1u ||
        !thread_is_queued(&wait_worker_thread) ||
        __atomic_load_n(&wait_worker_pending_valid, __ATOMIC_ACQUIRE) != 0u) {
        wait_worker_irq_restore(flags);
        return -1;
    }

    int queue_empty = wait_worker_queue_empty();
    int deadlines_empty = object_wait_deadline_queue_empty();
    if (queue_empty != 1 || deadlines_empty != 1) {
        wait_worker_irq_restore(flags);
        return -1;
    }

    /* Close the producer gate before unlinking the sole boot fixture worker. */
    __atomic_store_n(&wait_worker_lifecycle, WAIT_WORKER_FAILED,
                     __ATOMIC_RELEASE);
    if (thread_remove_queued(&wait_worker_thread) != 0) {
        wait_worker_irq_restore(flags);
        return -1;
    }

    wait_worker_thread.state = PROS_THREAD_DEAD;
    wait_worker_thread.interrupt_frame = 0;
    wait_worker_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    wait_worker_thread.continuation_kind = PROS_THREAD_CONTINUATION_NONE;
    wait_worker_thread.blocked_syscall = 0u;
    if (thread_reap_kernel(&wait_worker_thread) != 0) {
        /* Keep the service fail-closed; never publish a partially reaped worker. */
        wait_worker_irq_restore(flags);
        return -1;
    }

    wait_worker_pending_token = (struct pros_wait_deferred_token){0, 0u, 0};
    __atomic_store_n(&wait_worker_stopped, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&wait_worker_lifecycle, WAIT_WORKER_UNINITIALIZED,
                     __ATOMIC_RELEASE);
    wait_worker_irq_restore(flags);

    return thread_wait_worker_start();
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
        !wait_worker_gate_accepts_work()) {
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
        !wait_worker_gate_accepts_work()) {
        wait_worker_irq_restore(flags);
        return -1;
    }

    int rc = pros_wait_deferred_queue_commit_pre_retained(
        reservation, thread, generation, thread_wait_deferred_release);
    if (rc == 0 || rc == 1) {
        int signal_rc = pros_wait_worker_gate_signal(&wait_worker_gate);
        /*
         * RUNNING means the gate is accepting work, not that the worker is
         * currently executing. It may still be READY behind the producer.
         * Request a timer dispatch for every committed token so a queued
         * worker is not stranded waiting for an unrelated scheduling event.
         */
        timer_request_preemption();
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
        !wait_worker_gate_accepts_work()) {
        wait_worker_irq_restore(flags);
        thread_wait_deferred_release(thread);
        return -1;
    }

    int rc = pros_wait_deferred_queue_push_pre_retained(
        &wait_worker_queue, thread, generation, thread_wait_deferred_release);
    if (rc == 0 || rc == 1) {
        int signal_rc = pros_wait_worker_gate_signal(&wait_worker_gate);
        /*
         * RUNNING means the gate is accepting work, not that the worker is
         * currently executing. It may still be READY behind the producer.
         * Request a timer dispatch for every committed token so a queued
         * worker is not stranded waiting for an unrelated scheduling event.
         */
        timer_request_preemption();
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
    int pending = __atomic_load_n(&wait_worker_pending_valid,
                                    __ATOMIC_ACQUIRE) != 0u;
    if (pros_wait_deferred_queue_try_lock(&wait_worker_queue)) {
        if (pros_wait_deferred_queue_consistent_locked(&wait_worker_queue))
            pending = pending || wait_worker_queue.count != 0u;
        pros_wait_deferred_queue_unlock(&wait_worker_queue);
    }
    int worker_ready = wait_worker_thread.state == PROS_THREAD_READY &&
                       thread_is_queued(&wait_worker_thread);
    uint32_t gate_state =
        __atomic_load_n(&wait_worker_gate.state, __ATOMIC_ACQUIRE);
    int deadline_due = object_wait_deadline_is_due();
    int allowed = worker_ready &&
        (pending || deadline_due ||
         gate_state == PROS_WAIT_WORKER_GATE_STOPPING);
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
    if (!reservations_clear) {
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
