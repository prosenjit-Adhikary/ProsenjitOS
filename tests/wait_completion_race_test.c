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
 * Host model for the post-owner-unlock worker notification contract.
 * This deliberately tests the queue/event protocol only; it is not the
 * production kernel worker or an SMP-safety claim.
 */
#define HANDOFF_QUEUE_CAPACITY 2u

struct handoff_model {
    pthread_mutex_t owner_lock;
    pthread_mutex_t queue_lock;
    pthread_cond_t event_cv;
    uint64_t queued[HANDOFF_QUEUE_CAPACITY];
    uint32_t queued_count;
    uint64_t reserved_generation;
    uint32_t reserved_pin;
    uint32_t notification_pending;
    uint32_t event_signaled;
    uint32_t notification_while_owner_locked;
};

static struct handoff_model handoff = {
    PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_COND_INITIALIZER,
    {0u, 0u}, 0u, 0u, 0u, 0u, 0u, 0u
};

static int handoff_owner_is_unlocked(void)
{
    int rc = pthread_mutex_trylock(&handoff.owner_lock);
    if (rc != 0)
        return 0;
    pthread_mutex_unlock(&handoff.owner_lock);
    return 1;
}

static void handoff_post_unlock_notify(void)
{
    if (!handoff_owner_is_unlocked()) {
        handoff.notification_while_owner_locked = 1u;
        return;
    }
    pthread_mutex_lock(&handoff.owner_lock);
    uint32_t pending = handoff.notification_pending;
    handoff.notification_pending = 0u;
    pthread_mutex_unlock(&handoff.owner_lock);
    if (!pending)
        return;

    pthread_mutex_lock(&handoff.queue_lock);
    handoff.event_signaled = 1u; /* Persistent/manual-reset notification. */
    pthread_cond_broadcast(&handoff.event_cv);
    pthread_mutex_unlock(&handoff.queue_lock);
}

static int handoff_publish_under_owner(uint64_t generation)
{
    int result = 0;
    pthread_mutex_lock(&handoff.owner_lock);
    pthread_mutex_lock(&handoff.queue_lock);
    for (uint32_t i = 0u; i < handoff.queued_count; ++i) {
        if (handoff.queued[i] == generation) {
            handoff.notification_pending = 1u;
            pthread_mutex_unlock(&handoff.queue_lock);
            pthread_mutex_unlock(&handoff.owner_lock);
            handoff_post_unlock_notify();
            return 0; /* One token per generation; duplicate coalesced. */
        }
    }
    if (handoff.queued_count < HANDOFF_QUEUE_CAPACITY) {
        handoff.queued[handoff.queued_count++] = generation;
    } else if (handoff.reserved_generation == 0u) {
        handoff.reserved_generation = generation;
        handoff.reserved_pin = 1u; /* Queue-full never drops lifetime pin. */
        result = 1;
    } else {
        pthread_mutex_unlock(&handoff.queue_lock);
        pthread_mutex_unlock(&handoff.owner_lock);
        return -1;
    }
    handoff.notification_pending = 1u;
    pthread_mutex_unlock(&handoff.queue_lock);
    pthread_mutex_unlock(&handoff.owner_lock);
    handoff_post_unlock_notify();
    return result;
}

static int handoff_retry_reserved(void)
{
    pthread_mutex_lock(&handoff.queue_lock);
    if (!handoff.reserved_pin || handoff.reserved_generation == 0u ||
        handoff.queued_count >= HANDOFF_QUEUE_CAPACITY) {
        pthread_mutex_unlock(&handoff.queue_lock);
        return 0;
    }
    handoff.queued[handoff.queued_count++] = handoff.reserved_generation;
    handoff.reserved_generation = 0u;
    /* Pin follows the token until worker completion. */
    pthread_mutex_unlock(&handoff.queue_lock);
    pthread_mutex_lock(&handoff.queue_lock);
    handoff.event_signaled = 1u;
    pthread_cond_broadcast(&handoff.event_cv);
    pthread_mutex_unlock(&handoff.queue_lock);
    return 1;
}

static uint64_t handoff_worker_take(void)
{
    pthread_mutex_lock(&handoff.queue_lock);
    uint64_t generation = 0u;
    if (handoff.queued_count != 0u) {
        generation = handoff.queued[0];
        for (uint32_t i = 1u; i < handoff.queued_count; ++i)
            handoff.queued[i - 1u] = handoff.queued[i];
        handoff.queued[--handoff.queued_count] = 0u;
    }
    if (handoff.queued_count == 0u && handoff.reserved_pin == 0u)
        handoff.event_signaled = 0u;
    pthread_mutex_unlock(&handoff.queue_lock);
    return generation;
}

static void *handoff_waiter(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&handoff.queue_lock);
    while (!handoff.event_signaled)
        pthread_cond_wait(&handoff.event_cv, &handoff.queue_lock);
    pthread_mutex_unlock(&handoff.queue_lock);
    return 0;
}

static int post_unlock_handoff_test(void)
{
    pthread_t waiter;
    memset(handoff.queued, 0, sizeof(handoff.queued));
    handoff.queued_count = 0u;
    handoff.reserved_generation = 0u;
    handoff.reserved_pin = 0u;
    handoff.notification_pending = 0u;
    handoff.event_signaled = 0u;
    handoff.notification_while_owner_locked = 0u;

    /* Producer publication is owner-locked; notification is post-unlock. */
    if (handoff_publish_under_owner(0xA101u) != 0 ||
        handoff.notification_while_owner_locked ||
        !handoff.event_signaled || handoff.queued_count != 1u)
        return -1;

    /* Repeated publication and notification coalesce to one token. */
    handoff_post_unlock_notify();
    if (handoff_publish_under_owner(0xA101u) != 0 ||
        handoff.queued_count != 1u || !handoff.event_signaled)
        return -1;

    /* Empty/reset followed by park cannot lose a later persistent signal. */
    if (handoff_worker_take() != 0xA101u || handoff.event_signaled)
        return -1;
    if (pthread_create(&waiter, 0, handoff_waiter, 0) != 0)
        return -1;
    if (handoff_publish_under_owner(0xA102u) != 0 ||
        pthread_join(waiter, 0) != 0 || !handoff.event_signaled)
        return -1;

    /* Saturation retains a pinned reservation and retries after space opens. */
    if (handoff_publish_under_owner(0xA103u) != 0 ||
        handoff_publish_under_owner(0xA104u) != 1 ||
        !handoff.reserved_pin || handoff.reserved_generation != 0xA104u)
        return -1;
    if (handoff_worker_take() != 0xA102u ||
        handoff_retry_reserved() != 1 ||
        handoff.queued_count != HANDOFF_QUEUE_CAPACITY ||
        !handoff.reserved_pin || handoff.reserved_generation != 0u)
        return -1;
    if (handoff_worker_take() != 0xA103u ||
        handoff_worker_take() != 0xA104u)
        return -1;
    handoff.reserved_pin = 0u;
    if (handoff.queued_count != 0u || handoff.notification_while_owner_locked)
        return -1;

    puts("post-owner-unlock handoff model: coalescing, persistent notify, park race, saturation/retry: PASS");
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
        fputs("post-owner-unlock handoff model: FAIL\\n", stderr);
        return 1;
    }

    printf("wait-completion race: %u rounds, %u competing terminal sources: PASS\n",
           ROUNDS, CONTENDERS);
    printf("wait-set race: %u rounds of concurrent WaitAny/WaitAll signal-timeout arbitration: PASS\n",
           ROUNDS);
    puts("wait-set capacity: 64 objects, winner index 63, and 65 registration links (including timeout): PASS");
    return 0;
}
