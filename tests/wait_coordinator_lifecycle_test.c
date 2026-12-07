#define _XOPEN_SOURCE 700
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "wait_completion.h"

#define ROUNDS 10000u
#define CLAIMERS 4u

static struct pros_wait_coordinator coordinator;
static pthread_barrier_t gate;
static int results[CLAIMERS];

struct contender {
    uint32_t id;
    uint32_t outcome;
};

static int barrier_ok(void)
{
    int rc = pthread_barrier_wait(&gate);
    return rc == 0 || rc == PTHREAD_BARRIER_SERIAL_THREAD;
}

static void *claim_worker(void *opaque)
{
    const struct contender *arg = opaque;
    for (uint32_t i = 0u; i < ROUNDS; ++i) {
        if (!barrier_ok())
            return (void *)(uintptr_t)1u;
        results[arg->id] = pros_wait_coordinator_claim(
            &coordinator, (uint64_t)i + 1u, arg->outcome, arg->id);
        if (!barrier_ok())
            return (void *)(uintptr_t)1u;
    }
    return 0;
}

static int registration_consistency_test(void)
{
    struct pros_wait_registration registration;
    struct pros_thread *thread = (struct pros_thread *)(uintptr_t)1u;
    void *owner_a = (void *)(uintptr_t)0x1000u;
    void *owner_b = (void *)(uintptr_t)0x2000u;
    struct pros_wait_registration_link *link_a;
    if (PROS_WAIT_REGISTRATION_MAX_LINKS != 65u)
        return -1;
    pros_wait_registration_init_empty(&registration);
    if (!pros_wait_registration_consistent(&registration) ||
        pros_wait_registration_begin(&registration, thread, 0x7701u) != 0 ||
        !pros_wait_registration_consistent(&registration) ||
        pros_wait_registration_attach(&registration, 1u, owner_a) != 0 ||
        pros_wait_registration_attach(&registration, 1u, owner_a) == 0 ||
        pros_wait_registration_attach(&registration, 2u, owner_b) != 0 ||
        !pros_wait_registration_consistent(&registration) ||
        registration.references != 3u || registration.link_count != 2u)
        return -1;

    link_a = pros_wait_registration_find_link(&registration, 1u, owner_a);
    if (!link_a || !pros_wait_registration_link_valid(
            link_a, thread, 0x7701u, 1u, owner_a))
        return -1;

    link_a->generation++;
    if (pros_wait_registration_consistent(&registration) ||
        pros_wait_registration_link_valid(
            link_a, thread, 0x7701u, 1u, owner_a))
        return -1;
    link_a->generation--;
    if (!pros_wait_registration_consistent(&registration))
        return -1;

    registration.links[PROS_WAIT_REGISTRATION_MAX_LINKS - 1u].owner =
        owner_b;
    if (pros_wait_registration_consistent(&registration))
        return -1;
    registration.links[PROS_WAIT_REGISTRATION_MAX_LINKS - 1u].owner = 0;

    if (!pros_wait_registration_consistent(&registration) ||
        pros_wait_registration_detach(&registration, 1u, owner_a) != 0 ||
        !pros_wait_registration_consistent(&registration) ||
        pros_wait_registration_detach(&registration, 1u, owner_a) == 0 ||
        pros_wait_registration_detach(&registration, 2u, owner_b) != 0 ||
        !pros_wait_registration_consistent(&registration) ||
        pros_wait_registration_retire(&registration) != 0 ||
        !pros_wait_registration_consistent(&registration) ||
        !pros_wait_registration_idle(&registration))
        return -1;
    return 0;
}

static int registration_capacity_test(void)
{
    struct pros_wait_registration registration;
    struct pros_thread *thread = (struct pros_thread *)(uintptr_t)1u;

    pros_wait_registration_init_empty(&registration);
    if (pros_wait_registration_begin(&registration, thread, 0x7711u) != 0)
        return -1;
    for (uint32_t i = 0u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
        void *owner = (void *)(uintptr_t)(0x3000u + i * 16u);
        if (pros_wait_registration_attach(&registration, i + 1u, owner) != 0 ||
            !pros_wait_registration_consistent(&registration))
            return -1;
    }
    if (registration.link_count != PROS_WAIT_REGISTRATION_MAX_LINKS ||
        registration.references != PROS_WAIT_REGISTRATION_MAX_LINKS + 1u ||
        pros_wait_registration_attach(&registration, 0xFFFFu,
            (void *)(uintptr_t)0x9000u) == 0)
        return -1;

    for (uint32_t i = PROS_WAIT_REGISTRATION_MAX_LINKS; i > 0u; --i) {
        void *owner = (void *)(uintptr_t)(0x3000u + (i - 1u) * 16u);
        if (!pros_wait_registration_has_link(&registration, thread,
                0x7711u, i, owner) ||
            pros_wait_registration_detach(&registration, i, owner) != 0 ||
            !pros_wait_registration_consistent(&registration))
            return -1;
    }
    if (pros_wait_registration_retire(&registration) != 0 ||
        !pros_wait_registration_idle(&registration))
        return -1;
    return 0;
}

static int registration_terminal_guard_test(void)
{
    struct pros_wait_registration registration;
    struct pros_thread *thread = (struct pros_thread *)(uintptr_t)1u;

    pros_wait_registration_init_empty(&registration);
    if (pros_wait_registration_begin(&registration, thread, 0x7710u) != 0)
        return -1;

    /* Terminal transitions must not hide a corrupted reference invariant. */
    ++registration.references;
    if (pros_wait_registration_consistent(&registration) ||
        pros_wait_registration_abort(&registration) == 0 ||
        pros_wait_registration_retire(&registration) == 0)
        return -1;
    --registration.references;

    if (!pros_wait_registration_consistent(&registration) ||
        pros_wait_registration_abort(&registration) != 0 ||
        !pros_wait_registration_consistent(&registration) ||
        !pros_wait_registration_idle(&registration))
        return -1;
    return 0;
}

static int lifecycle_test(void)
{
    uint32_t state, outcome, winner;
    const uint64_t generation = 0xCAFEu;

    if (pros_wait_coordinator_init(&coordinator, generation, 3u) != 0 ||
        pros_wait_coordinator_claim(&coordinator, generation,
            PROS_WAIT_OUTCOME_SIGNALED, 0u) != 0 ||
        pros_wait_coordinator_arm(&coordinator, generation) == 0 ||
        pros_wait_coordinator_publish_link(&coordinator, generation) != 0 ||
        pros_wait_coordinator_publish_link(&coordinator, generation) != 0 ||
        pros_wait_coordinator_arm(&coordinator, generation) == 0 ||
        pros_wait_coordinator_publish_link(&coordinator, generation) != 0 ||
        pros_wait_coordinator_publish_link(&coordinator, generation) == 0 ||
        pros_wait_coordinator_arm(&coordinator, generation) != 0 ||
        pros_wait_coordinator_claim(&coordinator, generation,
            PROS_WAIT_OUTCOME_SIGNALED, 2u) != 1 ||
        pros_wait_coordinator_claim(&coordinator, generation,
            PROS_WAIT_OUTCOME_TIMED_OUT, PROS_WAIT_WINNER_NONE) != 0 ||
        pros_wait_coordinator_begin_drain(&coordinator, generation) != 0 ||
        pros_wait_coordinator_retire(&coordinator, generation) == 0 ||
        pros_wait_coordinator_detach_link(&coordinator, generation) != 0 ||
        pros_wait_coordinator_detach_link(&coordinator, generation) != 0 ||
        pros_wait_coordinator_detach_link(&coordinator, generation) != 0 ||
        pros_wait_coordinator_detach_link(&coordinator, generation) == 0 ||
        pros_wait_coordinator_retire(&coordinator, generation) != 0 ||
        pros_wait_coordinator_read(&coordinator, generation, &state,
                                   &outcome, &winner) != 0 ||
        state != PROS_WAIT_COORDINATOR_RETIRED ||
        outcome != PROS_WAIT_OUTCOME_SIGNALED || winner != 2u ||
        pros_wait_coordinator_claim(&coordinator, generation + 1u,
            PROS_WAIT_OUTCOME_CANCELLED, PROS_WAIT_WINNER_NONE) != -1)
        return -1;
    return 0;
}

static int partial_arming_abort_test(void)
{
    uint32_t state, outcome, winner;
    const uint64_t generation = 0xBEEFu;
    if (pros_wait_coordinator_init(&coordinator, generation, 3u) != 0 ||
        pros_wait_coordinator_publish_link(&coordinator, generation) != 0 ||
        pros_wait_coordinator_abort_arming(&coordinator, generation) != 0 ||
        pros_wait_coordinator_publish_link(&coordinator, generation) == 0 ||
        pros_wait_coordinator_arm(&coordinator, generation) == 0 ||
        pros_wait_coordinator_claim(&coordinator, generation,
            PROS_WAIT_OUTCOME_SIGNALED, 0u) != 0 ||
        pros_wait_coordinator_detach_link(&coordinator, generation) != 0 ||
        pros_wait_coordinator_detach_link(&coordinator, generation) == 0 ||
        pros_wait_coordinator_retire(&coordinator, generation) != 0 ||
        pros_wait_coordinator_read(&coordinator, generation, &state,
                                   &outcome, &winner) != 0 ||
        state != PROS_WAIT_COORDINATOR_RETIRED ||
        outcome != PROS_WAIT_OUTCOME_NONE ||
        winner != PROS_WAIT_WINNER_NONE)
        return -1;
    return 0;
}

static int empty_arming_abort_test(void)
{
    uint32_t state, outcome, winner;
    const uint64_t generation = 0xABCDu;
    if (pros_wait_coordinator_init(&coordinator, generation, 2u) != 0 ||
        pros_wait_coordinator_abort_arming(&coordinator, generation + 1u) == 0 ||
        pros_wait_coordinator_abort_arming(&coordinator, generation) != 0 ||
        pros_wait_coordinator_abort_arming(&coordinator, generation) == 0 ||
        pros_wait_coordinator_publish_link(&coordinator, generation) == 0 ||
        pros_wait_coordinator_arm(&coordinator, generation) == 0 ||
        pros_wait_coordinator_claim(&coordinator, generation,
            PROS_WAIT_OUTCOME_CANCELLED, PROS_WAIT_WINNER_NONE) != 0 ||
        pros_wait_coordinator_detach_link(&coordinator, generation) == 0 ||
        pros_wait_coordinator_retire(&coordinator, generation) != 0 ||
        pros_wait_coordinator_read(&coordinator, generation, &state,
                                   &outcome, &winner) != 0 ||
        state != PROS_WAIT_COORDINATOR_RETIRED ||
        outcome != PROS_WAIT_OUTCOME_NONE ||
        winner != PROS_WAIT_WINNER_NONE)
        return -1;
    return 0;
}

static int claim_race_test(void)
{
    pthread_t threads[CLAIMERS];
    struct contender args[CLAIMERS];

    if (pthread_barrier_init(&gate, 0, CLAIMERS + 1u) != 0)
        return -1;
    for (uint32_t i = 0u; i < CLAIMERS; ++i) {
        args[i].id = i;
        args[i].outcome = PROS_WAIT_OUTCOME_SIGNALED + i;
        if (pthread_create(&threads[i], 0, claim_worker, &args[i]) != 0) {
            fputs("coordinator race: pthread_create failed\n", stderr);
            exit(1);
        }
    }

    for (uint32_t round = 0u; round < ROUNDS; ++round) {
        uint32_t winners = 0u, state, outcome, winner;
        if (pros_wait_coordinator_init(&coordinator,
                                       (uint64_t)round + 1u, 1u) != 0 ||
            pros_wait_coordinator_publish_link(&coordinator,
                                                (uint64_t)round + 1u) != 0 ||
            pros_wait_coordinator_arm(&coordinator,
                                      (uint64_t)round + 1u) != 0 ||
            !barrier_ok() || !barrier_ok()) {
            fputs("coordinator race: setup/barrier failed\n", stderr);
            exit(1);
        }
        for (uint32_t i = 0u; i < CLAIMERS; ++i) {
            if (results[i] == 1)
                ++winners;
            else if (results[i] != 0) {
                fputs("coordinator race: invalid claim result\n", stderr);
                exit(1);
            }
        }
        if (winners != 1u ||
            pros_wait_coordinator_read(&coordinator, (uint64_t)round + 1u,
                &state, &outcome, &winner) != 0 ||
            state != PROS_WAIT_COORDINATOR_COMPLETED ||
            outcome < PROS_WAIT_OUTCOME_SIGNALED ||
            outcome >= PROS_WAIT_OUTCOME_SIGNALED + CLAIMERS ||
            winner >= CLAIMERS ||
            outcome != PROS_WAIT_OUTCOME_SIGNALED + winner) {
            fputs("coordinator race: exactly-one-winner invariant failed\n",
                  stderr);
            exit(1);
        }
    }

    for (uint32_t i = 0u; i < CLAIMERS; ++i) {
        if (pthread_join(threads[i], 0) != 0)
            return -1;
    }
    pthread_barrier_destroy(&gate);
    return 0;
}

int main(void)
{
    if (registration_consistency_test() != 0 ||
        registration_capacity_test() != 0 ||
        registration_terminal_guard_test() != 0 || lifecycle_test() != 0 ||
        partial_arming_abort_test() != 0 ||
        empty_arming_abort_test() != 0 || claim_race_test() != 0) {
        fputs("wait coordinator lifecycle: FAIL\n", stderr);
        return 1;
    }
    puts("wait registration: generation, owner, kind, refcount, duplicate-link, zero-slot, 65-link capacity and terminal-transition invariants PASS");
    printf("wait coordinator lifecycle: ARMING/PENDING/COMPLETED/DRAINING/RETIRED and partial/empty-abort invariants PASS\n");
    printf("wait coordinator race: %u rounds, %u competing completion sources: PASS\n",
           ROUNDS, CLAIMERS);
    return 0;
}
