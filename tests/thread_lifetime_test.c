#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include "thread_lifetime.h"

#define WORKERS 4u

static volatile uint64_t lifetime_word;
static _Atomic uint32_t start_workers;
static _Atomic uint32_t stop_workers;
static _Atomic uint64_t successful_gets;

static void *lifetime_worker(void *unused) {
    (void)unused;
    while (!atomic_load_explicit(&start_workers, memory_order_acquire))
        sched_yield();

    while (!atomic_load_explicit(&stop_workers, memory_order_acquire)) {
        if (pros_thread_lifetime_get(&lifetime_word) == 0) {
            atomic_fetch_add_explicit(&successful_gets, 1u,
                                      memory_order_relaxed);
            if (pros_thread_lifetime_put(&lifetime_word) != 0)
                return (void *)1;
        } else {
            sched_yield();
        }
    }
    return 0;
}

int main(void) {
    pthread_t workers[WORKERS];
    pros_thread_lifetime_init(&lifetime_word);
    atomic_store(&start_workers, 0u);
    atomic_store(&stop_workers, 0u);
    atomic_store(&successful_gets, 0u);

    for (uint32_t i = 0u; i < WORKERS; ++i) {
        if (pthread_create(&workers[i], 0, lifetime_worker, 0) != 0) {
            fprintf(stderr, "thread lifetime worker creation failed\n");
            return 1;
        }
    }
    atomic_store_explicit(&start_workers, 1u, memory_order_release);

    while (atomic_load_explicit(&successful_gets, memory_order_relaxed) < 1000u)
        sched_yield();

    /* Seal only when the sole creator reference is the only live reference. */
    while (!pros_thread_lifetime_seal(&lifetime_word))
        sched_yield();

    if (pros_thread_lifetime_count(&lifetime_word) != 1u ||
        pros_thread_lifetime_get(&lifetime_word) == 0 ||
        pros_thread_lifetime_put(&lifetime_word) == 0) {
        fprintf(stderr, "sealed thread lifetime admitted an external ref\n");
        return 1;
    }

    atomic_store_explicit(&stop_workers, 1u, memory_order_release);
    for (uint32_t i = 0u; i < WORKERS; ++i) {
        void *result = 0;
        if (pthread_join(workers[i], &result) != 0 || result != 0) {
            fprintf(stderr, "thread lifetime worker failed\n");
            return 1;
        }
    }

    pros_thread_lifetime_unseal(&lifetime_word);
    if (!pros_thread_lifetime_is_unreferenced(&lifetime_word) ||
        pros_thread_lifetime_get(&lifetime_word) != 0 ||
        pros_thread_lifetime_count(&lifetime_word) != 2u ||
        pros_thread_lifetime_put(&lifetime_word) != 0 ||
        pros_thread_lifetime_count(&lifetime_word) != 1u ||
        pros_thread_lifetime_put(&lifetime_word) == 0) {
        fprintf(stderr, "thread lifetime reference accounting failed\n");
        return 1;
    }

    printf("thread lifetime reference/seal contention test passed (%llu gets)\n",
           (unsigned long long)atomic_load(&successful_gets));
    return 0;
}
