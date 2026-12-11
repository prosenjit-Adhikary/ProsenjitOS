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
            &coordinator, (uint64_t)i + 1u, arg->outcome,
            arg->outcome == PROS_WAIT_OUTCOME_SIGNALED
                ? arg->id : PROS_WAIT_WINNER_NONE);
        if (!barrier_ok())
            return (void *)(uintptr_t)1u;
    }
    return 0;
}

static int completion_winner_contract_test(void)
{
    struct pros_wait_completion completion;
    uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
    uint32_t winner = 0u;

    if (pros_wait_completion_init(&completion, 0xCC01u) != 0 ||
        pros_wait_completion_claim(&completion, PROS_WAIT_OUTCOME_SIGNALED,
                                   PROS_WAIT_SET_MAX_OBJECTS) != -1 ||
        pros_wait_completion_claim(&completion, PROS_WAIT_OUTCOME_TIMED_OUT,
                                   0u) != -1 ||
        pros_wait_completion_claim(&completion, PROS_WAIT_OUTCOME_CANCELLED,
                                   1u) != -1 ||
        pros_wait_completion_read(&completion, 0, 0) != 0 ||
        pros_wait_completion_claim(&completion, PROS_WAIT_OUTCOME_SIGNALED,
                                   PROS_WAIT_SET_MAX_OBJECTS - 1u) != 1 ||
        pros_wait_completion_read(&completion, &outcome, &winner) != 1 ||
        outcome != PROS_WAIT_OUTCOME_SIGNALED ||
        winner != PROS_WAIT_SET_MAX_OBJECTS - 1u)
        return -1;

    if (pros_wait_completion_init(&completion, 0xCC02u) != 0 ||
        pros_wait_completion_claim(&completion, PROS_WAIT_OUTCOME_SIGNALED,
                                   PROS_WAIT_WINNER_NONE) != 1 ||
        pros_wait_completion_read(&completion, &outcome, &winner) != 1 ||
        outcome != PROS_WAIT_OUTCOME_SIGNALED ||
        winner != PROS_WAIT_WINNER_NONE)
        return -1;

    if (pros_wait_completion_init(&completion, 0xCC03u) != 0 ||
        pros_wait_completion_claim(&completion, PROS_WAIT_OUTCOME_TIMED_OUT,
                                   PROS_WAIT_WINNER_NONE) != 1)
        return -1;
    completion.winner_index = 0u;
    if (pros_wait_completion_read(&completion, 0, 0) != -1)
        return -1;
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

static const struct pros_wait_owner_ops test_event_owner_ops;

static int registration_wait_mode_test(void)
{
    struct pros_wait_registration registration;
    struct pros_thread *thread = (struct pros_thread *)(uintptr_t)1u;
    void *event_a = (void *)(uintptr_t)0xA800u;
    void *event_b = (void *)(uintptr_t)0xA900u;

    /* Two object links, no deadline: production WaitAll metadata. */
    pros_wait_registration_init_empty(&registration);
    if (pros_wait_registration_begin_coordinated(
            &registration, thread, 0x7780u, 2u) != 0 ||
        pros_wait_registration_set_wait_set(&registration, 0x7780u,
            2u, PROS_WAIT_SET_ALL) != 0 ||
        registration.wait_mode != PROS_WAIT_SET_ALL ||
        registration.wait_object_count != 2u ||
        !pros_wait_registration_consistent(&registration))
        return -1;

    /* One extra link is permitted only for the deadline owner. */
    pros_wait_registration_init_empty(&registration);
    if (pros_wait_registration_begin_coordinated(
            &registration, thread, 0x7781u, 3u) != 0 ||
        pros_wait_registration_set_wait_set(&registration, 0x7781u,
            2u, PROS_WAIT_SET_ALL) != 0 ||
        registration.wait_mode != PROS_WAIT_SET_ALL ||
        registration.wait_object_count != 2u ||
        !pros_wait_registration_consistent(&registration))
        return -1;

    /* A mismatched expected-link count must fail closed. */
    pros_wait_registration_init_empty(&registration);
    if (pros_wait_registration_begin_coordinated(
            &registration, thread, 0x7782u, 1u) != 0 ||
        pros_wait_registration_set_wait_set(&registration, 0x7782u,
            2u, PROS_WAIT_SET_ALL) == 0 ||
        registration.wait_mode != PROS_WAIT_SET_ANY ||
        registration.wait_object_count != 0u)
        return -1;

    /* WaitAny accepts multi-object registrations but records no all-count. */
    pros_wait_registration_init_empty(&registration);
    if (pros_wait_registration_begin_coordinated(
            &registration, thread, 0x7783u, 3u) != 0 ||
        pros_wait_registration_set_wait_set(&registration, 0x7783u,
            2u, PROS_WAIT_SET_ANY) != 0 ||
        registration.wait_mode != PROS_WAIT_SET_ANY ||
        registration.wait_object_count != 0u ||
        !pros_wait_registration_consistent(&registration))
        return -1;

    /* The mode becomes immutable once any owner link is attached. */
    pros_wait_registration_init_empty(&registration);
    if (pros_wait_registration_begin_coordinated(
            &registration, thread, 0x7784u, 2u) != 0 ||
        pros_wait_registration_set_wait_set(&registration, 0x7784u,
            2u, PROS_WAIT_SET_ALL) != 0 ||
        pros_wait_registration_attach_with_ops(&registration, 2u, event_a,
            &test_event_owner_ops) != 0 ||
        pros_wait_registration_set_wait_set(&registration, 0x7784u,
            2u, PROS_WAIT_SET_ANY) == 0 ||
        registration.wait_mode != PROS_WAIT_SET_ALL ||
        registration.wait_object_count != 2u ||
        !pros_wait_registration_consistent(&registration))
        return -1;
    (void)event_b;
    return 0;
}

static uint32_t test_owner_retain_count;
static uint32_t test_owner_release_count;
static uint8_t test_owner_fail_publish;
static uint32_t test_owner_lock_depth;

static int test_owner_lock(void *owner, uint64_t *lock_token)
{
    if (!owner || !lock_token || test_owner_lock_depth != 0u)
        return -1;
    *lock_token = 0x20u;
    test_owner_lock_depth = 1u;
    return 0;
}

static void test_owner_unlock(void *owner, uint64_t lock_token)
{
    if (!owner || lock_token != 0x20u || test_owner_lock_depth != 1u) {
        test_owner_lock_depth = UINT32_MAX;
        return;
    }
    test_owner_lock_depth = 0u;
}

static int test_owner_retain(void *owner)
{
    if (!owner) return -1;
    ++test_owner_retain_count;
    return 0;
}

static int test_owner_release(void *owner)
{
    if (!owner) return -1;
    ++test_owner_release_count;
    return 0;
}

static int test_owner_publish_locked(struct pros_wait_registration_link *link)
{
    if (test_owner_fail_publish) {
        test_owner_fail_publish = 0u;
        return -1;
    }
    return link && link->owner ? 0 : -1;
}

static int test_owner_validate_locked(
    const struct pros_wait_registration_link *link)
{
    return link && link->owner ? 0 : -1;
}
static int test_owner_claim_locked(
    struct pros_wait_registration_link *link, uint32_t outcome)
{
    if (test_owner_validate_locked(link) != 0)
        return -1;
    return pros_wait_registration_claim_link(link, outcome);
}

static int test_owner_retry(struct pros_wait_registration_link *link)
{
    return link && link->owner ? 0 : -1;
}

static int test_owner_recheck_locked(
    struct pros_wait_registration_link *link)
{
    return link && link->owner ? 0 : -1;
}

static int test_owner_preflight_cancel(
    struct pros_wait_registration_link *link)
{
    return link && link->owner ? 0 : -1;
}

static int test_owner_detach_locked(struct pros_wait_registration_link *link)
{
    return link && link->owner ? 0 : -1;
}

static int test_owner_cancel_locked(struct pros_wait_registration_link *link)
{
    return link && link->owner ? 0 : -1;
}

static const struct pros_wait_owner_ops test_event_owner_ops = {
    .kind = 2u,
    .retain_owner = test_owner_retain,
    .release_owner = test_owner_release,
    .publish_locked = test_owner_publish_locked,
    .validate_locked = test_owner_validate_locked,
    .claim_locked = test_owner_claim_locked,
    .recheck_locked = test_owner_recheck_locked,
    .retry = test_owner_retry,
    .preflight_cancel = test_owner_preflight_cancel,
    .detach_locked = test_owner_detach_locked,
    .cancel_locked = test_owner_cancel_locked,
    .lock_owner = test_owner_lock,
    .unlock_owner = test_owner_unlock,
};

static const struct pros_wait_owner_ops test_ipc_owner_ops = {
    .kind = 1u,
    .retain_owner = test_owner_retain,
    .release_owner = test_owner_release,
    .publish_locked = test_owner_publish_locked,
    .validate_locked = test_owner_validate_locked,
    .claim_locked = test_owner_claim_locked,
    .recheck_locked = test_owner_recheck_locked,
    .retry = test_owner_retry,
    .preflight_cancel = test_owner_preflight_cancel,
    .detach_locked = test_owner_detach_locked,
    .cancel_locked = test_owner_cancel_locked,
    .lock_owner = test_owner_lock,
    .unlock_owner = test_owner_unlock,
};

static int registration_owner_ops_test(void)
{
    struct pros_wait_registration registration;
    struct pros_thread *thread = (struct pros_thread *)(uintptr_t)1u;
    void *event = (void *)(uintptr_t)0xA000u;
    void *channel = (void *)(uintptr_t)0xB000u;
    struct pros_wait_registration_link *event_link;
    struct pros_wait_registration_link *ipc_link;
    uint32_t refs;

    pros_wait_registration_init_empty(&registration);
    if (pros_wait_registration_begin(&registration, thread, 0x7720u) != 0 ||
        pros_wait_registration_attach_with_ops(&registration, 2u, event,
            &test_event_owner_ops) != 0)
        {
            fprintf(stderr, "registration_owner_ops_test: failure checkpoint 1\n");
            return -1;
        }
    event_link = pros_wait_registration_find_link(&registration, 2u, event);
    test_owner_retain_count = 0u;
    test_owner_release_count = 0u;
    test_owner_lock_depth = 0u;
    uint64_t owner_lock_token = 0u;
    if (!event_link || event_link->ops != &test_event_owner_ops ||
        event_link->ops->lock_owner(event_link->owner,
                                    &owner_lock_token) != 0 ||
        test_owner_lock_depth != 1u)
        return -1;
    event_link->ops->unlock_owner(event_link->owner, owner_lock_token);
    if (test_owner_lock_depth != 0u)
        return -1;
    if (!event_link || event_link->ops != &test_event_owner_ops ||
        !pros_wait_owner_ops_valid(event_link->ops, 2u) ||
        event_link->ops->lock_owner(event_link->owner,
                                    &owner_lock_token) != 0 ||
        event_link->ops->retain_owner(event_link->owner) != 0 ||
        event_link->ops->release_owner(event_link->owner) != 0 ||
        test_owner_lock_depth != 1u ||
        test_owner_retain_count != 1u || test_owner_release_count != 1u) {
        fprintf(stderr, "registration_owner_ops_test: owner lock checkpoint\n");
        return -1;
    }
    event_link->ops->unlock_owner(event_link->owner, owner_lock_token);
    if (test_owner_lock_depth != 0u ||
        event_link->ops->publish_locked(event_link) != 0 ||
        event_link->ops->validate_locked(event_link) != 0 ||
        event_link->ops->retry(event_link) != 0 ||
        event_link->ops->preflight_cancel(event_link) != 0 ||
        event_link->ops->detach_locked(event_link) != 0 ||
        event_link->ops->cancel_locked(event_link) != 0 ||
        event_link->ops->claim_locked(event_link,
            PROS_WAIT_OUTCOME_SIGNALED) != -1)
        {
            fprintf(stderr, "registration_owner_ops_test: failure checkpoint 2\n");
            return -1;
        }

    refs = registration.references;
    {
        struct pros_wait_owner_ops incomplete_ops = test_event_owner_ops;
        incomplete_ops.release_owner = 0;
        incomplete_ops.claim_locked = 0;
        incomplete_ops.lock_owner = 0;
        incomplete_ops.unlock_owner = 0;
        if (pros_wait_owner_ops_valid(&incomplete_ops, 2u) ||
            pros_wait_registration_attach_with_ops(&registration, 1u, channel,
                &incomplete_ops) == 0 ||
            registration.references != refs ||
            registration.link_count != 1u)
            {
                fprintf(stderr, "registration_owner_ops_test: failure checkpoint 3\n");
                return -1;
            }
    }
    if (pros_wait_registration_attach_with_ops(&registration, 1u, channel,
            &test_event_owner_ops) == 0 ||
        registration.references != refs ||
        registration.link_count != 1u)
        {
            fprintf(stderr, "registration_owner_ops_test: failure checkpoint 4\n");
            return -1;
        }
    if (pros_wait_registration_attach_with_ops(&registration, 1u, channel,
            &test_ipc_owner_ops) != 0)
        {
            fprintf(stderr, "registration_owner_ops_test: failure checkpoint 5\n");
            return -1;
        }
    ipc_link = pros_wait_registration_find_link(&registration, 1u, channel);
    if (!ipc_link || ipc_link->ops != &test_ipc_owner_ops ||
        !pros_wait_owner_ops_valid(ipc_link->ops, 1u) ||
        !pros_wait_registration_consistent(&registration))
        {
            fprintf(stderr, "registration_owner_ops_test: failure checkpoint 6\n");
            return -1;
        }

    /* Corrupting a published link's trusted table must fail closed. */
    event_link->ops = &test_ipc_owner_ops;
    if (pros_wait_registration_consistent(&registration))
        {
            fprintf(stderr, "registration_owner_ops_test: failure checkpoint 7\n");
            return -1;
        }
    event_link->ops = &test_event_owner_ops;
    if (!pros_wait_registration_consistent(&registration))
        {
            fprintf(stderr, "registration_owner_ops_test: failure checkpoint 8\n");
            return -1;
        }

    if (pros_wait_registration_detach(&registration, 1u, channel) != 0 ||
        ipc_link->ops != 0 ||
        pros_wait_registration_detach(&registration, 2u, event) != 0 ||
        event_link->ops != 0 ||
        !pros_wait_registration_consistent(&registration) ||
        pros_wait_registration_retire(&registration) != 0 ||
        !pros_wait_registration_idle(&registration) ||
        pros_wait_registration_reset(&registration) != 0 ||
        !pros_wait_registration_consistent(&registration))
        {
            fprintf(stderr, "registration_owner_ops_test: failure checkpoint 9\n");
            return -1;
        }
    return 0;
}

static int registration_link_claim_test(void)
{
    struct pros_wait_registration registration;
    struct pros_thread *thread = (struct pros_thread *)(uintptr_t)1u;
    void *event = (void *)(uintptr_t)0xA100u;
    void *channel = (void *)(uintptr_t)0xB100u;
    struct pros_wait_registration_link *event_link;
    struct pros_wait_registration_link *ipc_link;
    uint32_t state, outcome, winner;
    const uint64_t generation = 0x7740u;

    pros_wait_registration_init_empty(&registration);
    test_owner_retain_count = 0u;
    test_owner_release_count = 0u;
    test_owner_fail_publish = 0u;
    if (pros_wait_registration_begin_coordinated(
            &registration, thread, generation, 2u) != 0 ||
        test_owner_retain(event) != 0 ||
        pros_wait_registration_attach_with_ops(&registration, 2u, event,
            &test_event_owner_ops) != 0 ||
        test_owner_retain(channel) != 0 ||
        pros_wait_registration_attach_with_ops(&registration, 1u, channel,
            &test_ipc_owner_ops) != 0)
        return -1;

    event_link = pros_wait_registration_find_link(&registration, 2u, event);
    ipc_link = pros_wait_registration_find_link(&registration, 1u, channel);
    if (!event_link || !ipc_link ||
        event_link->ops->publish_locked(event_link) != 0 ||
        pros_wait_registration_publish_link(event_link) != 0 ||
        pros_wait_registration_publish_link(event_link) == 0 ||
        pros_wait_registration_arm(&registration, generation) == 0 ||
        event_link->ops->claim_locked(event_link,
            PROS_WAIT_OUTCOME_SIGNALED) != 0)
        return -1; /* ARMING claims are advisory and must be rechecked. */

    /*
     * The registration-level arm gate must reject stale generations and
     * corrupted typed-link metadata, even after the first owner has published.
     * Restore each field before continuing the normal publication sequence.
     */
    if (pros_wait_registration_arm(&registration, generation + 1u) == 0)
        return -1;
    const struct pros_wait_owner_ops *saved_arm_ops = event_link->ops;
    event_link->ops = &test_ipc_owner_ops;
    if (pros_wait_registration_arm(&registration, generation) == 0)
        return -1;
    event_link->ops = saved_arm_ops;
    uint8_t saved_published = event_link->coordinator_published;
    event_link->coordinator_published = 0u;
    if (pros_wait_registration_arm(&registration, generation) == 0)
        return -1;
    event_link->coordinator_published = saved_published;

    uint64_t saved_generation = event_link->generation;
    event_link->generation++;
    if (event_link->ops->claim_locked(event_link,
            PROS_WAIT_OUTCOME_SIGNALED) != -1)
        return -1;
    event_link->generation = saved_generation;

    const struct pros_wait_owner_ops *saved_ops = event_link->ops;
    event_link->ops = &test_ipc_owner_ops;
    if (event_link->ops->claim_locked(event_link,
            PROS_WAIT_OUTCOME_SIGNALED) != -1)
        return -1;
    event_link->ops = saved_ops;

    if (ipc_link->ops->publish_locked(ipc_link) != 0 ||
        pros_wait_registration_publish_link(ipc_link) != 0 ||
        pros_wait_registration_arm(&registration, generation) != 0 ||
        pros_wait_registration_arm(&registration, generation) == 0 ||
        event_link->ops->claim_locked(event_link,
            PROS_WAIT_OUTCOME_SIGNALED) != 1 ||
        event_link->ops->claim_locked(event_link,
            PROS_WAIT_OUTCOME_SIGNALED) != 0 ||
        ipc_link->ops->claim_locked(ipc_link,
            PROS_WAIT_OUTCOME_SIGNALED) != 0 ||
        pros_wait_coordinator_read(&registration.coordinator, generation,
            &state, &outcome, &winner) != 0 ||
        state != PROS_WAIT_COORDINATOR_COMPLETED ||
        outcome != PROS_WAIT_OUTCOME_SIGNALED || winner != 0u ||
        pros_wait_coordinator_begin_drain(&registration.coordinator,
                                           generation) != 0)
        return -1;

    if (event_link->ops->detach_locked(event_link) != 0 ||
        pros_wait_registration_drain_link(event_link) != 0 ||
        pros_wait_registration_claim_link(event_link,
            PROS_WAIT_OUTCOME_SIGNALED) != -1 ||
        pros_wait_registration_detach(&registration, 2u, event) != 0 ||
        test_owner_release(event) != 0)
        return -1;

    ipc_link = pros_wait_registration_find_link(&registration, 1u, channel);
    if (!ipc_link || ipc_link->ops->detach_locked(ipc_link) != 0 ||
        pros_wait_registration_drain_link(ipc_link) != 0 ||
        pros_wait_registration_detach(&registration, 1u, channel) != 0 ||
        test_owner_release(channel) != 0 ||
        pros_wait_registration_retire_coordinator(&registration,
                                                   generation) != 0 ||
        pros_wait_registration_retire(&registration) != 0 ||
        !pros_wait_registration_idle(&registration) ||
        test_owner_retain_count != 2u || test_owner_release_count != 2u)
        return -1;
    return 0;
}

static int registration_partial_publish_abort_test(void)
{
    struct pros_wait_registration registration;
    struct pros_thread *thread = (struct pros_thread *)(uintptr_t)1u;
    void *event = (void *)(uintptr_t)0xA200u;
    void *channel = (void *)(uintptr_t)0xB200u;
    struct pros_wait_registration_link *event_link;
    struct pros_wait_registration_link *ipc_link;
    const uint64_t generation = 0x7741u;

    pros_wait_registration_init_empty(&registration);
    test_owner_retain_count = 0u;
    test_owner_release_count = 0u;
    test_owner_fail_publish = 0u;
    if (pros_wait_registration_begin_coordinated(
            &registration, thread, generation, 2u) != 0 ||
        test_owner_retain(event) != 0 ||
        pros_wait_registration_attach_with_ops(&registration, 2u, event,
            &test_event_owner_ops) != 0 ||
        test_owner_retain(channel) != 0 ||
        pros_wait_registration_attach_with_ops(&registration, 1u, channel,
            &test_ipc_owner_ops) != 0)
        return -1;

    event_link = pros_wait_registration_find_link(&registration, 2u, event);
    ipc_link = pros_wait_registration_find_link(&registration, 1u, channel);
    if (!event_link || !ipc_link ||
        event_link->ops->publish_locked(event_link) != 0 ||
        pros_wait_registration_publish_link(event_link) != 0)
        return -1;
    test_owner_fail_publish = 1u;
    if (ipc_link->ops->publish_locked(ipc_link) == 0 ||
        pros_wait_registration_abort_coordinator(&registration,
                                                  generation) != 0)
        return -1;

    if (event_link->ops->detach_locked(event_link) != 0 ||
        pros_wait_registration_drain_link(event_link) != 0 ||
        pros_wait_registration_detach(&registration, 2u, event) != 0 ||
        test_owner_release(event) != 0 ||
        pros_wait_registration_detach(&registration, 1u, channel) != 0 ||
        test_owner_release(channel) != 0 ||
        pros_wait_registration_retire_coordinator(&registration,
                                                   generation) != 0 ||
        pros_wait_registration_retire(&registration) != 0 ||
        !pros_wait_registration_idle(&registration) ||
        registration.references != 0u || registration.link_count != 0u ||
        test_owner_retain_count != 2u || test_owner_release_count != 2u)
        return -1;
    return 0;
}

static int registration_empty_abort_test(void)
{
    struct pros_wait_registration registration;
    struct pros_thread *thread = (struct pros_thread *)(uintptr_t)1u;
    const uint64_t generation = 0x7742u;

    pros_wait_registration_init_empty(&registration);
    if (pros_wait_registration_begin_coordinated(
            &registration, thread, generation, 2u) != 0 ||
        registration.link_count != 0u ||
        pros_wait_registration_abort_coordinator(&registration,
                                                  generation) != 0 ||
        pros_wait_registration_retire_coordinator(&registration,
                                                   generation) != 0 ||
        pros_wait_registration_retire(&registration) != 0 ||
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

static int registration_coordinator_binding_test(void)
{
    struct pros_wait_registration registration;
    struct pros_thread *thread = (struct pros_thread *)(uintptr_t)1u;
    struct pros_wait_coordinator *bound;
    uint32_t state, outcome, winner;

    pros_wait_registration_init_empty(&registration);
    if (!pros_wait_registration_consistent(&registration) ||
        pros_wait_registration_begin_coordinated(
            &registration, thread, 0x7730u, 2u) != 0 ||
        !registration.coordinator_bound ||
        !pros_wait_registration_consistent(&registration))
        return -1;

    bound = pros_wait_registration_coordinator(&registration, 0x7730u);
    if (!bound || bound->generation != registration.generation ||
        pros_wait_registration_coordinator(&registration, 0x7731u) ||
        pros_wait_coordinator_publish_link(bound, 0x7731u) == 0 ||
        pros_wait_coordinator_arm(bound, 0x7730u) == 0 ||
        pros_wait_coordinator_publish_link(bound, 0x7730u) != 0 ||
        pros_wait_registration_abort(&registration) == 0 ||
        pros_wait_registration_retire(&registration) == 0 ||
        pros_wait_registration_idle(&registration) ||
        pros_wait_coordinator_publish_link(bound, 0x7730u) != 0 ||
        pros_wait_coordinator_arm(bound, 0x7730u) != 0 ||
        pros_wait_coordinator_claim(bound, 0x7730u,
            PROS_WAIT_OUTCOME_SIGNALED, 1u) != 1 ||
        pros_wait_coordinator_begin_drain(bound, 0x7730u) != 0 ||
        pros_wait_coordinator_detach_link(bound, 0x7730u) != 0 ||
        /* Both expected links were published before the coordinator was armed. */
        pros_wait_coordinator_detach_link(bound, 0x7730u) != 0 ||
        pros_wait_coordinator_detach_link(bound, 0x7730u) == 0 ||
        pros_wait_coordinator_retire(bound, 0x7730u) != 0 ||
        pros_wait_coordinator_read(bound, 0x7730u, &state,
                                   &outcome, &winner) != 0 ||
        state != PROS_WAIT_COORDINATOR_RETIRED ||
        outcome != PROS_WAIT_OUTCOME_SIGNALED || winner != 1u ||
        pros_wait_registration_retire(&registration) != 0 ||
        !pros_wait_registration_idle(&registration))
        return -1;

    /* A legacy generation must not inherit the retired coordinator. */
    if (pros_wait_registration_begin(&registration, thread, 0x7731u) != 0 ||
        registration.coordinator_bound ||
        !pros_wait_coordinator_is_empty(&registration.coordinator) ||
        pros_wait_registration_coordinator(&registration, 0x7731u) ||
        pros_wait_registration_retire(&registration) != 0 ||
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
            PROS_WAIT_OUTCOME_SIGNALED, PROS_WAIT_SET_MAX_OBJECTS) != -1 ||
        pros_wait_coordinator_claim(&coordinator, generation,
            PROS_WAIT_OUTCOME_TIMED_OUT, 0u) != -1 ||
        pros_wait_coordinator_claim(&coordinator, generation,
            PROS_WAIT_OUTCOME_CANCELLED, 1u) != -1 ||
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

static int coordinator_read_corruption_test(void)
{
    const uint64_t generation = 0xD00Du;
    uint32_t state, outcome, winner;

    if (pros_wait_coordinator_init(&coordinator, generation, 2u) != 0 ||
        pros_wait_coordinator_publish_link(&coordinator, generation) != 0 ||
        pros_wait_coordinator_read(&coordinator, generation, &state,
                                   &outcome, &winner) != 0)
        return -1;

    coordinator.state = UINT32_MAX;
    if (pros_wait_coordinator_read(&coordinator, generation, 0, 0, 0) == 0)
        return -1;
    coordinator.state = PROS_WAIT_COORDINATOR_ARMING;

    coordinator.published_links = coordinator.expected_links + 1u;
    if (pros_wait_coordinator_read(&coordinator, generation, 0, 0, 0) == 0)
        return -1;
    coordinator.published_links = 1u;

    coordinator.outcome = PROS_WAIT_OUTCOME_TIMED_OUT;
    if (pros_wait_coordinator_read(&coordinator, generation, 0, 0, 0) == 0)
        return -1;
    coordinator.outcome = PROS_WAIT_OUTCOME_NONE;

    if (pros_wait_coordinator_publish_link(&coordinator, generation) != 0 ||
        pros_wait_coordinator_arm(&coordinator, generation) != 0 ||
        pros_wait_coordinator_claim(&coordinator, generation,
            PROS_WAIT_OUTCOME_SIGNALED, 1u) != 1 ||
        pros_wait_coordinator_read(&coordinator, generation, &state,
                                   &outcome, &winner) != 0)
        return -1;

    coordinator.winner_index = PROS_WAIT_SET_MAX_OBJECTS;
    if (pros_wait_coordinator_read(&coordinator, generation, 0, 0, 0) == 0)
        return -1;
    coordinator.winner_index = 1u;

    coordinator.outcome = PROS_WAIT_OUTCOME_TIMED_OUT;
    if (pros_wait_coordinator_read(&coordinator, generation, 0, 0, 0) == 0)
        return -1;
    coordinator.outcome = PROS_WAIT_OUTCOME_SIGNALED;

    if (pros_wait_coordinator_read(&coordinator, generation, &state,
                                   &outcome, &winner) != 0 ||
        state != PROS_WAIT_COORDINATOR_COMPLETED ||
        outcome != PROS_WAIT_OUTCOME_SIGNALED || winner != 1u)
        return -1;
    return 0;
}

static int coordinator_mutation_corruption_test(void)
{
    const uint64_t generation = 0xDADAu;
    if (pros_wait_coordinator_init(&coordinator, generation, 1u) != 0)
        return -1;

    coordinator.published_links = 2u;
    if (pros_wait_coordinator_publish_link(&coordinator, generation) == 0)
        return -1;
    coordinator.published_links = 0u;

    coordinator.outcome = PROS_WAIT_OUTCOME_SIGNALED;
    if (pros_wait_coordinator_abort_arming(&coordinator, generation) == 0)
        return -1;
    coordinator.outcome = PROS_WAIT_OUTCOME_NONE;

    if (pros_wait_coordinator_publish_link(&coordinator, generation) != 0 ||
        pros_wait_coordinator_arm(&coordinator, generation) != 0)
        return -1;

    coordinator.published_links = 0u;
    if (pros_wait_coordinator_claim(&coordinator, generation,
            PROS_WAIT_OUTCOME_SIGNALED, 0u) == 1)
        return -1;
    coordinator.published_links = 1u;

    coordinator.outcome = PROS_WAIT_OUTCOME_TIMED_OUT;
    if (pros_wait_coordinator_claim(&coordinator, generation,
            PROS_WAIT_OUTCOME_CANCELLED, PROS_WAIT_WINNER_NONE) == 1)
        return -1;
    coordinator.outcome = PROS_WAIT_OUTCOME_NONE;

    if (pros_wait_coordinator_claim(&coordinator, generation,
            PROS_WAIT_OUTCOME_SIGNALED, 0u) != 1)
        return -1;

    coordinator.published_links = 0u;
    if (pros_wait_coordinator_begin_drain(&coordinator, generation) == 0)
        return -1;
    coordinator.published_links = 1u;
    if (pros_wait_coordinator_begin_drain(&coordinator, generation) != 0)
        return -1;

    coordinator.outcome = PROS_WAIT_OUTCOME_NONE;
    if (pros_wait_coordinator_detach_link(&coordinator, generation) == 0)
        return -1;
    coordinator.outcome = PROS_WAIT_OUTCOME_SIGNALED;

    coordinator.drained_links = 1u;
    if (pros_wait_coordinator_detach_link(&coordinator, generation) == 0)
        return -1;
    coordinator.drained_links = 0u;
    if (pros_wait_coordinator_detach_link(&coordinator, generation) != 0)
        return -1;

    coordinator.drained_links = 0u;
    if (pros_wait_coordinator_retire(&coordinator, generation) == 0)
        return -1;
    coordinator.drained_links = 1u;
    if (pros_wait_coordinator_retire(&coordinator, generation) != 0)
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
            (outcome == PROS_WAIT_OUTCOME_SIGNALED
                ? winner != 0u
                : winner != PROS_WAIT_WINNER_NONE)) {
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

static int arming_notification_recheck_test(void)
{
    const uint64_t generation = 0xA11Du;
    uint32_t state = PROS_WAIT_COORDINATOR_EMPTY;
    uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
    uint32_t winner = PROS_WAIT_WINNER_NONE;
    int owner_condition_ready = 0;

    /* An owner notification while ARMING is advisory, not a lost wake. */
    if (pros_wait_coordinator_init(&coordinator, generation, 1u) != 0 ||
        pros_wait_coordinator_publish_link(&coordinator, generation) != 0)
        return -1;
    owner_condition_ready = 1;
    if (pros_wait_coordinator_claim(&coordinator, generation,
            PROS_WAIT_OUTCOME_SIGNALED, 0u) != 0 ||
        pros_wait_coordinator_arm(&coordinator, generation) != 0)
        return -1;

    /* The arming caller rechecks the persistent owner condition after arm. */
    if (!owner_condition_ready ||
        pros_wait_coordinator_claim(&coordinator, generation,
            PROS_WAIT_OUTCOME_SIGNALED, 0u) != 1 ||
        pros_wait_coordinator_read(&coordinator, generation, &state,
            &outcome, &winner) != 0 ||
        state != PROS_WAIT_COORDINATOR_COMPLETED ||
        outcome != PROS_WAIT_OUTCOME_SIGNALED || winner != 0u ||
        pros_wait_coordinator_begin_drain(&coordinator, generation) != 0 ||
        pros_wait_coordinator_detach_link(&coordinator, generation) != 0 ||
        pros_wait_coordinator_retire(&coordinator, generation) != 0)
        return -1;
    return 0;
}

/*
 * Host model for the proposed deferred-work queue / EVENT park protocol.
 * This is deliberately a protocol model, not production scheduler code.
 * It exercises the queue-lock/event ordering before a kernel worker exists.
 */
#define DEFERRED_MODEL_QUEUE_CAPACITY 2u
#define DEFERRED_MODEL_TOKENS 4u
#define DEFERRED_MODEL_RACE_ROUNDS 1000u

enum deferred_model_state {
    DEFERRED_MODEL_FREE = 0,
    DEFERRED_MODEL_RESERVED,
    DEFERRED_MODEL_QUEUED,
    DEFERRED_MODEL_RUNNING
};

struct deferred_model_token {
    uint32_t id;
    uint64_t generation;
    uint32_t references;
    uint32_t release_count;
    uint32_t completion_count;
    enum deferred_model_state state;
};

struct deferred_model {
    pthread_mutex_t lock;
    struct deferred_model_token tokens[DEFERRED_MODEL_TOKENS];
    uint32_t queue[DEFERRED_MODEL_QUEUE_CAPACITY];
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    uint8_t event_signaled;
    uint8_t worker_blocked;
    uint64_t live_generation[DEFERRED_MODEL_TOKENS];
};

static int deferred_model_init(struct deferred_model *model)
{
    if (!model)
        return -1;
    *model = (struct deferred_model){0};
    return pthread_mutex_init(&model->lock, 0) == 0 ? 0 : -1;
}

static void deferred_model_destroy(struct deferred_model *model)
{
    if (model)
        pthread_mutex_destroy(&model->lock);
}

/* 0=published/coalesced, 1=retained but queue-full, -1=invalid/error. */
static int deferred_model_publish(struct deferred_model *model,
                                  uint32_t id, uint64_t generation)
{
    struct deferred_model_token *token;
    if (!model || id >= DEFERRED_MODEL_TOKENS || generation == 0u ||
        pthread_mutex_lock(&model->lock) != 0)
        return -1;
    token = &model->tokens[id];
    if (token->state != DEFERRED_MODEL_FREE) {
        int same = token->generation == generation;
        pthread_mutex_unlock(&model->lock);
        return same ? 0 : -1;
    }
    token->id = id;
    token->generation = generation;
    token->references = 1u; /* generation pin acquired before publication */
    token->state = DEFERRED_MODEL_RESERVED;
    if (model->count == DEFERRED_MODEL_QUEUE_CAPACITY) {
        pthread_mutex_unlock(&model->lock);
        return 1; /* keep RESERVED and pinned; never silently drop */
    }
    model->queue[model->tail] = id;
    model->tail = (model->tail + 1u) % DEFERRED_MODEL_QUEUE_CAPACITY;
    ++model->count;
    token->state = DEFERRED_MODEL_QUEUED;
    pthread_mutex_unlock(&model->lock);
    return 0;
}

/* Intentionally separate from publish to model delayed EVENT.set(). */
static int deferred_model_event_set(struct deferred_model *model)
{
    if (!model || pthread_mutex_lock(&model->lock) != 0)
        return -1;
    model->event_signaled = 1u;
    if (model->worker_blocked)
        model->worker_blocked = 0u;
    pthread_mutex_unlock(&model->lock);
    return 0;
}

/*
 * Worker final empty check and manual-reset EVENT reset share the queue lock.
 * Return 1 when work is pending, 0 when it may park, -1 on lock error.
 */
static int deferred_model_prepare_park(struct deferred_model *model)
{
    int pending;
    if (!model || pthread_mutex_lock(&model->lock) != 0)
        return -1;
    pending = model->count != 0u;
    if (!pending)
        model->event_signaled = 0u;
    pthread_mutex_unlock(&model->lock);
    return pending;
}

/* Model the persistent EVENT wait after prepare_park has released the lock. */
static int deferred_model_wait(struct deferred_model *model)
{
    int woke;
    if (!model || pthread_mutex_lock(&model->lock) != 0)
        return -1;
    woke = model->event_signaled != 0u;
    if (!woke)
        model->worker_blocked = 1u;
    pthread_mutex_unlock(&model->lock);
    return woke;
}

static int deferred_model_pop(struct deferred_model *model, uint32_t *id_out)
{
    uint32_t id;
    struct deferred_model_token *token;
    if (!model || !id_out || pthread_mutex_lock(&model->lock) != 0)
        return -1;
    if (model->count == 0u) {
        pthread_mutex_unlock(&model->lock);
        return 0;
    }
    id = model->queue[model->head];
    model->head = (model->head + 1u) % DEFERRED_MODEL_QUEUE_CAPACITY;
    --model->count;
    token = &model->tokens[id];
    if (token->state != DEFERRED_MODEL_QUEUED) {
        pthread_mutex_unlock(&model->lock);
        return -1;
    }
    token->state = DEFERRED_MODEL_RUNNING;
    *id_out = id;
    pthread_mutex_unlock(&model->lock);
    return 1;
}

static int deferred_model_finish(struct deferred_model *model, uint32_t id)
{
    struct deferred_model_token *token;
    if (!model || id >= DEFERRED_MODEL_TOKENS ||
        pthread_mutex_lock(&model->lock) != 0)
        return -1;
    token = &model->tokens[id];
    if (token->state != DEFERRED_MODEL_RUNNING ||
        token->references != 1u) {
        pthread_mutex_unlock(&model->lock);
        return -1;
    }
    /* Stale generations are discarded without touching a reused thread. */
    if (token->generation == model->live_generation[id])
        ++token->completion_count;
    token->references = 0u;
    ++token->release_count;
    token->state = DEFERRED_MODEL_FREE;
    pthread_mutex_unlock(&model->lock);
    return 0;
}

/* Retry a queue-full RESERVED token after a worker frees a queue slot. */
static int deferred_model_retry_reserved(struct deferred_model *model,
                                         uint32_t id)
{
    struct deferred_model_token *token;
    if (!model || id >= DEFERRED_MODEL_TOKENS ||
        pthread_mutex_lock(&model->lock) != 0)
        return -1;
    token = &model->tokens[id];
    if (token->state != DEFERRED_MODEL_RESERVED ||
        token->references != 1u) {
        pthread_mutex_unlock(&model->lock);
        return -1;
    }
    if (model->count == DEFERRED_MODEL_QUEUE_CAPACITY) {
        pthread_mutex_unlock(&model->lock);
        return 1;
    }
    model->queue[model->tail] = id;
    model->tail = (model->tail + 1u) % DEFERRED_MODEL_QUEUE_CAPACITY;
    ++model->count;
    token->state = DEFERRED_MODEL_QUEUED;
    pthread_mutex_unlock(&model->lock);
    return 0;
}

static int deferred_model_teardown_allowed(struct deferred_model *model,
                                           uint32_t id)
{
    int allowed;
    if (!model || id >= DEFERRED_MODEL_TOKENS ||
        pthread_mutex_lock(&model->lock) != 0)
        return -1;
    allowed = model->tokens[id].state == DEFERRED_MODEL_FREE &&
              model->tokens[id].references == 0u;
    pthread_mutex_unlock(&model->lock);
    return allowed;
}

static int deferred_model_interleaving_test(void)
{
    struct deferred_model model;
    uint32_t id;
    if (deferred_model_init(&model) != 0)
        return -1;

    /* Producer publishes before the worker's final empty check. */
    model.live_generation[0] = 7u;
    if (deferred_model_publish(&model, 0u, 7u) != 0 ||
        deferred_model_event_set(&model) != 0 ||
        deferred_model_prepare_park(&model) != 1 ||
        deferred_model_pop(&model, &id) != 1 || id != 0u ||
        deferred_model_finish(&model, id) != 0)
        goto fail;

    /* Producer publishes after reset but before the worker actually waits. */
    if (deferred_model_prepare_park(&model) != 0 ||
        deferred_model_publish(&model, 1u, 11u) != 0 ||
        deferred_model_event_set(&model) != 0 ||
        deferred_model_wait(&model) != 1 ||
        deferred_model_pop(&model, &id) != 1 || id != 1u ||
        deferred_model_finish(&model, id) != 0)
        goto fail;

    /* Producer publishes after the worker has entered the blocked state. */
    if (deferred_model_prepare_park(&model) != 0 ||
        deferred_model_wait(&model) != 0 ||
        !model.worker_blocked ||
        deferred_model_publish(&model, 2u, 13u) != 0 ||
        deferred_model_event_set(&model) != 0 ||
        model.worker_blocked ||
        deferred_model_pop(&model, &id) != 1 || id != 2u ||
        deferred_model_finish(&model, id) != 0)
        goto fail;

    /* Delayed EVENT.set may park the worker temporarily, but cannot lose work. */
    if (deferred_model_prepare_park(&model) != 0 ||
        deferred_model_publish(&model, 3u, 17u) != 0 ||
        deferred_model_wait(&model) != 0 ||
        !model.worker_blocked ||
        deferred_model_event_set(&model) != 0 ||
        model.worker_blocked ||
        deferred_model_pop(&model, &id) != 1 || id != 3u ||
        deferred_model_finish(&model, id) != 0)
        goto fail;

    deferred_model_destroy(&model);
    return 0;
fail:
    deferred_model_destroy(&model);
    return -1;
}

static int deferred_model_capacity_and_lifetime_test(void)
{
    struct deferred_model model;
    uint32_t id;
    if (deferred_model_init(&model) != 0)
        return -1;
    for (uint32_t i = 0u; i < DEFERRED_MODEL_TOKENS; ++i)
        model.live_generation[i] = (uint64_t)i + 100u;

    if (deferred_model_publish(&model, 0u, 100u) != 0 ||
        deferred_model_publish(&model, 0u, 100u) != 0 ||
        model.tokens[0].references != 1u ||
        deferred_model_publish(&model, 1u, 101u) != 0 ||
        deferred_model_publish(&model, 2u, 102u) != 1 ||
        model.tokens[2].state != DEFERRED_MODEL_RESERVED ||
        model.tokens[2].references != 1u ||
        deferred_model_retry_reserved(&model, 2u) != 1 ||
        model.tokens[2].state != DEFERRED_MODEL_RESERVED ||
        model.tokens[2].references != 1u ||
        deferred_model_teardown_allowed(&model, 2u) != 0)
        goto fail;

    if (deferred_model_pop(&model, &id) != 1 || id != 0u ||
        deferred_model_finish(&model, id) != 0 ||
        deferred_model_retry_reserved(&model, 2u) != 0 ||
        deferred_model_pop(&model, &id) != 1 || id != 1u ||
        deferred_model_finish(&model, id) != 0 ||
        deferred_model_pop(&model, &id) != 1 || id != 2u ||
        deferred_model_finish(&model, id) != 0 ||
        model.tokens[0].release_count != 1u ||
        model.tokens[1].release_count != 1u ||
        model.tokens[2].release_count != 1u ||
        model.tokens[0].completion_count != 1u ||
        model.tokens[1].completion_count != 1u ||
        model.tokens[2].completion_count != 1u ||
        deferred_model_teardown_allowed(&model, 2u) != 1)
        goto fail;

    /* A stale generation is released once, but never treated as current work. */
    if (deferred_model_publish(&model, 3u, 117u) != 0 ||
        deferred_model_pop(&model, &id) != 1 || id != 3u)
        goto fail;
    model.live_generation[3] = 118u;
    if (deferred_model_finish(&model, id) != 0 ||
        model.tokens[3].release_count != 1u ||
        model.tokens[3].completion_count != 0u ||
        model.tokens[3].references != 0u ||
        deferred_model_teardown_allowed(&model, 3u) != 1)
        goto fail;

    deferred_model_destroy(&model);
    return 0;
fail:
    deferred_model_destroy(&model);
    return -1;
}

struct deferred_model_race_arg {
    struct deferred_model *model;
    pthread_barrier_t *barrier;
    int producer;
};

static void *deferred_model_race_worker(void *opaque)
{
    struct deferred_model_race_arg *arg = opaque;
    int barrier_rc = pthread_barrier_wait(arg->barrier);
    if (barrier_rc != 0 && barrier_rc != PTHREAD_BARRIER_SERIAL_THREAD)
        return (void *)(uintptr_t)1u;
    if (arg->producer) {
        if (deferred_model_publish(arg->model, 0u, 900u) != 0 ||
            deferred_model_event_set(arg->model) != 0)
            return (void *)(uintptr_t)1u;
    } else {
        int pending = deferred_model_prepare_park(arg->model);
        if (pending < 0)
            return (void *)(uintptr_t)1u;
        if (pending == 0 && deferred_model_wait(arg->model) < 0)
            return (void *)(uintptr_t)1u;
    }
    return 0;
}

static int deferred_model_producer_idle_race_test(void)
{
    for (uint32_t round = 0u; round < DEFERRED_MODEL_RACE_ROUNDS; ++round) {
        struct deferred_model model;
        pthread_barrier_t start;
        pthread_t producer, worker;
        struct deferred_model_race_arg producer_arg, worker_arg;
        if (deferred_model_init(&model) != 0 ||
            pthread_barrier_init(&start, 0, 2u) != 0)
            return -1;
        model.live_generation[0] = 900u;
        producer_arg = (struct deferred_model_race_arg){&model, &start, 1};
        worker_arg = (struct deferred_model_race_arg){&model, &start, 0};
        if (pthread_create(&producer, 0, deferred_model_race_worker,
                           &producer_arg) != 0 ||
            pthread_create(&worker, 0, deferred_model_race_worker,
                           &worker_arg) != 0)
            return -1;
        void *producer_result = 0, *worker_result = 0;
        if (pthread_join(producer, &producer_result) != 0 ||
            pthread_join(worker, &worker_result) != 0 ||
            producer_result || worker_result)
            return -1;
        if (pthread_mutex_lock(&model.lock) != 0)
            return -1;
        int lost = model.count != 0u &&
                   model.worker_blocked && !model.event_signaled;
        pthread_mutex_unlock(&model.lock);
        if (lost) {
            deferred_model_destroy(&model);
            return -1;
        }
        uint32_t popped_id = UINT32_MAX;
        if (deferred_model_pop(&model, &popped_id) != 1 ||
            popped_id != 0u ||
            deferred_model_finish(&model, popped_id) != 0 ||
            model.tokens[0].references != 0u ||
            model.tokens[0].release_count != 1u ||
            model.tokens[0].completion_count != 1u) {
            deferred_model_destroy(&model);
            pthread_barrier_destroy(&start);
            return -1;
        }
        deferred_model_destroy(&model);
        pthread_barrier_destroy(&start);
    }
    return 0;
}



static int deferred_notification_queue_contract_test(void)
{
    static struct pros_wait_deferred_queue queue;
    static uint32_t identities[PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 2u];
    struct pros_wait_deferred_token token = {0, 0u, 0};

    if (pros_wait_deferred_queue_init(&queue) != 0 ||
        pros_wait_deferred_queue_push(&queue, 0, 1u) != -1 ||
        pros_wait_deferred_queue_push(&queue, &identities[0], 0u) != -1 ||
        pros_wait_deferred_queue_pop(&queue, &token) != 0)
        return -1;

    /* Same generation coalesces; a reused thread with a new generation does not. */
    if (pros_wait_deferred_queue_push(&queue, &identities[0], 41u) != 0 ||
        pros_wait_deferred_queue_push(&queue, &identities[0], 41u) != 1 ||
        pros_wait_deferred_queue_push(&queue, &identities[0], 42u) != 0)
        return -1;

    for (uint32_t i = 1u; i + 1u < PROS_WAIT_DEFERRED_QUEUE_CAPACITY; ++i) {
        if (pros_wait_deferred_queue_push(&queue, &identities[i],
                (uint64_t)i + 100u) != 0)
            return -1;
    }
    if (queue.count != PROS_WAIT_DEFERRED_QUEUE_CAPACITY ||
        pros_wait_deferred_queue_push(&queue,
            &identities[PROS_WAIT_DEFERRED_QUEUE_CAPACITY], 999u) != -2)
        return -1;

    /* FIFO pop frees capacity; a previously rejected token can then retry. */
    if (pros_wait_deferred_queue_pop(&queue, &token) != 1 ||
        token.thread != &identities[0] || token.generation != 41u ||
        pros_wait_deferred_queue_push(&queue,
            &identities[PROS_WAIT_DEFERRED_QUEUE_CAPACITY], 999u) != 0)
        return -1;

    /* The second generation is a distinct token and cannot be coalesced away. */
    if (pros_wait_deferred_queue_pop(&queue, &token) != 1 ||
        token.thread != &identities[0] || token.generation != 42u)
        return -1;

    uint32_t popped = 2u;
    while (pros_wait_deferred_queue_pop(&queue, &token) == 1) {
        if (!token.thread || token.generation == 0u)
            return -1;
        ++popped;
    }
    if (popped != PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u ||
        queue.count != 0u ||
        pros_wait_deferred_queue_pop(&queue, &token) != 0)
        return -1;

    /* Queue corruption fails closed rather than indexing outside the ring. */
    uint32_t saved_tail = queue.tail;
    queue.tail = (queue.tail + 1u) % PROS_WAIT_DEFERRED_QUEUE_CAPACITY;
    if (pros_wait_deferred_queue_push(&queue, &identities[0], 77u) != -1 ||
        pros_wait_deferred_queue_pop(&queue, &token) != -1)
        return -1;
    queue.tail = saved_tail;
    queue.count = PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u;
    if (pros_wait_deferred_queue_push(&queue, &identities[0], 78u) != -1)
        return -1;
    return 0;
}



struct deferred_owned_identity {
    volatile uint32_t references;
};

static volatile uint32_t deferred_owned_release_errors;

static int deferred_owned_retain(void *opaque)
{
    struct deferred_owned_identity *identity = opaque;
    if (!identity)
        return -1;
    uint32_t old = __atomic_fetch_add(&identity->references, 1u,
                                      __ATOMIC_ACQ_REL);
    if (old == UINT32_MAX) {
        __atomic_fetch_sub(&identity->references, 1u, __ATOMIC_RELEASE);
        return -1;
    }
    return 0;
}

static void deferred_owned_release(void *opaque)
{
    struct deferred_owned_identity *identity = opaque;
    if (!identity) {
        __atomic_add_fetch(&deferred_owned_release_errors, 1u,
                           __ATOMIC_RELAXED);
        return;
    }
    uint32_t old = __atomic_load_n(&identity->references, __ATOMIC_ACQUIRE);
    while (old != 0u) {
        if (__atomic_compare_exchange_n(&identity->references, &old, old - 1u,
                0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return;
    }
    __atomic_add_fetch(&deferred_owned_release_errors, 1u,
                       __ATOMIC_RELAXED);
}

static int deferred_notification_queue_owned_lifetime_test(void)
{
    static struct pros_wait_deferred_queue queue;
    struct deferred_owned_identity identities[
        PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 2u] = {{0}};
    struct pros_wait_deferred_token token = {0, 0u, 0};

    deferred_owned_release_errors = 0u;
    for (uint32_t i = 0u; i < PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 2u; ++i)
        identities[i].references = 1u; /* caller/owner reference */

    if (pros_wait_deferred_queue_init(&queue) != 0 ||
        pros_wait_deferred_queue_push_owned(&queue, &identities[0], 501u,
            deferred_owned_retain, deferred_owned_release) != 0 ||
        identities[0].references != 2u ||
        pros_wait_deferred_queue_push_owned(&queue, &identities[0], 501u,
            deferred_owned_retain, deferred_owned_release) != 1 ||
        identities[0].references != 2u)
        return -1;

    /* Pop transfers the queue-owned reference; release is explicit/exactly once. */
    if (pros_wait_deferred_queue_pop(&queue, &token) != 1 ||
        token.thread != &identities[0] || token.generation != 501u ||
        token.release != deferred_owned_release ||
        identities[0].references != 2u ||
        pros_wait_deferred_token_release(&token) != 0 ||
        identities[0].references != 1u ||
        pros_wait_deferred_token_release(&token) != -1)
        return -1;

    /* Saturation must roll back the attempted reference and preserve retry ownership. */
    for (uint32_t i = 1u; i <= PROS_WAIT_DEFERRED_QUEUE_CAPACITY; ++i) {
        if (pros_wait_deferred_queue_push_owned(&queue, &identities[i],
                (uint64_t)i + 600u, deferred_owned_retain,
                deferred_owned_release) != 0 ||
            identities[i].references != 2u)
            return -1;
    }
    if (queue.count != PROS_WAIT_DEFERRED_QUEUE_CAPACITY ||
        pros_wait_deferred_queue_push_owned(&queue,
            &identities[PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u], 999u,
            deferred_owned_retain, deferred_owned_release) != -2 ||
        identities[PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u].references != 1u)
        return -1;

    for (uint32_t i = 1u; i <= PROS_WAIT_DEFERRED_QUEUE_CAPACITY; ++i) {
        if (pros_wait_deferred_queue_pop(&queue, &token) != 1 ||
            token.thread != &identities[i] ||
            token.generation != (uint64_t)i + 600u ||
            pros_wait_deferred_token_release(&token) != 0 ||
            identities[i].references != 1u)
            return -1;
    }
    if (queue.count != 0u)
        return -1;

    /* A broken ring cursor must roll back a newly retained owner pin. */
    uint32_t saved_tail = queue.tail;
    queue.tail = (queue.tail + 1u) % PROS_WAIT_DEFERRED_QUEUE_CAPACITY;
    if (pros_wait_deferred_queue_push_owned(&queue,
            &identities[PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u], 999u,
            deferred_owned_retain, deferred_owned_release) != -1 ||
        identities[PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u].references != 1u)
        return -1;
    queue.tail = saved_tail;

    /* Corrupt queue state rolls back an owned enqueue reference as well. */
    queue.count = PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u;
    if (pros_wait_deferred_queue_push_owned(&queue,
            &identities[PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u], 1000u,
            deferred_owned_retain, deferred_owned_release) != -1 ||
        identities[PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u].references != 1u)
        return -1;

    /* A malformed generation still releases the reference it carries. */
    token.thread = &identities[PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u];
    token.generation = 0u;
    token.release = deferred_owned_release;
    if (pros_wait_deferred_token_release(&token) != 0 ||
        token.thread || token.generation || token.release ||
        identities[PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u].references != 0u)
        return -1;

    /*
     * Owner-lock-compatible handoff: the owner increments its existing
     * object reference while the waiter pointer is protected, then transfers
     * that already-held reference only after dropping the owner lock.
     */
    if (pros_wait_deferred_queue_init(&queue) != 0)
        return -1;
    identities[0].references = 1u;
    __atomic_add_fetch(&identities[0].references, 1u, __ATOMIC_ACQ_REL);
    if (pros_wait_deferred_queue_push_pre_retained(&queue, &identities[0],
            1101u, deferred_owned_release) != 0 ||
        identities[0].references != 2u)
        return -1;

    /* Duplicate insertion consumes only the attempted pre-retained pin. */
    __atomic_add_fetch(&identities[0].references, 1u, __ATOMIC_ACQ_REL);
    if (pros_wait_deferred_queue_push_pre_retained(&queue, &identities[0],
            1101u, deferred_owned_release) != 1 ||
        identities[0].references != 2u ||
        pros_wait_deferred_queue_pop(&queue, &token) != 1 ||
        token.thread != &identities[0] ||
        pros_wait_deferred_token_release(&token) != 0 ||
        identities[0].references != 1u)
        return -1;

    /* Saturation consumes the temporary pin but leaves the caller's base ref. */
    for (uint32_t i = 0u; i < PROS_WAIT_DEFERRED_QUEUE_CAPACITY; ++i) {
        if (pros_wait_deferred_queue_push(&queue, &identities[i], 
                (uint64_t)i + 1200u) != 0)
            return -1;
    }
    identities[PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u].references = 1u;
    __atomic_add_fetch(
        &identities[PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u].references,
        1u, __ATOMIC_ACQ_REL);
    if (pros_wait_deferred_queue_push_pre_retained(&queue,
            &identities[PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u], 1300u,
            deferred_owned_release) != -2 ||
        identities[PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u].references != 1u)
        return -1;

    while (pros_wait_deferred_queue_pop(&queue, &token) == 1) {
        if (token.release || token.thread == 0 || token.generation == 0u)
            return -1;
    }

    /*
     * Simulate an interrupt producer preempting a worker inside the queue
     * critical section. Producer must fail fast and roll back its pin; worker
     * pop reports contention so it can retry without spinning in IRQ context.
     */
    if (pros_wait_deferred_queue_init(&queue) != 0)
        return -1;
    identities[PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u].references = 1u;
    __atomic_add_fetch(
        &identities[PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u].references,
        1u, __ATOMIC_ACQ_REL);
    __atomic_store_n(&queue.lock, 1u, __ATOMIC_RELEASE);
    if (pros_wait_deferred_queue_push_pre_retained(&queue,
            &identities[PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u], 1400u,
            deferred_owned_release) != -4 ||
        identities[PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u].references != 1u ||
        pros_wait_deferred_queue_pop(&queue, &token) != -2)
        return -1;
    __atomic_store_n(&queue.lock, 0u, __ATOMIC_RELEASE);

    return __atomic_load_n(&deferred_owned_release_errors,
                           __ATOMIC_ACQUIRE) == 0u ? 0 : -1;
}


#define DEFERRED_QUEUE_STRESS_PRODUCERS 4u
#define DEFERRED_QUEUE_STRESS_CONSUMERS 2u
#define DEFERRED_QUEUE_STRESS_ITEMS 1024u

struct deferred_queue_stress_identity {
    uint64_t value;
};

struct deferred_queue_stress_arg {
    struct pros_wait_deferred_queue *queue;
    struct deferred_queue_stress_identity (*identities)[DEFERRED_QUEUE_STRESS_ITEMS];
    uint32_t worker_id;
};

static volatile uint32_t deferred_queue_stress_producers_done;
static volatile uint32_t deferred_queue_stress_consumed;
static volatile uint32_t deferred_queue_stress_failures;
static volatile uint32_t deferred_queue_stress_abort;
static volatile uint64_t deferred_queue_stress_sum;

static void *deferred_queue_stress_producer(void *opaque)
{
    const struct deferred_queue_stress_arg *arg = opaque;
    for (uint32_t i = 0u; i < DEFERRED_QUEUE_STRESS_ITEMS; ++i) {
        if (__atomic_load_n(&deferred_queue_stress_abort, __ATOMIC_ACQUIRE))
            break;
        struct deferred_queue_stress_identity *identity =
            &arg->identities[arg->worker_id][i];
        identity->value = (uint64_t)arg->worker_id *
                          DEFERRED_QUEUE_STRESS_ITEMS + i + 1u;
        int rc;
        do {
            rc = pros_wait_deferred_queue_push(arg->queue, identity,
                                                identity->value);
            if (rc == -2 || rc == -4)
                __asm__ volatile ("pause");
        } while (rc == -2 || rc == -4);
        if (rc != 0) {
            __atomic_add_fetch(&deferred_queue_stress_failures, 1u,
                               __ATOMIC_RELAXED);
            __atomic_store_n(&deferred_queue_stress_abort, 1u,
                             __ATOMIC_RELEASE);
            break;
        }
    }
    __atomic_add_fetch(&deferred_queue_stress_producers_done, 1u,
                       __ATOMIC_RELEASE);
    return 0;
}

static void *deferred_queue_stress_consumer(void *opaque)
{
    const struct deferred_queue_stress_arg *arg = opaque;
    const uint32_t total = DEFERRED_QUEUE_STRESS_PRODUCERS *
                           DEFERRED_QUEUE_STRESS_ITEMS;
    while (!__atomic_load_n(&deferred_queue_stress_abort, __ATOMIC_ACQUIRE) &&
           __atomic_load_n(&deferred_queue_stress_consumed,
                           __ATOMIC_ACQUIRE) < total) {
        struct pros_wait_deferred_token token = {0, 0u, 0};
        int rc = pros_wait_deferred_queue_pop(arg->queue, &token);
        if (rc == -2) {
            __asm__ volatile ("pause");
            continue;
        }
        if (rc == 0) {
            if (__atomic_load_n(&deferred_queue_stress_producers_done,
                                __ATOMIC_ACQUIRE) ==
                    DEFERRED_QUEUE_STRESS_PRODUCERS &&
                __atomic_load_n(&deferred_queue_stress_consumed,
                                __ATOMIC_ACQUIRE) == total)
                break;
            __asm__ volatile ("pause");
            continue;
        }
        if (rc != 1) {
            __atomic_add_fetch(&deferred_queue_stress_failures, 1u,
                               __ATOMIC_RELAXED);
            __atomic_store_n(&deferred_queue_stress_abort, 1u,
                             __ATOMIC_RELEASE);
            break;
        }
        if (!token.thread || token.generation == 0u) {
            __atomic_add_fetch(&deferred_queue_stress_failures, 1u,
                               __ATOMIC_RELAXED);
            __atomic_store_n(&deferred_queue_stress_abort, 1u,
                             __ATOMIC_RELEASE);
            break;
        }
        const struct deferred_queue_stress_identity *identity =
            (const struct deferred_queue_stress_identity *)token.thread;
        if (identity->value != token.generation)
            __atomic_add_fetch(&deferred_queue_stress_failures, 1u,
                               __ATOMIC_RELAXED);
        __atomic_add_fetch(&deferred_queue_stress_sum, identity->value,
                           __ATOMIC_RELAXED);
        __atomic_add_fetch(&deferred_queue_stress_consumed, 1u,
                           __ATOMIC_RELEASE);
    }
    (void)arg;
    return 0;
}

static int deferred_notification_queue_concurrency_test(void)
{
    static struct pros_wait_deferred_queue queue;
    static struct deferred_queue_stress_identity
        identities[DEFERRED_QUEUE_STRESS_PRODUCERS]
                  [DEFERRED_QUEUE_STRESS_ITEMS];
    pthread_t producers[DEFERRED_QUEUE_STRESS_PRODUCERS];
    pthread_t consumers[DEFERRED_QUEUE_STRESS_CONSUMERS];
    struct deferred_queue_stress_arg producer_args[
        DEFERRED_QUEUE_STRESS_PRODUCERS];
    struct deferred_queue_stress_arg consumer_args[
        DEFERRED_QUEUE_STRESS_CONSUMERS];

    deferred_queue_stress_producers_done = 0u;
    deferred_queue_stress_consumed = 0u;
    deferred_queue_stress_failures = 0u;
    deferred_queue_stress_abort = 0u;
    deferred_queue_stress_sum = 0u;
    if (pros_wait_deferred_queue_init(&queue) != 0)
        return -1;

    for (uint32_t i = 0u; i < DEFERRED_QUEUE_STRESS_CONSUMERS; ++i) {
        consumer_args[i] = (struct deferred_queue_stress_arg){
            &queue, identities, i
        };
        if (pthread_create(&consumers[i], 0,
                deferred_queue_stress_consumer, &consumer_args[i]) != 0)
            return -1;
    }
    for (uint32_t i = 0u; i < DEFERRED_QUEUE_STRESS_PRODUCERS; ++i) {
        producer_args[i] = (struct deferred_queue_stress_arg){
            &queue, identities, i
        };
        if (pthread_create(&producers[i], 0,
                deferred_queue_stress_producer, &producer_args[i]) != 0)
            return -1;
    }
    for (uint32_t i = 0u; i < DEFERRED_QUEUE_STRESS_PRODUCERS; ++i)
        if (pthread_join(producers[i], 0) != 0)
            return -1;
    for (uint32_t i = 0u; i < DEFERRED_QUEUE_STRESS_CONSUMERS; ++i)
        if (pthread_join(consumers[i], 0) != 0)
            return -1;

    uint64_t expected_sum = 0u;
    for (uint32_t p = 0u; p < DEFERRED_QUEUE_STRESS_PRODUCERS; ++p)
        for (uint32_t i = 0u; i < DEFERRED_QUEUE_STRESS_ITEMS; ++i)
            expected_sum += (uint64_t)p * DEFERRED_QUEUE_STRESS_ITEMS + i + 1u;

    return __atomic_load_n(&deferred_queue_stress_failures,
                           __ATOMIC_ACQUIRE) == 0u &&
           __atomic_load_n(&deferred_queue_stress_consumed,
                           __ATOMIC_ACQUIRE) ==
               DEFERRED_QUEUE_STRESS_PRODUCERS *
               DEFERRED_QUEUE_STRESS_ITEMS &&
           __atomic_load_n(&deferred_queue_stress_sum,
                           __ATOMIC_ACQUIRE) == expected_sum &&
           queue.count == 0u ? 0 : -1;
}



static int deferred_worker_gate_contract_test(void)
{
    struct pros_wait_worker_gate gate;
    uint64_t observed;

    if (pros_wait_worker_gate_init(&gate) != 0)
        return -1;

    /* Empty queue: the worker may park after observing the current sequence. */
    observed = pros_wait_worker_gate_observe(&gate);
    if (pros_wait_worker_gate_prepare_park(&gate, observed) != 0 ||
        __atomic_load_n(&gate.state, __ATOMIC_ACQUIRE) !=
            PROS_WAIT_WORKER_GATE_PARKED)
        return -1;

    /* A producer arriving after PARKED must request a wake and resume cleanly. */
    if (pros_wait_worker_gate_signal(&gate) != 1 ||
        pros_wait_worker_gate_resume(&gate) != 0 ||
        __atomic_load_n(&gate.state, __ATOMIC_ACQUIRE) !=
            PROS_WAIT_WORKER_GATE_RUNNING)
        return -1;

    /* A producer between the pre-drain snapshot and park preparation is seen. */
    observed = pros_wait_worker_gate_observe(&gate);
    if (pros_wait_worker_gate_signal(&gate) != 0 ||
        pros_wait_worker_gate_prepare_park(&gate, observed) != 1 ||
        __atomic_load_n(&gate.state, __ATOMIC_ACQUIRE) !=
            PROS_WAIT_WORKER_GATE_RUNNING)
        return -1;

    /* Repeated notifications while active coalesce as sequence increments. */
    if (pros_wait_worker_gate_signal(&gate) != 0 ||
        pros_wait_worker_gate_signal(&gate) != 0)
        return -1;

    /* Explicitly exercise the PARKING transition race. */
    observed = pros_wait_worker_gate_observe(&gate);
    __atomic_store_n(&gate.state, PROS_WAIT_WORKER_GATE_PARKING,
                     __ATOMIC_RELEASE);
    if (pros_wait_worker_gate_signal(&gate) != 1 ||
        pros_wait_worker_gate_prepare_park(&gate, observed) != 1 ||
        __atomic_load_n(&gate.state, __ATOMIC_ACQUIRE) !=
            PROS_WAIT_WORKER_GATE_RUNNING)
        return -1;

    /* Orderly stop from PARKED must request a wake and remain terminal. */
    if (pros_wait_worker_gate_init(&gate) != 0)
        return -1;
    observed = pros_wait_worker_gate_observe(&gate);
    if (pros_wait_worker_gate_prepare_park(&gate, observed) != 0 ||
        pros_wait_worker_gate_stop(&gate) != 1 ||
        pros_wait_worker_gate_resume(&gate) != 1 ||
        pros_wait_worker_gate_signal(&gate) != -1 ||
        pros_wait_worker_gate_stop(&gate) != 0)
        return -1;

    /* Stop from RUNNING needs no wake; failure is terminal and idempotent. */
    if (pros_wait_worker_gate_init(&gate) != 0 ||
        pros_wait_worker_gate_stop(&gate) != 0 ||
        pros_wait_worker_gate_fail(&gate) != 0 ||
        pros_wait_worker_gate_resume(&gate) != -1 ||
        pros_wait_worker_gate_signal(&gate) != -1 ||
        pros_wait_worker_gate_fail(&gate) != 0)
        return -1;

    /* Failure while parked also asks the platform to wake the worker. */
    if (pros_wait_worker_gate_init(&gate) != 0)
        return -1;
    observed = pros_wait_worker_gate_observe(&gate);
    if (pros_wait_worker_gate_prepare_park(&gate, observed) != 0 ||
        pros_wait_worker_gate_fail(&gate) != 1 ||
        pros_wait_worker_gate_resume(&gate) != -1)
        return -1;

    return 0;
}

#define DEFERRED_GATE_RACE_ROUNDS 1000u
struct deferred_gate_race_arg {
    struct pros_wait_worker_gate *gate;
    pthread_barrier_t *barrier;
    int producer;
    int result;
    uint64_t observed_sequence;
};

static void *deferred_gate_race_worker(void *opaque)
{
    struct deferred_gate_race_arg *arg = opaque;
    if (!arg->producer)
        arg->observed_sequence = pros_wait_worker_gate_observe(arg->gate);
    int rc = pthread_barrier_wait(arg->barrier);
    if (rc != 0 && rc != PTHREAD_BARRIER_SERIAL_THREAD)
        return (void *)(uintptr_t)1u;
    if (arg->producer) {
        arg->result = pros_wait_worker_gate_signal(arg->gate);
    } else {
        arg->result = pros_wait_worker_gate_prepare_park(
            arg->gate, arg->observed_sequence);
    }
    return 0;
}

static int deferred_worker_gate_race_test(void)
{
    for (uint32_t round = 0u; round < DEFERRED_GATE_RACE_ROUNDS; ++round) {
        struct pros_wait_worker_gate gate;
        pthread_barrier_t barrier;
        pthread_t producer, worker;
        struct deferred_gate_race_arg producer_arg, worker_arg;
        if (pros_wait_worker_gate_init(&gate) != 0 ||
            pthread_barrier_init(&barrier, 0, 2u) != 0)
            return -1;
        producer_arg = (struct deferred_gate_race_arg){
            &gate, &barrier, 1, -99, 0u
        };
        worker_arg = (struct deferred_gate_race_arg){
            &gate, &barrier, 0, -99, 0u
        };
        if (pthread_create(&producer, 0, deferred_gate_race_worker,
                           &producer_arg) != 0 ||
            pthread_create(&worker, 0, deferred_gate_race_worker,
                           &worker_arg) != 0)
            return -1;
        void *producer_result = 0, *worker_result = 0;
        if (pthread_join(producer, &producer_result) != 0 ||
            pthread_join(worker, &worker_result) != 0 ||
            producer_result || worker_result) {
            pthread_barrier_destroy(&barrier);
            return -1;
        }
        /*
         * If the worker committed PARKED (0), the producer must have observed
         * that state and requested a wake (1). Otherwise the sequence mismatch
         * must have made prepare_park return 1. Neither interleaving may sleep
         * with an unobserved signal.
         */
        if ((worker_arg.result == 0 && producer_arg.result != 1) ||
            (worker_arg.result != 0 && worker_arg.result != 1) ||
            (producer_arg.result != 0 && producer_arg.result != 1) ||
            __atomic_load_n(&gate.state, __ATOMIC_ACQUIRE) !=
                PROS_WAIT_WORKER_GATE_RUNNING) {
            pthread_barrier_destroy(&barrier);
            return -1;
        }
        pthread_barrier_destroy(&barrier);
    }
    return 0;
}



static int wait_set_aggregation_contract_test(void)
{
    struct pros_wait_set set;
    uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
    uint32_t winner = PROS_WAIT_WINNER_NONE;

    /* WaitAny completes on the first newly signaled object and preserves it. */
    if (pros_wait_set_init(&set, 0xCC10u, 3u, PROS_WAIT_SET_ANY) != 0 ||
        pros_wait_set_signal(&set, 2u) != 1 ||
        pros_wait_completion_read(&set.completion, &outcome, &winner) != 1 ||
        outcome != PROS_WAIT_OUTCOME_SIGNALED || winner != 2u ||
        pros_wait_set_signal(&set, 1u) != 0 ||
        pros_wait_set_signal(&set, 2u) != 0 ||
        pros_wait_completion_read(&set.completion, &outcome, &winner) != 1 ||
        outcome != PROS_WAIT_OUTCOME_SIGNALED || winner != 2u ||
        pros_wait_set_signal(&set, 3u) != -1)
        return -1;

    /* WaitAll must not complete until every distinct object is reported. */
    if (pros_wait_set_init(&set, 0xCC11u, 3u, PROS_WAIT_SET_ALL) != 0 ||
        pros_wait_set_signal(&set, 0u) != 0 ||
        pros_wait_set_signal(&set, 0u) != 0 ||
        pros_wait_set_signal(&set, 2u) != 0 ||
        pros_wait_completion_read(&set.completion, 0, 0) != 0 ||
        pros_wait_set_signal(&set, 1u) != 1 ||
        pros_wait_completion_read(&set.completion, &outcome, &winner) != 1 ||
        outcome != PROS_WAIT_OUTCOME_SIGNALED ||
        winner != PROS_WAIT_WINNER_NONE ||
        pros_wait_set_signal(&set, 1u) != 0)
        return -1;

    /* A terminal timeout wins over later object notifications. */
    if (pros_wait_set_init(&set, 0xCC12u, 2u, PROS_WAIT_SET_ALL) != 0 ||
        pros_wait_set_signal(&set, 0u) != 0 ||
        pros_wait_set_finish(&set, PROS_WAIT_OUTCOME_TIMED_OUT) != 1 ||
        pros_wait_set_signal(&set, 1u) != 0 ||
        pros_wait_completion_read(&set.completion, &outcome, &winner) != 1 ||
        outcome != PROS_WAIT_OUTCOME_TIMED_OUT ||
        winner != PROS_WAIT_WINNER_NONE)
        return -1;

    /* The 64th bit is valid; no undefined 1ULL << 64 mask is permitted. */
    if (pros_wait_set_init(&set, 0xCC13u, 64u, PROS_WAIT_SET_ALL) != 0 ||
        pros_wait_set_signal(&set, 63u) != 0 ||
        __atomic_load_n(&set.signaled_mask, __ATOMIC_ACQUIRE) !=
            (1ULL << 63))
        return -1;

    return 0;
}

#define WAIT_SET_CONCURRENCY_ROUNDS 10000u
struct wait_set_concurrency_arg {
    struct pros_wait_set *set;
    pthread_barrier_t *barrier;
    uint32_t index;
    int result;
};

static int wait_set_barrier(pthread_barrier_t *barrier)
{
    int rc = pthread_barrier_wait(barrier);
    return rc == 0 || rc == PTHREAD_BARRIER_SERIAL_THREAD;
}

static void *wait_set_concurrency_worker(void *opaque)
{
    struct wait_set_concurrency_arg *arg = opaque;
    for (uint32_t round = 0u;
         round < WAIT_SET_CONCURRENCY_ROUNDS * 2u; ++round) {
        if (!wait_set_barrier(arg->barrier))
            return (void *)(uintptr_t)1u;
        arg->result = pros_wait_set_signal(arg->set, arg->index);
        if (!wait_set_barrier(arg->barrier))
            return (void *)(uintptr_t)1u;
    }
    return 0;
}

/*
 * Exercise the atomic signaled bitmap and single-winner completion with
 * simultaneous host threads. This validates the coordinator primitive under
 * real parallel execution; it does not claim the kernel scheduler is SMP-safe.
 */
static int wait_set_concurrent_signal_test(void)
{
    struct pros_wait_set set;
    pthread_t workers[4];
    struct wait_set_concurrency_arg args[4];
    pthread_barrier_t barrier;
    void *worker_result = 0;

    if (pthread_barrier_init(&barrier, 0, 5u) != 0)
        return -1;
    for (uint32_t i = 0u; i < 4u; ++i) {
        args[i] = (struct wait_set_concurrency_arg){
            .set = &set, .barrier = &barrier, .index = i, .result = -2
        };
        if (pthread_create(&workers[i], 0,
                wait_set_concurrency_worker, &args[i]) != 0)
            return -1; /* Process exit terminates any workers already started. */
    }

    for (uint32_t mode = PROS_WAIT_SET_ANY; mode <= PROS_WAIT_SET_ALL; ++mode) {
        for (uint32_t round = 0u; round < WAIT_SET_CONCURRENCY_ROUNDS; ++round) {
            uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
            uint32_t winner = PROS_WAIT_WINNER_NONE;
            uint32_t winners = 0u;
            if (pros_wait_set_init(&set, ((uint64_t)mode << 32) + round + 1u,
                                   4u, mode) != 0 ||
                !wait_set_barrier(&barrier) ||
                !wait_set_barrier(&barrier))
                return -1;
            for (uint32_t i = 0u; i < 4u; ++i) {
                if (args[i].result == 1)
                    ++winners;
                else if (args[i].result != 0)
                    return -1;
            }
            if (winners != 1u ||
                pros_wait_completion_read(&set.completion,
                    &outcome, &winner) != 1 ||
                outcome != PROS_WAIT_OUTCOME_SIGNALED ||
                (mode == PROS_WAIT_SET_ANY &&
                 (winner >= 4u || args[winner].result != 1)) ||
                (mode == PROS_WAIT_SET_ALL &&
                 winner != PROS_WAIT_WINNER_NONE))
                return -1;
        }
    }

    for (uint32_t i = 0u; i < 4u; ++i)
        if (pthread_join(workers[i], &worker_result) != 0 || worker_result)
            return -1;
    (void)pthread_barrier_destroy(&barrier);
    return 0;
}


struct wait_set_finish_race_arg {
    struct pros_wait_set *set;
    pthread_barrier_t *barrier;
    uint32_t index;
    uint8_t finisher;
    int result;
};

static void *wait_set_finish_race_worker(void *opaque)
{
    struct wait_set_finish_race_arg *arg = opaque;
    for (uint32_t round = 0u; round < WAIT_SET_CONCURRENCY_ROUNDS * 2u;
         ++round) {
        if (!wait_set_barrier(arg->barrier))
            return (void *)(uintptr_t)1u;
        arg->result = arg->finisher
            ? pros_wait_set_finish(arg->set, PROS_WAIT_OUTCOME_TIMED_OUT)
            : pros_wait_set_signal(arg->set, arg->index);
        if (!wait_set_barrier(arg->barrier))
            return (void *)(uintptr_t)1u;
    }
    return 0;
}

/*
 * Race timeout against all object signals. Exactly one operation must claim
 * completion, and the terminal record must agree with the winning operation.
 */
static int wait_set_finish_signal_race_test(void)
{
    struct pros_wait_set set;
    pthread_t workers[5];
    struct wait_set_finish_race_arg args[5];
    pthread_barrier_t barrier;
    void *worker_result = 0;

    if (pthread_barrier_init(&barrier, 0, 6u) != 0)
        return -1;
    for (uint32_t i = 0u; i < 5u; ++i) {
        args[i] = (struct wait_set_finish_race_arg){
            .set = &set, .barrier = &barrier, .index = i,
            .finisher = (uint8_t)(i == 4u), .result = -2
        };
        if (pthread_create(&workers[i], 0,
                wait_set_finish_race_worker, &args[i]) != 0)
            return -1;
    }

    for (uint32_t mode = PROS_WAIT_SET_ANY; mode <= PROS_WAIT_SET_ALL; ++mode) {
        for (uint32_t round = 0u; round < WAIT_SET_CONCURRENCY_ROUNDS; ++round) {
            uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
            uint32_t winner = PROS_WAIT_WINNER_NONE;
            uint32_t claimers = 0u;
            if (pros_wait_set_init(&set, ((uint64_t)mode << 40) + round + 1u,
                                   4u, mode) != 0 ||
                !wait_set_barrier(&barrier) ||
                !wait_set_barrier(&barrier))
                return -1;

            for (uint32_t i = 0u; i < 5u; ++i) {
                if (args[i].result == 1)
                    ++claimers;
                else if (args[i].result != 0)
                    return -1;
            }
            if (claimers != 1u ||
                pros_wait_completion_read(&set.completion,
                    &outcome, &winner) != 1)
                return -1;
            if (args[4].result == 1) {
                if (outcome != PROS_WAIT_OUTCOME_TIMED_OUT ||
                    winner != PROS_WAIT_WINNER_NONE)
                    return -1;
            } else if (outcome != PROS_WAIT_OUTCOME_SIGNALED) {
                return -1;
            }
            if (mode == PROS_WAIT_SET_ANY &&
                outcome == PROS_WAIT_OUTCOME_SIGNALED &&
                (winner >= 4u || args[winner].result != 1))
                return -1;
            if (mode == PROS_WAIT_SET_ALL &&
                winner != PROS_WAIT_WINNER_NONE)
                return -1;
        }
    }

    for (uint32_t i = 0u; i < 5u; ++i)
        if (pthread_join(workers[i], &worker_result) != 0 || worker_result)
            return -1;
    (void)pthread_barrier_destroy(&barrier);
    return 0;
}

int main(void)
{
#define RUN_TEST(test_fn) do { \
    if ((test_fn)() != 0) { \
        fprintf(stderr, "wait coordinator lifecycle: %s failed\n", #test_fn); \
        return 1; \
    } \
} while (0)
    RUN_TEST(completion_winner_contract_test);
    RUN_TEST(wait_set_aggregation_contract_test);
    RUN_TEST(wait_set_concurrent_signal_test);
    RUN_TEST(wait_set_finish_signal_race_test);
    RUN_TEST(registration_consistency_test);
    RUN_TEST(registration_wait_mode_test);
    RUN_TEST(registration_owner_ops_test);
    RUN_TEST(registration_link_claim_test);
    RUN_TEST(registration_partial_publish_abort_test);
    RUN_TEST(registration_empty_abort_test);
    RUN_TEST(registration_capacity_test);
    RUN_TEST(registration_terminal_guard_test);
    RUN_TEST(registration_coordinator_binding_test);
    RUN_TEST(lifecycle_test);
    RUN_TEST(partial_arming_abort_test);
    RUN_TEST(empty_arming_abort_test);
    RUN_TEST(coordinator_read_corruption_test);
    RUN_TEST(coordinator_mutation_corruption_test);
    RUN_TEST(claim_race_test);
    RUN_TEST(arming_notification_recheck_test);
    RUN_TEST(deferred_model_interleaving_test);
    RUN_TEST(deferred_model_capacity_and_lifetime_test);
    RUN_TEST(deferred_model_producer_idle_race_test);
    RUN_TEST(deferred_notification_queue_contract_test);
    RUN_TEST(deferred_notification_queue_owned_lifetime_test);
    RUN_TEST(deferred_notification_queue_concurrency_test);
    RUN_TEST(deferred_worker_gate_contract_test);
    RUN_TEST(deferred_worker_gate_race_test);
#undef RUN_TEST
    puts("wait registration: generation, per-link publish/claim/drain, partial and empty abort, refcount, duplicate-link and capacity invariants PASS");
    printf("wait coordinator lifecycle: ARMING/PENDING/COMPLETED/DRAINING/RETIRED and partial/empty-abort invariants PASS\n");
    puts("deferred worker model: producer/idle interleavings, delayed EVENT signal, queue saturation, coalescing, stale generation and teardown pin PASS");
    printf("deferred worker model producer/idle race: %u rounds: PASS\n", DEFERRED_MODEL_RACE_ROUNDS);
    printf("wait-set concurrent signal: %u rounds per mode, 4 workers: PASS\n",
           WAIT_SET_CONCURRENCY_ROUNDS);
    printf("wait-set timeout/signal race: %u rounds per mode, 5 workers: PASS\n",
           WAIT_SET_CONCURRENCY_ROUNDS);
    printf("wait coordinator race: %u rounds, %u competing completion sources: PASS\n",
           ROUNDS, CLAIMERS);
    return 0;
}
