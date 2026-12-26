#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ticket_lock.h"

#define FIFO_THREADS 6u
#define STRESS_THREADS 8u
#define STRESS_ITERATIONS 12000u
#define WAIT_LIMIT 10000000u

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "ticket_lock_test:%d: %s\n", __LINE__, #condition); \
        return 1; \
    } \
} while (0)

struct fifo_worker {
    struct pros_ticket_lock *lock;
    uint32_t id;
    _Atomic uint32_t *position;
    uint32_t *order;
    _Atomic uint32_t *failed;
};

static void *fifo_worker_main(void *opaque)
{
    struct fifo_worker *worker = (struct fifo_worker *)opaque;
    pros_irq_test_set_enabled(1);
    uint64_t flags = pros_ticket_lock_acquire(worker->lock);
    if (pros_irq_test_is_enabled())
        atomic_store_explicit(worker->failed, 1u, memory_order_release);
    uint32_t position = atomic_fetch_add_explicit(
        worker->position, 1u, memory_order_relaxed);
    if (position < FIFO_THREADS)
        worker->order[position] = worker->id;
    else
        atomic_store_explicit(worker->failed, 1u, memory_order_release);
    pros_ticket_lock_release(worker->lock, flags);
    if (!pros_irq_test_is_enabled())
        atomic_store_explicit(worker->failed, 1u, memory_order_release);
    return 0;
}

static int wait_for_next_ticket(struct pros_ticket_lock *lock,
                                uint32_t expected)
{
    for (uint32_t i = 0u; i < WAIT_LIMIT; ++i) {
        if (__atomic_load_n(&lock->next, __ATOMIC_ACQUIRE) == expected)
            return 0;
        sched_yield();
    }
    return -1;
}

struct stress_state {
    struct pros_ticket_lock lock;
    uint64_t counter;
    _Atomic uint32_t inside;
    _Atomic uint32_t failed;
};

static void *stress_worker_main(void *opaque)
{
    struct stress_state *state = (struct stress_state *)opaque;
    pros_irq_test_set_enabled(1);
    for (uint32_t i = 0u; i < STRESS_ITERATIONS; ++i) {
        uint64_t flags = pros_ticket_lock_acquire(&state->lock);
        if (atomic_fetch_add_explicit(&state->inside, 1u,
                                      memory_order_relaxed) != 0u)
            atomic_store_explicit(&state->failed, 1u, memory_order_relaxed);
        ++state->counter;
        if (atomic_fetch_sub_explicit(&state->inside, 1u,
                                      memory_order_relaxed) != 1u)
            atomic_store_explicit(&state->failed, 1u, memory_order_relaxed);
        pros_ticket_lock_release(&state->lock, flags);
        if (!pros_irq_test_is_enabled())
            atomic_store_explicit(&state->failed, 1u, memory_order_relaxed);
    }
    return 0;
}

int main(void)
{
    struct pros_ticket_lock fifo_lock = PROS_TICKET_LOCK_INITIALIZER;
    pthread_t fifo_threads[FIFO_THREADS];
    struct fifo_worker workers[FIFO_THREADS];
    uint32_t order[FIFO_THREADS];
    _Atomic uint32_t position, failed;
    uint32_t created = 0u;

    atomic_init(&position, 0u);
    atomic_init(&failed, 0u);
    memset(order, 0xFF, sizeof(order));

    /* IF must be disabled while held and restored to its incoming state. */
    pros_irq_test_set_enabled(1);
    uint64_t flags = pros_ticket_lock_acquire(&fifo_lock);
    CHECK(!pros_irq_test_is_enabled());
    pros_ticket_lock_release(&fifo_lock, flags);
    CHECK(pros_irq_test_is_enabled());

    pros_irq_test_set_enabled(0);
    flags = pros_ticket_lock_acquire(&fifo_lock);
    CHECK(!pros_irq_test_is_enabled());
    pros_ticket_lock_release(&fifo_lock, flags);
    CHECK(!pros_irq_test_is_enabled());
    pros_irq_test_set_enabled(1);

    /* Restore must recover the saved state even if a caller changed IF. */
    flags = pros_irq_save_disable();
    pros_irq_test_set_enabled(1);
    pros_irq_restore(flags);
    CHECK(pros_irq_test_is_enabled());
    pros_irq_test_set_enabled(0);
    flags = pros_irq_save_disable();
    pros_irq_test_set_enabled(1);
    pros_irq_restore(flags);
    CHECK(!pros_irq_test_is_enabled());
    pros_irq_test_set_enabled(1);

    /* The IF-state checks above consumed two tickets; start this isolated
     * FIFO scenario from a quiescent zeroed lock state. */
    fifo_lock.next = 0u;
    fifo_lock.owner = 0u;

    /*
     * Hold ticket zero in the main thread. Queue workers one-by-one and wait
     * for each ticket counter increment before creating the next worker.
     * Releasing the gate must admit workers in ticket order, without sleeps.
     */
    flags = pros_ticket_lock_acquire(&fifo_lock);
    for (uint32_t i = 0u; i < FIFO_THREADS; ++i) {
        workers[i].lock = &fifo_lock;
        workers[i].id = i;
        workers[i].position = &position;
        workers[i].order = order;
        workers[i].failed = &failed;
        if (pthread_create(&fifo_threads[i], 0, fifo_worker_main,
                           &workers[i]) != 0)
            break;
        ++created;
        if (wait_for_next_ticket(&fifo_lock, i + 2u) != 0)
            break;
    }
    pros_ticket_lock_release(&fifo_lock, flags);
    for (uint32_t i = 0u; i < created; ++i)
        (void)pthread_join(fifo_threads[i], 0);
    CHECK(created == FIFO_THREADS);
    CHECK(atomic_load_explicit(&failed, memory_order_acquire) == 0u);
    CHECK(atomic_load_explicit(&position, memory_order_acquire) == FIFO_THREADS);
    for (uint32_t i = 0u; i < FIFO_THREADS; ++i)
        CHECK(order[i] == i);

    /* Unsigned ticket wrap must not break FIFO ownership progression. */
    fifo_lock.next = UINT32_MAX;
    fifo_lock.owner = UINT32_MAX;
    flags = pros_ticket_lock_acquire(&fifo_lock);
    pros_ticket_lock_release(&fifo_lock, flags);
    CHECK(__atomic_load_n(&fifo_lock.next, __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&fifo_lock.owner, __ATOMIC_ACQUIRE) == 0u);
    flags = pros_ticket_lock_acquire(&fifo_lock);
    pros_ticket_lock_release(&fifo_lock, flags);
    CHECK(__atomic_load_n(&fifo_lock.next, __ATOMIC_ACQUIRE) == 1u);
    CHECK(__atomic_load_n(&fifo_lock.owner, __ATOMIC_ACQUIRE) == 1u);

    /* Contended increments prove mutual exclusion across pthread workers. */
    struct stress_state stress;
    memset(&stress, 0, sizeof(stress));
    stress.lock = (struct pros_ticket_lock)PROS_TICKET_LOCK_INITIALIZER;
    atomic_init(&stress.inside, 0u);
    atomic_init(&stress.failed, 0u);
    pthread_t stress_threads[STRESS_THREADS];
    created = 0u;
    for (uint32_t i = 0u; i < STRESS_THREADS; ++i) {
        if (pthread_create(&stress_threads[i], 0, stress_worker_main,
                           &stress) != 0)
            break;
        ++created;
    }
    for (uint32_t i = 0u; i < created; ++i)
        (void)pthread_join(stress_threads[i], 0);
    CHECK(created == STRESS_THREADS);
    CHECK(atomic_load_explicit(&stress.failed, memory_order_acquire) == 0u);
    CHECK(stress.counter == (uint64_t)STRESS_THREADS * STRESS_ITERATIONS);
    CHECK(atomic_load_explicit(&stress.inside, memory_order_acquire) == 0u);

    puts("ticket_lock_test: PASS (IF restore, FIFO order, wraparound, mutual exclusion)");
    return 0;
}
