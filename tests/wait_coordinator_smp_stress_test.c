#define _XOPEN_SOURCE 700
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "wait_completion.h"

#define ROUNDS 5000u
#define OWNER_LINKS 3u
#define ACTORS (OWNER_LINKS + 1u)

struct stress_context {
    struct pros_wait_coordinator coordinator;
    pthread_barrier_t phase;
    int publish_result[OWNER_LINKS];
    int claim_result[ACTORS];
    int detach_result[OWNER_LINKS];
};

struct actor_arg {
    struct stress_context *context;
    uint32_t id;
};

static int barrier_ok(pthread_barrier_t *barrier)
{
    int rc = pthread_barrier_wait(barrier);
    return rc == 0 || rc == PTHREAD_BARRIER_SERIAL_THREAD;
}

static void *actor_main(void *opaque)
{
    struct actor_arg *arg = opaque;
    struct stress_context *ctx = arg->context;
    const uint32_t id = arg->id;

    for (uint32_t round = 0u; round < ROUNDS; ++round) {
        if (!barrier_ok(&ctx->phase))
            return (void *)(uintptr_t)1u;

        if (id < OWNER_LINKS) {
            ctx->publish_result[id] = pros_wait_coordinator_publish_link(
                &ctx->coordinator, (uint64_t)round + 1u);
        }

        if (!barrier_ok(&ctx->phase) || !barrier_ok(&ctx->phase))
            return (void *)(uintptr_t)1u;

        ctx->claim_result[id] = pros_wait_coordinator_claim(
            &ctx->coordinator, (uint64_t)round + 1u,
            id < OWNER_LINKS ? PROS_WAIT_OUTCOME_SIGNALED
                             : PROS_WAIT_OUTCOME_TIMED_OUT,
            id < OWNER_LINKS ? id : PROS_WAIT_WINNER_NONE);

        if (!barrier_ok(&ctx->phase) || !barrier_ok(&ctx->phase))
            return (void *)(uintptr_t)1u;

        if (id < OWNER_LINKS) {
            ctx->detach_result[id] = pros_wait_coordinator_detach_link(
                &ctx->coordinator, (uint64_t)round + 1u);
        }

        if (!barrier_ok(&ctx->phase))
            return (void *)(uintptr_t)1u;
    }
    return 0;
}

int main(void)
{
    struct stress_context ctx = {0};
    pthread_t threads[ACTORS];
    struct actor_arg args[ACTORS];

    if (pthread_barrier_init(&ctx.phase, 0, ACTORS + 1u) != 0) {
        fputs("wait coordinator SMP stress: barrier init failed\n", stderr);
        return 1;
    }

    for (uint32_t i = 0u; i < ACTORS; ++i) {
        args[i] = (struct actor_arg){ &ctx, i };
        if (pthread_create(&threads[i], 0, actor_main, &args[i]) != 0) {
            fputs("wait coordinator SMP stress: thread creation failed\n", stderr);
            return 1;
        }
    }

    for (uint32_t round = 0u; round < ROUNDS; ++round) {
        uint32_t state = PROS_WAIT_COORDINATOR_EMPTY;
        uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
        uint32_t winner = PROS_WAIT_WINNER_NONE;
        uint32_t winners = 0u;

        for (uint32_t i = 0u; i < OWNER_LINKS; ++i) {
            ctx.publish_result[i] = -99;
            ctx.detach_result[i] = -99;
        }
        for (uint32_t i = 0u; i < ACTORS; ++i)
            ctx.claim_result[i] = -99;

        if (pros_wait_coordinator_init(&ctx.coordinator,
                (uint64_t)round + 1u, OWNER_LINKS) != 0 ||
            !barrier_ok(&ctx.phase) || !barrier_ok(&ctx.phase)) {
            fputs("wait coordinator SMP stress: publication phase failed\n", stderr);
            return 1;
        }

        for (uint32_t i = 0u; i < OWNER_LINKS; ++i) {
            if (ctx.publish_result[i] != 0) {
                fputs("wait coordinator SMP stress: concurrent publish failed\n", stderr);
                return 1;
            }
        }
        if (pros_wait_coordinator_arm(&ctx.coordinator,
                (uint64_t)round + 1u) != 0 ||
            !barrier_ok(&ctx.phase) || !barrier_ok(&ctx.phase)) {
            fputs("wait coordinator SMP stress: arm/claim phase failed\n", stderr);
            return 1;
        }

        for (uint32_t i = 0u; i < ACTORS; ++i) {
            if (ctx.claim_result[i] == 1)
                ++winners;
            else if (ctx.claim_result[i] != 0) {
                fputs("wait coordinator SMP stress: invalid claim result\n", stderr);
                return 1;
            }
        }
        if (winners != 1u ||
            pros_wait_coordinator_read(&ctx.coordinator,
                (uint64_t)round + 1u, &state, &outcome, &winner) != 0 ||
            state != PROS_WAIT_COORDINATOR_COMPLETED ||
            !((outcome == PROS_WAIT_OUTCOME_TIMED_OUT &&
               winner == PROS_WAIT_WINNER_NONE) ||
              (outcome == PROS_WAIT_OUTCOME_SIGNALED &&
               winner < OWNER_LINKS)) ||
            pros_wait_coordinator_begin_drain(&ctx.coordinator,
                (uint64_t)round + 1u) != 0) {
            fputs("wait coordinator SMP stress: single-winner arbitration failed\n", stderr);
            return 1;
        }

        if (!barrier_ok(&ctx.phase) || !barrier_ok(&ctx.phase)) {
            fputs("wait coordinator SMP stress: detach phase failed\n", stderr);
            return 1;
        }
        for (uint32_t i = 0u; i < OWNER_LINKS; ++i) {
            if (ctx.detach_result[i] != 0) {
                fputs("wait coordinator SMP stress: concurrent detach failed\n", stderr);
                return 1;
            }
        }
        if (pros_wait_coordinator_detach_link(&ctx.coordinator,
                (uint64_t)round + 1u) == 0 ||
            pros_wait_coordinator_retire(&ctx.coordinator,
                (uint64_t)round + 1u) != 0 ||
            pros_wait_coordinator_read(&ctx.coordinator,
                (uint64_t)round + 1u, &state, &outcome, &winner) != 0 ||
            state != PROS_WAIT_COORDINATOR_RETIRED ||
            pros_wait_coordinator_claim(&ctx.coordinator,
                (uint64_t)round + 2u, PROS_WAIT_OUTCOME_CANCELLED,
                PROS_WAIT_WINNER_NONE) != -1) {
            fputs("wait coordinator SMP stress: retirement/stale-generation guard failed\n", stderr);
            return 1;
        }
    }

    for (uint32_t i = 0u; i < ACTORS; ++i) {
        void *result = 0;
        if (pthread_join(threads[i], &result) != 0 || result) {
            fputs("wait coordinator SMP stress: worker join failed\n", stderr);
            return 1;
        }
    }
    pthread_barrier_destroy(&ctx.phase);
    printf("wait coordinator SMP stress: %u rounds; concurrent multi-owner publish, signal/timeout arbitration, detach and retirement: PASS\n",
           ROUNDS);
    puts("Note: host pthread concurrency validates the coordinator lock; it does not prove AP boot, kernel SMP scheduling, or hardware memory-order correctness.");
    return 0;
}
