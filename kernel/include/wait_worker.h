#ifndef PROSENJIT_WAIT_WORKER_H
#define PROSENJIT_WAIT_WORKER_H

#include <stdint.h>

struct pros_thread;

/*
 * Start the single-CPU deferred wait completion worker. Call after the thread
 * manager reset and before entering the first CPL3 continuation.
 */
int thread_wait_worker_start(void);

/*
 * Submit after dropping the owner lock. The caller must already have acquired
 * one strong thread-object reference while the owner lock stabilized the
 * waiter pointer (use object_retain_locked for EVENT's shared object lock).
 * This function consumes that reference on every return path.
 */
int thread_wait_worker_submit_pre_retained(struct pros_thread *thread,
                                           uint64_t generation);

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
