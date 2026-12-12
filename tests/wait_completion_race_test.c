#define _XOPEN_SOURCE 700
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wait_completion.h"

#define ROUNDS 10000u
#define CONTENDERS 5u
#define WAIT_SET_OBJECTS 3u
#define WAIT_SET_ACTORS (WAIT_SET_OBJECTS + 1u)

static struct pros_wait_completion completion;
static pthread_barrier_t completion_gate;
static int completion_results[CONTENDERS];

struct completion_contender {
    uint32_t id;
    uint32_t outcome;
};

static int barrier_wait_ok(pthread_barrier_t *barrier)
{
    int rc = pthread_barrier_wait(barrier);
    return rc == 0 || rc == PTHREAD_BARRIER_SERIAL_THREAD;
}

static void *race_completion_claim(void *opaque)
{
    const struct completion_contender *arg = opaque;
    for (uint32_t round = 0; round < ROUNDS; ++round) {
        if (!barrier_wait_ok(&completion_gate))
            return (void *)(uintptr_t)1u;
        completion_results[arg->id] = pros_wait_completion_claim(
            &completion, arg->outcome,
            arg->outcome == PROS_WAIT_OUTCOME_SIGNALED
                ? arg->id : PROS_WAIT_WINNER_NONE);
        if (!barrier_wait_ok(&completion_gate))
            return (void *)(uintptr_t)1u;
    }
    return 0;
}

static struct pros_wait_set wait_set;
static pthread_barrier_t wait_set_gate;
static int wait_set_results[WAIT_SET_ACTORS];

struct wait_set_contender {
    uint32_t index;
};

static void *race_wait_set_terminal(void *opaque)
{
    const struct wait_set_contender *arg = opaque;
    for (uint32_t round = 0; round < ROUNDS; ++round) {
        if (!barrier_wait_ok(&wait_set_gate))
            return (void *)(uintptr_t)1u;
        if (arg->index < WAIT_SET_OBJECTS) {
            wait_set_results[arg->index] =
                pros_wait_set_signal(&wait_set, arg->index);
        } else {
            wait_set_results[arg->index] =
                pros_wait_set_finish(&wait_set, PROS_WAIT_OUTCOME_TIMED_OUT);
        }
        if (!barrier_wait_ok(&wait_set_gate))
            return (void *)(uintptr_t)1u;
    }
    return 0;
}

static int wait_set_race_test(void)
{
    pthread_t threads[WAIT_SET_ACTORS];
    struct wait_set_contender args[WAIT_SET_ACTORS];

    if (pthread_barrier_init(&wait_set_gate, 0, WAIT_SET_ACTORS + 1u) != 0)
        return -1;

    for (uint32_t i = 0; i < WAIT_SET_ACTORS; ++i) {
        args[i].index = i;
        if (pthread_create(&threads[i], 0, race_wait_set_terminal,
                           &args[i]) != 0) {
            fputs("wait-set race: thread creation failed\n", stderr);
            exit(1);
        }
    }

    for (uint32_t round = 0; round < ROUNDS; ++round) {
        uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
        uint32_t winner_index = PROS_WAIT_WINNER_NONE;
        uint32_t winners = 0u;
        uint32_t mode = (round & 1u) ? PROS_WAIT_SET_ANY : PROS_WAIT_SET_ALL;

        memset(wait_set_results, 0, sizeof(wait_set_results));
        if (pros_wait_set_init(&wait_set, (uint64_t)round + 100u,
                               WAIT_SET_OBJECTS, mode) != 0 ||
            !barrier_wait_ok(&wait_set_gate) ||
            !barrier_wait_ok(&wait_set_gate)) {
            fputs("wait-set race: setup/barrier failure\n", stderr);
            exit(1);
        }

        for (uint32_t i = 0; i < WAIT_SET_ACTORS; ++i) {
            if (wait_set_results[i] == 1)
                ++winners;
            else if (wait_set_results[i] != 0) {
                fputs("wait-set race: invalid contender result\n", stderr);
                exit(1);
            }
        }

        if (winners != 1u ||
            pros_wait_completion_read(&wait_set.completion, &outcome,
                                      &winner_index) != 1) {
            fputs("wait-set race: single-winner invariant failed\n", stderr);
            exit(1);
        }

        if (outcome == PROS_WAIT_OUTCOME_TIMED_OUT) {
            if (winner_index != PROS_WAIT_WINNER_NONE) {
                fputs("wait-set race: timeout winner index invalid\n", stderr);
                exit(1);
            }
        } else if (outcome == PROS_WAIT_OUTCOME_SIGNALED) {
            uint64_t mask = __atomic_load_n(&wait_set.signaled_mask,
                                             __ATOMIC_ACQUIRE);
            if (mode == PROS_WAIT_SET_ALL) {
                if (winner_index != PROS_WAIT_WINNER_NONE ||
                    mask != ((1ULL << WAIT_SET_OBJECTS) - 1ULL)) {
                    fputs("wait-set race: WaitAll completion invalid\n", stderr);
                    exit(1);
                }
            } else if (winner_index >= WAIT_SET_OBJECTS ||
                       (mask & (1ULL << winner_index)) == 0u) {
                fputs("wait-set race: WaitAny winner invalid\n", stderr);
                exit(1);
            }
        } else {
            fputs("wait-set race: unexpected terminal outcome\n", stderr);
            exit(1);
        }
    }

    for (uint32_t i = 0; i < WAIT_SET_ACTORS; ++i) {
        if (pthread_join(threads[i], 0) != 0) {
            fputs("wait-set race: thread join failed\n", stderr);
            return -1;
        }
    }
    pthread_barrier_destroy(&wait_set_gate);
    return 0;
}

static int wait_set_capacity_test(void)
{
    struct pros_wait_set set;
    uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
    uint32_t winner = PROS_WAIT_WINNER_NONE;
    uint64_t mask;

    if (PROS_WAIT_SET_MAX_OBJECTS != 64u ||
        PROS_WAIT_REGISTRATION_MAX_LINKS != 65u ||
        pros_wait_set_init(&set, 0x6401u, 65u, PROS_WAIT_SET_ANY) == 0 ||
        pros_wait_set_init(&set, 0x6402u, 64u, PROS_WAIT_SET_ANY) != 0 ||
        pros_wait_set_signal(&set, 63u) != 1 ||
        pros_wait_completion_read(&set.completion, &outcome, &winner) != 1 ||
        outcome != PROS_WAIT_OUTCOME_SIGNALED || winner != 63u)
        return -1;

    if (pros_wait_set_init(&set, 0x6403u, 64u, PROS_WAIT_SET_ALL) != 0)
        return -1;
    for (uint32_t i = 0u; i < 64u; ++i) {
        int rc = pros_wait_set_signal(&set, i);
        if (rc != (i == 63u ? 1 : 0))
            return -1;
    }
    if (pros_wait_completion_read(&set.completion, &outcome, &winner) != 1 ||
        outcome != PROS_WAIT_OUTCOME_SIGNALED ||
        winner != PROS_WAIT_WINNER_NONE)
        return -1;
    mask = __atomic_load_n(&set.signaled_mask, __ATOMIC_ACQUIRE);
    return mask == UINT64_MAX ? 0 : -1;
}


/*
 * Focused host test for the post-owner-unlock notification obligation.
 * Queue/park/saturation behavior is already covered by the coordinator
 * lifecycle model; this test isolates the owner-lock boundary only.
 */
struct owner_unlock_handoff_model {
    pthread_mutex_t owner_lock;
    uint32_t notification_pending;
    uint32_t worker_event_signaled;
    uint32_t notification_calls;
    uint32_t producer_marks;
    uint32_t violations;
};

static struct owner_unlock_handoff_model owner_unlock_model = {
    PTHREAD_MUTEX_INITIALIZER, 0u, 0u, 0u, 0u, 0u
};

/* Called by a wake producer while its EVENT/IPC owner lock is held. */
static int owner_unlock_mark_notification_locked(void)
{
    int rc = pthread_mutex_trylock(&owner_unlock_model.owner_lock);
    if (rc == 0) {
        pthread_mutex_unlock(&owner_unlock_model.owner_lock);
        ++owner_unlock_model.violations;
        return -1; /* The producer did not actually hold the owner lock. */
    }
    if (owner_unlock_model.worker_event_signaled) {
        ++owner_unlock_model.violations;
        return -1; /* Notification must not be issued inside this lock. */
    }
    owner_unlock_model.notification_pending = 1u;
    ++owner_unlock_model.producer_marks;
    return 0;
}

/* Called only by the outermost owner operation after releasing its lock. */
static int owner_unlock_drain_notification(void)
{
    int rc = pthread_mutex_trylock(&owner_unlock_model.owner_lock);
    if (rc != 0) {
        ++owner_unlock_model.violations;
        return -1;
    }
    pthread_mutex_unlock(&owner_unlock_model.owner_lock);

    if (pthread_mutex_lock(&owner_unlock_model.owner_lock) != 0)
        return -1;
    uint32_t pending = owner_unlock_model.notification_pending;
    owner_unlock_model.notification_pending = 0u;
    pthread_mutex_unlock(&owner_unlock_model.owner_lock);

    if (pending) {
        owner_unlock_model.worker_event_signaled = 1u;
        ++owner_unlock_model.notification_calls;
    }
    return 0;
}

static int post_unlock_handoff_test(void)
{
    owner_unlock_model.notification_pending = 0u;
    owner_unlock_model.worker_event_signaled = 0u;
    owner_unlock_model.notification_calls = 0u;
    owner_unlock_model.producer_marks = 0u;
    owner_unlock_model.violations = 0u;

    /* EVENT and IPC producers coalesce while one owner lock is held. */
    if (pthread_mutex_lock(&owner_unlock_model.owner_lock) != 0)
        return -1;
    int producer_rc =
        owner_unlock_mark_notification_locked() |
        owner_unlock_mark_notification_locked();
    if (producer_rc != 0 || owner_unlock_model.producer_marks != 2u ||
        owner_unlock_model.notification_pending != 1u ||
        owner_unlock_model.worker_event_signaled != 0u) {
        pthread_mutex_unlock(&owner_unlock_model.owner_lock);
        return -1;
    }
    pthread_mutex_unlock(&owner_unlock_model.owner_lock);

    /* Delayed post-unlock drain must deliver the coalesced persistent event. */
    if (owner_unlock_model.worker_event_signaled != 0u ||
        owner_unlock_model.notification_pending != 1u ||
        owner_unlock_drain_notification() != 0 ||
        owner_unlock_model.worker_event_signaled != 1u ||
        owner_unlock_model.notification_pending != 0u ||
        owner_unlock_model.notification_calls != 1u ||
        owner_unlock_model.violations != 0u)
        return -1;

    /* A duplicate drain with no pending obligation is harmless. */
    if (owner_unlock_drain_notification() != 0 ||
        owner_unlock_model.notification_calls != 1u ||
        owner_unlock_model.violations != 0u)
        return -1;

    puts("post-owner-unlock handoff: owner-lock deferral and coalesced notification: PASS");
    return 0;
}

int main(void)
{
    pthread_t threads[CONTENDERS];
    struct completion_contender args[CONTENDERS];

    if (pthread_barrier_init(&completion_gate, 0, CONTENDERS + 1u) != 0) {
        fputs("wait-completion race: barrier init failed\n", stderr);
        return 1;
    }

    for (uint32_t i = 0; i < CONTENDERS; ++i) {
        args[i].id = i;
        args[i].outcome = i + 1u;
        if (pthread_create(&threads[i], 0, race_completion_claim,
                           &args[i]) != 0) {
            fputs("wait-completion race: thread creation failed\n", stderr);
            exit(1);
        }
    }

    for (uint32_t round = 0; round < ROUNDS; ++round) {
        uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
        uint32_t winner_index = PROS_WAIT_WINNER_NONE;
        uint32_t winner_count = 0u;
        uint32_t winner_id = UINT32_MAX;

        memset(completion_results, 0, sizeof(completion_results));
        if (pros_wait_completion_init(&completion, (uint64_t)round + 1u) != 0 ||
            !barrier_wait_ok(&completion_gate) ||
            !barrier_wait_ok(&completion_gate)) {
            fputs("wait-completion race: setup/barrier failure\n", stderr);
            exit(1);
        }

        for (uint32_t i = 0; i < CONTENDERS; ++i) {
            if (completion_results[i] == 1) {
                ++winner_count;
                winner_id = i;
            } else if (completion_results[i] != 0) {
                fputs("wait-completion race: invalid contender result\n", stderr);
                exit(1);
            }
        }

        if (winner_count != 1u ||
            pros_wait_completion_read(&completion, &outcome,
                                      &winner_index) != 1 ||
            winner_index != (outcome == PROS_WAIT_OUTCOME_SIGNALED
                ? winner_id : PROS_WAIT_WINNER_NONE) ||
            outcome != winner_id + 1u) {
            fputs("wait-completion race: exactly-one-winner invariant failed\n",
                  stderr);
            exit(1);
        }
    }

    for (uint32_t i = 0; i < CONTENDERS; ++i) {
        if (pthread_join(threads[i], 0) != 0) {
            fputs("wait-completion race: thread join failed\n", stderr);
            return 1;
        }
    }
    pthread_barrier_destroy(&completion_gate);

    if (wait_set_race_test() != 0 || wait_set_capacity_test() != 0)
        return 1;

    if (post_unlock_handoff_test() != 0) {
        fputs("post-owner-unlock handoff: FAIL\n", stderr);
        return 1;
    }

    printf("wait-completion race: %u rounds, %u competing terminal sources: PASS\n",
           ROUNDS, CONTENDERS);
    printf("wait-set race: %u rounds of concurrent WaitAny/WaitAll signal-timeout arbitration: PASS\n",
           ROUNDS);
    puts("wait-set capacity: 64 objects, winner index 63, and 65 registration links (including timeout): PASS");
    return 0;
}
