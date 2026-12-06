#define _XOPEN_SOURCE 700
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wait_completion.h"

#define ROUNDS 10000u
#define CONTENDERS 5u

static struct pros_wait_completion completion;
static pthread_barrier_t gate;
static int results[CONTENDERS];

struct contender {
    uint32_t id;
    uint32_t outcome;
};

static void *race_claim(void *opaque)
{
    const struct contender *arg = opaque;
    for (uint32_t round = 0; round < ROUNDS; ++round) {
        int barrier_rc = pthread_barrier_wait(&gate);
        if (barrier_rc != 0 && barrier_rc != PTHREAD_BARRIER_SERIAL_THREAD)
            return (void *)(uintptr_t)1u;
        results[arg->id] = pros_wait_completion_claim(
            &completion, arg->outcome, arg->id);
        barrier_rc = pthread_barrier_wait(&gate);
        if (barrier_rc != 0 && barrier_rc != PTHREAD_BARRIER_SERIAL_THREAD)
            return (void *)(uintptr_t)1u;
    }
    return 0;
}


#define WAIT_SET_CONTENDERS 3u
#define WAIT_SET_ACTORS (WAIT_SET_CONTENDERS + 1u)

static struct pros_wait_set wait_set;
static pthread_barrier_t wait_set_gate;
static int wait_set_results[WAIT_SET_ACTORS];

struct wait_set_contender { uint32_t index; };

static void *race_wait_set_signal(void *opaque)
{
    const struct wait_set_contender *arg = opaque;
    for (uint32_t round = 0; round < ROUNDS; ++round) {
        int rc = pthread_barrier_wait(&wait_set_gate);
        if (rc != 0 && rc != PTHREAD_BARRIER_SERIAL_THREAD)
            return (void *)(uintptr_t)1u;
        wait_set_results[arg->index] =
            arg->index < WAIT_SET_CONTENDERS
                ? pros_wait_set_signal(&wait_set, arg->index)
                : pros_wait_set_finish(&wait_set,
                                       PROS_WAIT_OUTCOME_TIMED_OUT);
        rc = pthread_barrier_wait(&wait_set_gate);
        if (rc != 0 && rc != PTHREAD_BARRIER_SERIAL_THREAD)
            return (void *)(uintptr_t)1u;
    }
    return 0;
}

static int wait_set_race_test(void)
{
    pthread_t threads[WAIT_SET_ACTORS];
    struct wait_set_contender args[WAIT_SET_ACTORS];
    uint32_t created = 0u;
    if (pthread_barrier_init(&wait_set_gate, 0,
                             WAIT_SET_ACTORS + 1u) != 0)
        return -1;
    for (uint32_t i = 0; i < WAIT_SET_ACTORS; ++i) {
        args[i].index = i;
        if (pthread_create(&threads[i], 0, race_wait_set_signal,
                           &args[i]) != 0)
            goto cleanup;
        ++created;
    }
    for (uint32_t round = 0; round < ROUNDS; ++round) {
        uint32_t winners = 0u;
        uint32_t winner_index = PROS_WAIT_WINNER_NONE;
        uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
        uint32_t mode = (round & 1u) ? PROS_WAIT_SET_ANY : PROS_WAIT_SET_ALL;
        memset(wait_set_results, 0, sizeof(wait_set_results));
        if (pros_wait_set_init(&wait_set, (uint64_t)round + 100u,
                              WAIT_SET_CONTENDERS, mode) != 0)
            goto failed;
        int rc = pthread_barrier_wait(&wait_set_gate);
        if (rc != 0 && rc != PTHREAD_BARRIER_SERIAL_THREAD)
            goto failed;
        rc = pthread_barrier_wait(&wait_set_gate);
        if (rc != 0 && rc != PTHREAD_BARRIER_SERIAL_THREAD)
            goto failed;
        for (uint32_t i = 0; i < WAIT_SET_ACTORS; ++i) {
            if (wait_set_results[i] == 1) {
                ++winners;
                winner_index = i;
            } else if (wait_set_results[i] != 0) {
                goto failed;
            }
        }
        if (winners != 1u ||
            pros_wait_completion_read(&wait_set.completion,
                &outcome, &winner_index) != 1)
            goto failed;
        if (outcome == PROS_WAIT_OUTCOME_TIMED_OUT) {
            if (winner_index != PROS_WAIT_WINNER_NONE)
                goto failed;
        } else if (outcome == PROS_WAIT_OUTCOME_SIGNALED) {
            if (mode == PROS_WAIT_SET_ALL) {
                if (winner_index != PROS_WAIT_WINNER_NONE ||
                    __atomic_load_n(&wait_set.signaled_mask, __ATOMIC_ACQUIRE) !=
                        ((1u << WAIT_SET_CONTENDERS) - 1u))
                    goto failed;
            } else if (winner_index >= WAIT_SET_CONTENDERS ||
                       (wait_set.signaled_mask & (1u << winner_index)) == 0u) {
                goto failed;
            }
        } else {
            goto failed;
        }
    }
    for (uint32_t i = 0; i < created; ++i)
        if (pthread_join(threads[i], 0) != 0)
            goto failed;
    pthread_barrier_destroy(&wait_set_gate);
    return 0;
failed:
    fputs("wait-set race: aggregation invariant failed\\n", stderr);
cleanup:
    if (created == WAIT_SET_CONTENDERS)
        for (uint32_t i = 0; i < created; ++i)
            pthread_join(threads[i], 0);
    pthread_barrier_destroy(&wait_set_gate);
    return -1;
}

int main(void)
{
    pthread_t threads[CONTENDERS];
    struct contender args[CONTENDERS];
    uint32_t created = 0;

    if (pthread_barrier_init(&gate, 0, CONTENDERS + 1u) != 0) {
        fputs("wait-completion race: barrier init failed\n", stderr);
        return 1;
    }

    for (uint32_t i = 0; i < CONTENDERS; ++i) {
        args[i].id = i;
        args[i].outcome = i + 1u; /* signal, timeout, cancel, terminate, revoke */
        if (pthread_create(&threads[i], 0, race_claim, &args[i]) != 0) {
            fputs("wait-completion race: thread creation failed\n", stderr);
            goto cleanup;
        }
        ++created;
    }

    for (uint32_t round = 0; round < ROUNDS; ++round) {
        uint32_t winners = 0;
        uint32_t winner_id = UINT32_MAX;
        uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
        uint32_t winner_index = PROS_WAIT_WINNER_NONE;

        memset(results, 0, sizeof(results));
        if (pros_wait_completion_init(&completion, (uint64_t)round + 1u) != 0)
            goto failed;
        int barrier_rc = pthread_barrier_wait(&gate);
        if (barrier_rc != 0 && barrier_rc != PTHREAD_BARRIER_SERIAL_THREAD)
            goto failed;
        barrier_rc = pthread_barrier_wait(&gate);
        if (barrier_rc != 0 && barrier_rc != PTHREAD_BARRIER_SERIAL_THREAD)
            goto failed;

        for (uint32_t i = 0; i < CONTENDERS; ++i) {
            if (results[i] == 1) {
                ++winners;
                winner_id = i;
            } else if (results[i] != 0) {
                goto failed;
            }
        }
        if (winners != 1u ||
            pros_wait_completion_read(&completion, &outcome,
                                      &winner_index) != 1 ||
            winner_index != winner_id || outcome != winner_id + 1u)
            goto failed;
    }

    for (uint32_t i = 0; i < created; ++i) {
        if (pthread_join(threads[i], 0) != 0)
            goto failed;
    }
    pthread_barrier_destroy(&gate);
    printf("wait-completion race: %u rounds, %u competing terminal sources, exactly one winner per round: PASS\n",
           ROUNDS, CONTENDERS);
    return 0;

failed:
    fputs("wait-completion race: single-winner invariant failed\n", stderr);
cleanup:
    /* A partial thread-creation failure cannot safely release barrier waiters. */
    if (created == CONTENDERS) {
        for (uint32_t i = 0; i < created; ++i)
            pthread_join(threads[i], 0);
    }
    pthread_barrier_destroy(&gate);
    if (wait_set_race_test() != 0)
        return 1;
    printf("wait-set race: %u rounds alternating concurrent WaitAny/WaitAll signals: PASS\\n",
           ROUNDS);
    return 0;
}
