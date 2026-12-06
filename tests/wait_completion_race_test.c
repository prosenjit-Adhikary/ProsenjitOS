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
    return 1;
}
