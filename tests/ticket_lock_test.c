#include "ticket_lock.h"

#include <pthread.h>
#include <stdio.h>
#include <stdint.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "ticket_lock_test:%d: %s\n", __LINE__, #x); return 1; \
} } while (0)

#define TEST_THREAD_COUNT 6u
#define TEST_ITERATIONS 20000u

static struct pros_ticket_lock shared_lock = PROS_TICKET_LOCK_INITIALIZER;
static uint64_t protected_counter;
static uint32_t active_owners;
static uint32_t stress_error;

static void *stress_worker(void *unused)
{
    (void)unused;
    for (uint32_t i = 0u; i < TEST_ITERATIONS; ++i) {
        uint32_t ticket = 0u;
        if (pros_ticket_lock_acquire(&shared_lock, &ticket) != 0) {
            __atomic_store_n(&stress_error, 1u, __ATOMIC_RELEASE);
            return 0;
        }

        if (__atomic_fetch_add(&active_owners, 1u, __ATOMIC_RELAXED) != 0u)
            __atomic_store_n(&stress_error, 1u, __ATOMIC_RELEASE);
        ++protected_counter;
        __atomic_fetch_sub(&active_owners, 1u, __ATOMIC_RELAXED);

        if (pros_ticket_lock_release(&shared_lock, ticket) != 0) {
            __atomic_store_n(&stress_error, 1u, __ATOMIC_RELEASE);
            return 0;
        }
    }
    return 0;
}

/* Compile the privileged wrapper into the host binary; never execute it here. */
__attribute__((used, noinline))
static int irqsave_compile_probe(struct pros_ticket_lock *lock)
{
    struct pros_ticket_lock_token token = {0};
    if (pros_ticket_lock_acquire_irqsave(lock, &token) != 0)
        return -1;
    return pros_ticket_lock_release_irqrestore(&token);
}

static int test_single_owner_and_bad_release(void)
{
    struct pros_ticket_lock lock = PROS_TICKET_LOCK_INITIALIZER;
    uint32_t ticket = UINT32_MAX;

    CHECK(pros_ticket_lock_init(&lock) == 0);
    CHECK(pros_ticket_lock_acquire(&lock, &ticket) == 0);
    CHECK(ticket == 0u);
    CHECK(pros_ticket_lock_release(&lock, ticket + 1u) == -1);
    CHECK(__atomic_load_n(&lock.now_serving, __ATOMIC_RELAXED) == 0u);
    CHECK(pros_ticket_lock_release(&lock, ticket) == 0);
    CHECK(pros_ticket_lock_release(&lock, ticket) == -1);
    CHECK(__atomic_load_n(&lock.now_serving, __ATOMIC_RELAXED) == 1u);
    CHECK(pros_ticket_lock_init(0) == -1);
    CHECK(pros_ticket_lock_acquire(0, &ticket) == -1);
    CHECK(pros_ticket_lock_acquire(&lock, 0) == -1);
    CHECK(pros_ticket_lock_release(0, 0u) == -1);
    return 0;
}

static int test_ticket_wraparound(void)
{
    struct pros_ticket_lock lock = PROS_TICKET_LOCK_INITIALIZER;
    uint32_t ticket = 0u;

    CHECK(pros_ticket_lock_init(&lock) == 0);
    __atomic_store_n(&lock.next_ticket, UINT32_MAX - 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&lock.now_serving, UINT32_MAX - 1u, __ATOMIC_RELAXED);

    CHECK(pros_ticket_lock_acquire(&lock, &ticket) == 0);
    CHECK(ticket == UINT32_MAX - 1u);
    CHECK(pros_ticket_lock_release(&lock, ticket) == 0);
    CHECK(__atomic_load_n(&lock.now_serving, __ATOMIC_RELAXED) == UINT32_MAX);

    CHECK(pros_ticket_lock_acquire(&lock, &ticket) == 0);
    CHECK(ticket == UINT32_MAX);
    CHECK(pros_ticket_lock_release(&lock, ticket) == 0);
    CHECK(__atomic_load_n(&lock.now_serving, __ATOMIC_RELAXED) == 0u);

    CHECK(pros_ticket_lock_acquire(&lock, &ticket) == 0);
    CHECK(ticket == 0u);
    CHECK(pros_ticket_lock_release(&lock, ticket) == 0);
    CHECK(__atomic_load_n(&lock.now_serving, __ATOMIC_RELAXED) == 1u);
    return 0;
}

static int test_multithreaded_exclusion(void)
{
    pthread_t threads[TEST_THREAD_COUNT];
    uint32_t created = 0u;

    CHECK(pros_ticket_lock_init(&shared_lock) == 0);
    protected_counter = 0u;
    active_owners = 0u;
    stress_error = 0u;

    for (; created < TEST_THREAD_COUNT; ++created) {
        if (pthread_create(&threads[created], 0, stress_worker, 0) != 0) {
            for (uint32_t i = 0u; i < created; ++i)
                (void)pthread_join(threads[i], 0);
            fprintf(stderr, "ticket_lock_test: pthread_create failed\n");
            return 1;
        }
    }
    for (uint32_t i = 0u; i < TEST_THREAD_COUNT; ++i)
        CHECK(pthread_join(threads[i], 0) == 0);

    CHECK(__atomic_load_n(&stress_error, __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&active_owners, __ATOMIC_RELAXED) == 0u);
    CHECK(protected_counter ==
          (uint64_t)TEST_THREAD_COUNT * (uint64_t)TEST_ITERATIONS);
    CHECK(__atomic_load_n(&shared_lock.next_ticket, __ATOMIC_RELAXED) ==
          __atomic_load_n(&shared_lock.now_serving, __ATOMIC_RELAXED));
    return 0;
}

int main(void)
{
    CHECK(test_single_owner_and_bad_release() == 0);
    CHECK(test_ticket_wraparound() == 0);
    CHECK(test_multithreaded_exclusion() == 0);
    puts("ProsenjitOS: ticket-lock FIFO, ownership, wraparound and concurrency tests passed");
    return 0;
}
