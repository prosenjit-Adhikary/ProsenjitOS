#ifndef PROSENJIT_WAIT_WORKER_H
#define PROSENJIT_WAIT_WORKER_H

#include <stdint.h>
#include "wait_completion.h"

struct pros_thread;

/*
 * Start the single-CPU deferred wait completion worker. Call after the thread
 * manager reset and before entering the first CPL3 continuation.
 */
int thread_wait_worker_start(void);
/* True only while the deferred completion worker accepts new submissions. */
int thread_wait_worker_is_started(void);
int thread_wait_worker_is_ready(void);
int thread_wait_worker_kick(void);
/* Publish one absolute PIT-tick deadline as an owner link in an active wait. */
int thread_wait_worker_deadline_publish(struct pros_thread *thread,
                                        uint64_t deadline_tick);
uint32_t thread_wait_worker_debug_state(void);
uint32_t thread_wait_worker_debug_pending(void);
uint32_t thread_wait_worker_debug_reserved(void);
uint32_t thread_wait_worker_debug_lock(void);

/*
 * Submit after dropping the owner lock. The caller must already have acquired
 * one strong thread-object reference while the owner lock stabilized the
 * waiter pointer (use object_retain_locked for EVENT's shared object lock).
 * This function consumes that reference on every return path.
 */
int thread_wait_worker_submit_pre_retained(struct pros_thread *thread,
                                           uint64_t generation);

/*
 * Capacity reservation protocol for owner-locked completion producers.
 * Initialize reservation as {0, 0}. Reserve before claiming the wait outcome;
 * acquire the thread pin under the owner lock; then commit after unlocking.
 * Commit returns -4 on retryable contention without consuming reservation or
 * pin. Returns 0/1 consume the reservation and pin; -2 means committed but
 * worker-gate failure (the queue still owns the pin). Other errors preserve
 * caller ownership. Shutdown refuses to stop while reservations are active.
 */
int thread_wait_worker_reserve(
    struct pros_wait_deferred_reservation *reservation);
int thread_wait_worker_cancel_reservation(
    struct pros_wait_deferred_reservation *reservation);
int thread_wait_worker_commit_pre_retained(
    struct pros_wait_deferred_reservation *reservation,
    struct pros_thread *thread, uint64_t generation);

/* Narrow CPL3 timer-preemption gate: true only when queued work needs service. */
int thread_wait_worker_preemption_allowed(const struct pros_thread *current);

/*
 * Stop accepting new notifications and drain accepted tokens. The worker
 * remains quiescent on its owned stack; final kernel teardown owns reclamation.
 */
int thread_wait_worker_shutdown(void);
/* Reclaim the stopped worker after it has left its own stack. */
int thread_wait_worker_reap(void);

#endif
