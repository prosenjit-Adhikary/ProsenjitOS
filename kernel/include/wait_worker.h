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
 * Submit a terminal coordinated wait after dropping its owner lock. The
 * owner's still-published registration link must keep the thread alive until
 * this function acquires the queue's strong reference.
 */
int thread_wait_worker_submit(struct pros_thread *thread, uint64_t generation);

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
