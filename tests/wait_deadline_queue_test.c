#include <stdint.h>
#include <stdio.h>
#include "wait_deadline_queue.h"

static int check(int condition, const char *name)
{
    if (!condition) {
        fprintf(stderr, "wait deadline queue: %s failed\n", name);
        return -1;
    }
    return 0;
}

static int ordering_and_due_test(void)
{
    struct pros_wait_deadline_queue q;
    struct pros_wait_deadline_entry e;
    int a, b, c;
    pros_wait_deadline_queue_init(&q);
    if (check(pros_wait_deadline_queue_consistent(&q), "empty invariant") ||
        check(pros_wait_deadline_queue_insert(&q, &a, 1u, 0u, 20u) == 0, "later") ||
        check(pros_wait_deadline_queue_insert(&q, &b, 2u, 0u, 10u) == 0, "earliest") ||
        check(pros_wait_deadline_queue_insert(&q, &c, 3u, 0u, 10u) == 0, "tie") ||
        check(pros_wait_deadline_queue_peek(&q, &e) == 1 && e.registration == &b, "peek") ||
        check(pros_wait_deadline_queue_pop_due(&q, 9u, &e) == 0, "not due") ||
        check(pros_wait_deadline_queue_pop_due(&q, 10u, &e) == 1 && e.registration == &b, "first tie") ||
        check(pros_wait_deadline_queue_pop_due(&q, 10u, &e) == 1 && e.registration == &c, "stable tie") ||
        check(pros_wait_deadline_queue_pop_due(&q, 19u, &e) == 0, "later pending") ||
        check(pros_wait_deadline_queue_pop_due(&q, 20u, &e) == 1 && e.registration == &a, "last due") ||
        check(q.count == 0u && pros_wait_deadline_queue_consistent(&q), "drained"))
        return -1;
    return 0;
}

static int exact_generation_cancel_test(void)
{
    struct pros_wait_deadline_queue q;
    struct pros_wait_deadline_entry removed;
    int registration;
    pros_wait_deadline_queue_init(&q);
    if (check(pros_wait_deadline_queue_insert(&q, &registration, 41u, 64u, 100u) == 0, "gen41") ||
        check(pros_wait_deadline_queue_insert(&q, &registration, 41u, 65u, 150u) == -1, "one deadline per generation") ||
        check(pros_wait_deadline_queue_insert(&q, &registration, 42u, 64u, 200u) == 0, "gen42") ||
        check(pros_wait_deadline_queue_contains(&q, &registration, 41u, 64u) == 1, "exact membership") ||
        check(pros_wait_deadline_queue_contains(&q, &registration, 41u, 66u) == 0, "wrong link absent") ||
        check(pros_wait_deadline_queue_contains(&q, &registration, 40u, 64u) == 0, "stale generation absent") ||
        check(pros_wait_deadline_queue_remove(&q, &registration, 40u, 64u, &removed) == 0, "stale no-op") ||
        check(pros_wait_deadline_queue_remove(&q, &registration, 41u, 66u, &removed) == 0, "wrong link no-op") ||
        check(q.count == 2u, "wrong link preserves both generations") ||
        check(pros_wait_deadline_queue_remove(&q, &registration, 41u, 64u, &removed) == 1 && removed.generation == 41u && removed.link_index == 64u, "exact remove") ||
        check(q.count == 1u && q.entries[0].generation == 42u, "new generation retained") ||
        check(pros_wait_deadline_queue_remove(&q, &registration, 41u, 64u, &removed) == 0, "idempotent cancel") ||
        check(pros_wait_deadline_queue_remove(&q, &registration, 42u, 64u, &removed) == 1 && q.count == 0u, "remove new"))
        return -1;
    return 0;
}

static int capacity_and_duplicate_test(void)
{
    struct pros_wait_deadline_queue q;
    int registrations[PROS_WAIT_DEADLINE_QUEUE_CAPACITY + 1u];
    pros_wait_deadline_queue_init(&q);
    for (uint32_t i = 0u; i < PROS_WAIT_DEADLINE_QUEUE_CAPACITY; ++i)
        if (pros_wait_deadline_queue_insert(&q, &registrations[i],
                (uint64_t)i + 1u, 0u, (uint64_t)i) != 0)
            return check(0, "fill capacity");
    if (check(q.count == PROS_WAIT_DEADLINE_QUEUE_CAPACITY, "capacity reached") ||
        check(pros_wait_deadline_queue_insert(&q, &registrations[PROS_WAIT_DEADLINE_QUEUE_CAPACITY], 999u, 0u, 999u) == -1, "overflow rejected") ||
        check(pros_wait_deadline_queue_insert(&q, &registrations[0], 1u, 0u, 0u) == -1, "duplicate rejected") ||
        check(pros_wait_deadline_queue_consistent(&q), "full invariant"))
        return -1;
    return 0;
}

static int corruption_fails_closed_test(void)
{
    struct pros_wait_deadline_queue q;
    struct pros_wait_deadline_entry e;
    int a, b;
    pros_wait_deadline_queue_init(&q);
    if (pros_wait_deadline_queue_insert(&q, &a, 1u, 0u, 10u) != 0 ||
        pros_wait_deadline_queue_insert(&q, &b, 1u, 0u, 20u) != 0)
        return -1;
    q.entries[1].deadline = 1u;
    if (check(!pros_wait_deadline_queue_consistent(&q), "heap corruption detected") ||
        check(pros_wait_deadline_queue_contains(&q, &a, 1u, 0u) == -1, "corrupt membership rejected") ||
        check(pros_wait_deadline_queue_pop_due(&q, UINT64_MAX, &e) == -1, "corrupt pop rejected"))
        return -1;
    return 0;
}

static int sequence_exhaustion_test(void)
{
    struct pros_wait_deadline_queue q;
    int registration;
    pros_wait_deadline_queue_init(&q);
    q.next_order = UINT64_MAX;
    return check(pros_wait_deadline_queue_insert(&q, &registration, 1u, 0u, 1u) == -1 && q.count == 0u, "sequence wrap rejected");
}


static uint32_t stress_random(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state;
}

static int deterministic_heap_stress_test(void)
{
    struct pros_wait_deadline_queue q;
    struct pros_wait_deadline_entry previous, current;
    int registrations[PROS_WAIT_DEADLINE_QUEUE_CAPACITY];
    uint32_t order[PROS_WAIT_DEADLINE_QUEUE_CAPACITY];
    uint32_t random_state = 0x51A7E123u;

    pros_wait_deadline_queue_init(&q);
    for (uint32_t i = 0u; i < PROS_WAIT_DEADLINE_QUEUE_CAPACITY; ++i) {
        order[i] = i;
        uint64_t deadline = (uint64_t)(stress_random(&random_state) % 997u);
        if (i == 0u)
            deadline = UINT64_MAX;
        if (pros_wait_deadline_queue_insert(&q, &registrations[i],
                (uint64_t)i + 1u, i, deadline) != 0 ||
            !pros_wait_deadline_queue_consistent(&q))
            return check(0, "stress insert invariant");
    }

    /* Deterministically permute identities and remove half by exact key. */
    for (uint32_t i = PROS_WAIT_DEADLINE_QUEUE_CAPACITY; i > 1u; --i) {
        uint32_t j = stress_random(&random_state) % i;
        uint32_t temporary = order[i - 1u];
        order[i - 1u] = order[j];
        order[j] = temporary;
    }
    for (uint32_t i = 0u; i < PROS_WAIT_DEADLINE_QUEUE_CAPACITY / 2u; ++i) {
        uint32_t id = order[i];
        if (pros_wait_deadline_queue_remove(&q, &registrations[id],
                (uint64_t)id + 1u, id, &current) != 1 ||
            current.registration != &registrations[id] ||
            !pros_wait_deadline_queue_consistent(&q))
            return check(0, "stress exact removal invariant");
    }

    int have_previous = 0;
    for (uint32_t i = 0u; i < PROS_WAIT_DEADLINE_QUEUE_CAPACITY / 2u; ++i) {
        if (pros_wait_deadline_queue_pop_due(&q, UINT64_MAX, &current) != 1)
            return check(0, "stress due pop");
        if (have_previous &&
            (current.deadline < previous.deadline ||
             (current.deadline == previous.deadline &&
              current.order <= previous.order)))
            return check(0, "stress monotonic heap order");
        previous = current;
        have_previous = 1;
        if (!pros_wait_deadline_queue_consistent(&q))
            return check(0, "stress pop invariant");
    }
    return check(q.count == 0u, "stress drained");
}

int main(void)
{
    if (ordering_and_due_test() || exact_generation_cancel_test() ||
        capacity_and_duplicate_test() || corruption_fails_closed_test() ||
        sequence_exhaustion_test() || deterministic_heap_stress_test())
        return 1;
    puts("ProsenjitOS: bounded wait deadline queue tests passed");
    return 0;
}
