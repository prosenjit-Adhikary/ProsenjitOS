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


struct deadline_model_entry {
    uint64_t generation;
    uint64_t deadline;
    uint64_t order;
    uint32_t link_index;
    int active;
};

static int deadline_model_less(const struct deadline_model_entry *a,
                               const struct deadline_model_entry *b)
{
    return a->deadline < b->deadline ||
           (a->deadline == b->deadline && a->order < b->order);
}

static int deadline_model_min(const struct deadline_model_entry *model,
                              uint32_t *index_out)
{
    uint32_t best = PROS_WAIT_DEADLINE_QUEUE_CAPACITY;
    for (uint32_t i = 0u; i < PROS_WAIT_DEADLINE_QUEUE_CAPACITY; ++i) {
        if (!model[i].active)
            continue;
        if (best == PROS_WAIT_DEADLINE_QUEUE_CAPACITY ||
            deadline_model_less(&model[i], &model[best]))
            best = i;
    }
    if (best == PROS_WAIT_DEADLINE_QUEUE_CAPACITY)
        return 0;
    *index_out = best;
    return 1;
}

static int randomized_reference_model_test(void)
{
    struct pros_wait_deadline_queue q;
    struct pros_wait_deadline_entry actual;
    struct deadline_model_entry model[PROS_WAIT_DEADLINE_QUEUE_CAPACITY] = {0};
    int registrations[PROS_WAIT_DEADLINE_QUEUE_CAPACITY];
    uint32_t random_state = 0xD34D1EADu;
    uint32_t model_count = 0u;

    pros_wait_deadline_queue_init(&q);
    for (uint32_t step = 0u; step < 4096u; ++step) {
        uint32_t operation = stress_random(&random_state) % 3u;
        uint32_t slot = stress_random(&random_state) %
                        PROS_WAIT_DEADLINE_QUEUE_CAPACITY;

        if (operation == 0u && model_count < PROS_WAIT_DEADLINE_QUEUE_CAPACITY &&
            !model[slot].active) {
            uint64_t generation = model[slot].generation + 1u;
            if (generation == 0u)
                return check(0, "random generation wrap");
            uint64_t deadline = stress_random(&random_state) % 97u;
            uint64_t order = q.next_order;
            if (pros_wait_deadline_queue_insert(&q, &registrations[slot],
                    generation, slot, deadline) != 0)
                return check(0, "random insert");
            model[slot].generation = generation;
            model[slot].deadline = deadline;
            model[slot].order = order;
            model[slot].link_index = slot;
            model[slot].active = 1;
            ++model_count;
        } else if (operation == 1u && model_count != 0u) {
            for (uint32_t scan = 0u;
                 scan < PROS_WAIT_DEADLINE_QUEUE_CAPACITY &&
                 !model[slot].active; ++scan)
                slot = (slot + 1u) % PROS_WAIT_DEADLINE_QUEUE_CAPACITY;
            if (!model[slot].active ||
                pros_wait_deadline_queue_remove(&q, &registrations[slot],
                    model[slot].generation, model[slot].link_index,
                    &actual) != 1 ||
                actual.registration != &registrations[slot] ||
                actual.generation != model[slot].generation ||
                actual.deadline != model[slot].deadline ||
                actual.order != model[slot].order)
                return check(0, "random exact remove");
            model[slot].active = 0;
            --model_count;
        } else {
            uint64_t now = stress_random(&random_state) % 97u;
            uint32_t expected = PROS_WAIT_DEADLINE_QUEUE_CAPACITY;
            int due = deadline_model_min(model, &expected);
            if (due && model[expected].deadline > now)
                due = 0;
            int rc = pros_wait_deadline_queue_pop_due(&q, now, &actual);
            if (!due) {
                if (rc != 0)
                    return check(0, "random not-due pop");
            } else {
                if (rc != 1 ||
                    actual.registration != &registrations[expected] ||
                    actual.generation != model[expected].generation ||
                    actual.deadline != model[expected].deadline ||
                    actual.order != model[expected].order)
                    return check(0, "random due pop order");
                model[expected].active = 0;
                --model_count;
            }
        }

        if (q.count != model_count ||
            !pros_wait_deadline_queue_consistent(&q))
            return check(0, "random model count/heap invariant");

        uint32_t expected_min = PROS_WAIT_DEADLINE_QUEUE_CAPACITY;
        int have_min = deadline_model_min(model, &expected_min);
        int peek_rc = pros_wait_deadline_queue_peek(&q, &actual);
        if (!have_min) {
            if (peek_rc != 0)
                return check(0, "random empty peek");
        } else if (peek_rc != 1 ||
                   actual.registration != &registrations[expected_min] ||
                   actual.generation != model[expected_min].generation ||
                   actual.deadline != model[expected_min].deadline ||
                   actual.order != model[expected_min].order) {
            return check(0, "random reference minimum");
        }

        if (model[slot].active) {
            if (pros_wait_deadline_queue_contains(&q, &registrations[slot],
                    model[slot].generation, model[slot].link_index) != 1)
                return check(0, "random exact membership");
        } else if (model[slot].generation != 0u &&
                   pros_wait_deadline_queue_contains(&q, &registrations[slot],
                    model[slot].generation, model[slot].link_index) != 0) {
            return check(0, "random retired generation absent");
        }
    }

    while (model_count != 0u) {
        uint32_t expected = PROS_WAIT_DEADLINE_QUEUE_CAPACITY;
        if (deadline_model_min(model, &expected) != 1 ||
            pros_wait_deadline_queue_pop_due(&q, UINT64_MAX, &actual) != 1 ||
            actual.registration != &registrations[expected] ||
            actual.generation != model[expected].generation ||
            actual.deadline != model[expected].deadline ||
            actual.order != model[expected].order)
            return check(0, "random final ordered drain");
        model[expected].active = 0;
        --model_count;
    }
    return check(q.count == 0u &&
                 pros_wait_deadline_queue_consistent(&q),
                 "random final empty invariant");
}

int main(void)
{
    if (ordering_and_due_test() || exact_generation_cancel_test() ||
        capacity_and_duplicate_test() || corruption_fails_closed_test() ||
        sequence_exhaustion_test() || deterministic_heap_stress_test() ||
        randomized_reference_model_test())
        return 1;
    puts("ProsenjitOS: bounded wait deadline queue tests passed");
    return 0;
}
