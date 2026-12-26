#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include "object.h"

#define WORKERS 4u
#define ITERATIONS 2500u

static struct pros_handle_table shared_table;
static struct pros_object shared_object;
static uint64_t shared_handle;
static _Atomic uint32_t stop_acquire_workers;
static _Atomic uint32_t acquire_successes;
static _Atomic uint32_t errors;
static _Atomic uint32_t destroy_calls;

static void object_destroy_probe(struct pros_object *object)
{
    (void)object;
    atomic_fetch_add_explicit(&destroy_calls, 1u, memory_order_acq_rel);
}

static void *handle_acquire_worker(void *unused)
{
    (void)unused;
    while (!atomic_load_explicit(&stop_acquire_workers, memory_order_acquire)) {
        struct pros_object *object = handle_acquire(
            &shared_table, shared_handle, PROSENJIT_CAP_READ,
            PROS_OBJECT_FILE);
        if (object) {
            if (object != &shared_object || object_release(object) != 0) {
                atomic_fetch_add_explicit(&errors, 1u, memory_order_relaxed);
                return (void *)1;
            }
            atomic_fetch_add_explicit(&acquire_successes, 1u,
                                      memory_order_relaxed);
        } else {
            sched_yield();
        }
    }
    return 0;
}

static void *table_mutation_worker(void *unused)
{
    (void)unused;
    const uint64_t rights = PROSENJIT_CAP_READ | PROSENJIT_CAP_DUPLICATE;
    for (uint32_t i = 0u; i < ITERATIONS; ++i) {
        uint64_t handle = handle_alloc(&shared_table, &shared_object, rights);
        if (handle == PROSENJIT_HANDLE_INVALID) {
            atomic_fetch_add_explicit(&errors, 1u, memory_order_relaxed);
            return (void *)1;
        }
        struct pros_object *object = handle_acquire(
            &shared_table, handle, PROSENJIT_CAP_READ, PROS_OBJECT_FILE);
        if (object != &shared_object) {
            if (object) (void)object_release(object);
            atomic_fetch_add_explicit(&errors, 1u, memory_order_relaxed);
            return (void *)1;
        }
        if (object_release(object) != 0 ||
            handle_close(&shared_table, handle) != 0) {
            atomic_fetch_add_explicit(&errors, 1u, memory_order_relaxed);
            return (void *)1;
        }
    }
    return 0;
}

int main(void)
{
    pthread_t acquire_workers[WORKERS];
    pthread_t mutation_workers[WORKERS];
    const uint64_t rights = PROSENJIT_CAP_READ | PROSENJIT_CAP_DUPLICATE;

    atomic_store(&stop_acquire_workers, 0u);
    atomic_store(&acquire_successes, 0u);
    atomic_store(&errors, 0u);
    atomic_store(&destroy_calls, 0u);
    object_init_with_destructor(&shared_object, PROS_OBJECT_FILE,
                                object_destroy_probe);
    handle_table_init(&shared_table);
    shared_handle = handle_alloc(&shared_table, &shared_object, rights);
    if (shared_handle == PROSENJIT_HANDLE_INVALID) {
        fprintf(stderr, "shared handle allocation failed\n");
        return 1;
    }

    for (uint32_t i = 0u; i < WORKERS; ++i) {
        if (pthread_create(&acquire_workers[i], 0,
                           handle_acquire_worker, 0) != 0) {
            fprintf(stderr, "handle acquire worker creation failed\n");
            return 1;
        }
    }
    {
        uint64_t wait_budget = 10000000u;
        while (atomic_load_explicit(&acquire_successes, memory_order_relaxed) <
                   1000u && wait_budget != 0u) {
            --wait_budget;
            sched_yield();
        }
        if (atomic_load_explicit(&acquire_successes, memory_order_acquire) <
            1000u) {
            atomic_store_explicit(&stop_acquire_workers, 1u,
                                  memory_order_release);
            for (uint32_t i = 0u; i < WORKERS; ++i)
                (void)pthread_join(acquire_workers[i], 0);
            fprintf(stderr, "handle acquire workers made no progress\n");
            return 1;
        }
    }

    /* The table lock serializes close against reference-acquiring lookups. */
    if (handle_close(&shared_table, shared_handle) != 0) {
        fprintf(stderr, "racing handle close failed\n");
        return 1;
    }
    atomic_store_explicit(&stop_acquire_workers, 1u, memory_order_release);
    for (uint32_t i = 0u; i < WORKERS; ++i) {
        void *result = 0;
        if (pthread_join(acquire_workers[i], &result) != 0 || result != 0) {
            fprintf(stderr, "handle acquire worker failed\n");
            return 1;
        }
    }

    if (handle_acquire(&shared_table, shared_handle, PROSENJIT_CAP_READ,
                       PROS_OBJECT_FILE) != 0 ||
        atomic_load_explicit(&shared_object.refcount, memory_order_acquire) != 1u ||
        atomic_load_explicit(&destroy_calls, memory_order_acquire) != 0u) {
        fprintf(stderr, "closed handle admitted a reference or lost creator pin\n");
        return 1;
    }

    /* Contend on allocation, retained lookup and close in the same table. */
    for (uint32_t i = 0u; i < WORKERS; ++i) {
        if (pthread_create(&mutation_workers[i], 0,
                           table_mutation_worker, 0) != 0) {
            fprintf(stderr, "handle mutation worker creation failed\n");
            return 1;
        }
    }
    for (uint32_t i = 0u; i < WORKERS; ++i) {
        void *result = 0;
        if (pthread_join(mutation_workers[i], &result) != 0 || result != 0) {
            fprintf(stderr, "handle mutation worker failed\n");
            return 1;
        }
    }

    if (atomic_load_explicit(&errors, memory_order_acquire) != 0u ||
        handle_table_validate(&shared_table, PROSENJIT_CAP_RIGHTS_ALL) != 0 ||
        handle_table_close_all(&shared_table) != 0 ||
        atomic_load_explicit(&shared_object.refcount, memory_order_acquire) != 1u) {
        fprintf(stderr, "concurrent handle-table invariants failed\n");
        return 1;
    }

    if (object_release(&shared_object) != 0 ||
        atomic_load_explicit(&shared_object.refcount, memory_order_acquire) != 0u ||
        __atomic_load_n(&shared_object.type, __ATOMIC_ACQUIRE) !=
            PROS_OBJECT_NONE ||
        atomic_load_explicit(&destroy_calls, memory_order_acquire) != 1u ||
        object_release(&shared_object) == 0 ||
        atomic_load_explicit(&destroy_calls, memory_order_acquire) != 1u ||
        object_handle_table_selftest() != 0) {
        fprintf(stderr, "atomic object finalization invariants failed\n");
        return 1;
    }

    printf("object lifetime and handle-table contention test passed (%u concurrent acquisitions)\n",
           atomic_load_explicit(&acquire_successes, memory_order_relaxed));
    return 0;
}
