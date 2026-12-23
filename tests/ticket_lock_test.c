#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include "ticket_lock.h"

#define THREAD_COUNT 4u
#define ITERATIONS 20000u
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "ticket_lock_test:%d: %s\n", __LINE__, #x); return 1; } } while (0)

static struct pros_ticket_lock lock = PROS_TICKET_LOCK_INITIALIZER;
static uint64_t protected_counter;

static void *worker(void *unused)
{
    (void)unused;
    for (uint32_t i = 0u; i < ITERATIONS; ++i) {
        uint64_t flags = pros_ticket_lock_acquire(&lock);
        ++protected_counter;
        pros_ticket_lock_release(&lock, flags);
    }
    return NULL;
}

int main(void)
{
    pthread_t threads[THREAD_COUNT];

    /* Cross UINT32_MAX while contended to verify ticket wraparound. */
    __atomic_store_n(&lock.next, UINT32_MAX - 1000u, __ATOMIC_RELAXED);
    __atomic_store_n(&lock.owner, UINT32_MAX - 1000u, __ATOMIC_RELAXED);

    for (uint32_t i = 0u; i < THREAD_COUNT; ++i) {
        if (pthread_create(&threads[i], NULL, worker, NULL) != 0) {
            fprintf(stderr, "ticket_lock_test: pthread_create failed\n");
            return 1;
        }
    }
    for (uint32_t i = 0u; i < THREAD_COUNT; ++i) {
        if (pthread_join(threads[i], NULL) != 0) {
            fprintf(stderr, "ticket_lock_test: pthread_join failed\n");
            return 1;
        }
    }

    CHECK(protected_counter == (uint64_t)THREAD_COUNT * ITERATIONS);
    CHECK(__atomic_load_n(&lock.next, __ATOMIC_RELAXED) ==
          __atomic_load_n(&lock.owner, __ATOMIC_ACQUIRE));
    puts("ticket_lock_test: PASS (mutual exclusion, contention, wraparound)");
    return 0;
}
