#include "package_service_gate.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

#define THREAD_COUNT 16u
#define ATTEMPTS_PER_THREAD 4000u

static struct pros_pkg_service_gate gate;
static atomic_uint start_flag;
static atomic_uint active_count;
static atomic_uint maximum_active;
static atomic_uint entered_count;
static atomic_uint busy_count;
static atomic_uint error_count;

static void update_maximum(unsigned value)
{
    unsigned old = atomic_load_explicit(&maximum_active, memory_order_relaxed);
    while (old < value &&
           !atomic_compare_exchange_weak_explicit(&maximum_active, &old, value,
                                                  memory_order_relaxed,
                                                  memory_order_relaxed)) {
    }
}

static void *worker(void *unused)
{
    (void)unused;
    while (!atomic_load_explicit(&start_flag, memory_order_acquire))
        sched_yield();

    for (unsigned i = 0; i < ATTEMPTS_PER_THREAD; ++i) {
        int rc = pros_pkg_service_gate_try_enter(&gate);
        if (rc == PROS_PKG_SERVICE_GATE_OK) {
            unsigned active = atomic_fetch_add_explicit(&active_count, 1u,
                                                        memory_order_relaxed) + 1u;
            update_maximum(active);
            if ((i & 1u) == 0u)
                sched_yield();
            (void)atomic_fetch_sub_explicit(&active_count, 1u,
                                            memory_order_relaxed);
            (void)atomic_fetch_add_explicit(&entered_count, 1u,
                                            memory_order_relaxed);
            pros_pkg_service_gate_leave(&gate);
        } else if (rc == PROS_PKG_SERVICE_GATE_EBUSY) {
            (void)atomic_fetch_add_explicit(&busy_count, 1u,
                                            memory_order_relaxed);
        } else {
            (void)atomic_fetch_add_explicit(&error_count, 1u,
                                            memory_order_relaxed);
        }
        if ((i & 7u) == 0u)
            sched_yield();
    }
    return NULL;
}

int main(void)
{
    pthread_t threads[THREAD_COUNT];
    unsigned created = 0u;

    for (; created < THREAD_COUNT; ++created) {
        if (pthread_create(&threads[created], NULL, worker, NULL) != 0)
            break;
    }
    if (created != THREAD_COUNT) {
        atomic_store_explicit(&start_flag, 1u, memory_order_release);
        for (unsigned i = 0; i < created; ++i)
            (void)pthread_join(threads[i], NULL);
        fputs("could not create all package-gate test workers\n", stderr);
        return 1;
    }

    atomic_store_explicit(&start_flag, 1u, memory_order_release);
    for (unsigned i = 0; i < THREAD_COUNT; ++i) {
        if (pthread_join(threads[i], NULL) != 0) {
            fputs("could not join package-gate test worker\n", stderr);
            return 1;
        }
    }

    unsigned entered = atomic_load_explicit(&entered_count, memory_order_relaxed);
    unsigned busy = atomic_load_explicit(&busy_count, memory_order_relaxed);
    unsigned max_active = atomic_load_explicit(&maximum_active, memory_order_relaxed);
    unsigned active = atomic_load_explicit(&active_count, memory_order_relaxed);
    unsigned errors = atomic_load_explicit(&error_count, memory_order_relaxed);

    printf("package service gate pthread stress: threads=%u attempts=%u entered=%u busy=%u max_active=%u\n",
           THREAD_COUNT, THREAD_COUNT * ATTEMPTS_PER_THREAD,
           entered, busy, max_active);
    if (entered == 0u || busy == 0u || max_active != 1u || active != 0u || errors != 0u) {
        fputs("package service gate concurrency invariant failed\n", stderr);
        return 1;
    }
    return 0;
}
