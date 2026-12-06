#ifndef PROSENJIT_WAIT_COMPLETION_H
#define PROSENJIT_WAIT_COMPLETION_H

#include <stdint.h>

/*
 * Shared single-winner completion primitive.
 *
 * This is deliberately only the arbitration record: it does not own a thread,
 * object reference, queue link, or deadline. The caller must keep all such
 * resources alive until every owner/timeout link is detached. Initial
 * integration is UP-only; the atomic state transition also prevents a second
 * winner if independent completion sources race in a later SMP design.
 */
#define PROS_WAIT_WINNER_NONE UINT32_MAX

enum pros_wait_completion_state {
    PROS_WAIT_COMPLETION_INVALID = 0u,
    PROS_WAIT_COMPLETION_PENDING = 1u,
    PROS_WAIT_COMPLETION_CLAIMING = 2u,
    PROS_WAIT_COMPLETION_DONE = 3u,
};

enum pros_wait_outcome {
    PROS_WAIT_OUTCOME_NONE = 0u,
    PROS_WAIT_OUTCOME_SIGNALED = 1u,
    PROS_WAIT_OUTCOME_TIMED_OUT = 2u,
    PROS_WAIT_OUTCOME_CANCELLED = 3u,
    PROS_WAIT_OUTCOME_TERMINATED = 4u,
    PROS_WAIT_OUTCOME_REVOKED = 5u,
};

struct pros_wait_completion {
    volatile uint32_t state;
    uint32_t outcome;
    uint32_t winner_index;
    uint32_t reserved;
    uint64_t generation;
};

/*
 * Initialize a fresh, unreachable record. Reinitialization is legal only
 * after all users and queue links from the previous generation are gone.
 */
static inline int pros_wait_completion_init(
    struct pros_wait_completion *completion, uint64_t generation)
{
    if (!completion || generation == 0u)
        return -1;
    completion->outcome = PROS_WAIT_OUTCOME_NONE;
    completion->winner_index = PROS_WAIT_WINNER_NONE;
    completion->reserved = 0u;
    completion->generation = generation;
    __atomic_store_n(&completion->state, PROS_WAIT_COMPLETION_PENDING,
                     __ATOMIC_RELEASE);
    return 0;
}

/*
 * Returns 1 to the unique winner, 0 if another source already won, and -1
 * for invalid input/state. CLAIMING reserves the record before result fields
 * are written; DONE is release-published only after both fields are stable.
 */
static inline int pros_wait_completion_claim(
    struct pros_wait_completion *completion, uint32_t outcome,
    uint32_t winner_index)
{
    uint32_t expected = PROS_WAIT_COMPLETION_PENDING;
    if (!completion || completion->generation == 0u ||
        outcome < PROS_WAIT_OUTCOME_SIGNALED ||
        outcome > PROS_WAIT_OUTCOME_REVOKED)
        return -1;

    if (!__atomic_compare_exchange_n(&completion->state, &expected,
                                     PROS_WAIT_COMPLETION_CLAIMING, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return expected == PROS_WAIT_COMPLETION_DONE ||
                       expected == PROS_WAIT_COMPLETION_CLAIMING
                   ? 0 : -1;

    completion->outcome = outcome;
    completion->winner_index = winner_index;
    __atomic_store_n(&completion->state, PROS_WAIT_COMPLETION_DONE,
                     __ATOMIC_RELEASE);
    return 1;
}

/*
 * Returns 1 for a fully published terminal result, 0 while pending/claiming,
 * and -1 for invalid/corrupt state. Output pointers are optional.
 */
static inline int pros_wait_completion_read(
    const struct pros_wait_completion *completion, uint32_t *outcome_out,
    uint32_t *winner_index_out)
{
    uint32_t state;
    if (!completion || completion->generation == 0u)
        return -1;
    state = __atomic_load_n(&completion->state, __ATOMIC_ACQUIRE);
    if (state == PROS_WAIT_COMPLETION_PENDING ||
        state == PROS_WAIT_COMPLETION_CLAIMING)
        return 0;
    if (state != PROS_WAIT_COMPLETION_DONE ||
        completion->outcome < PROS_WAIT_OUTCOME_SIGNALED ||
        completion->outcome > PROS_WAIT_OUTCOME_REVOKED)
        return -1;
    if (outcome_out)
        *outcome_out = completion->outcome;
    if (winner_index_out)
        *winner_index_out = completion->winner_index;
    return 1;
}


#define PROS_WAIT_SET_MAX_OBJECTS 32u

enum pros_wait_set_mode {
    PROS_WAIT_SET_ANY = 1u,
    PROS_WAIT_SET_ALL = 2u,
};

/*
 * Result aggregation only. Object references and per-owner queue links remain
 * the coordinator's responsibility and must outlive this record until every
 * registration has been detached. Different owner locks may report signals
 * concurrently, so the bitmap uses atomic fetch-or.
 */
struct pros_wait_set {
    struct pros_wait_completion completion;
    volatile uint32_t signaled_mask;
    uint32_t object_count;
    uint32_t mode;
    uint32_t reserved;
};

static inline int pros_wait_set_init(struct pros_wait_set *set,
                                     uint64_t generation,
                                     uint32_t object_count,
                                     uint32_t mode)
{
    if (!set || generation == 0u || object_count == 0u ||
        object_count > PROS_WAIT_SET_MAX_OBJECTS ||
        (mode != PROS_WAIT_SET_ANY && mode != PROS_WAIT_SET_ALL))
        return -1;
    set->signaled_mask = 0u;
    set->object_count = object_count;
    set->mode = mode;
    set->reserved = 0u;
    return pros_wait_completion_init(&set->completion, generation);
}

/*
 * Report one object becoming signaled. Returns 1 when this report completes
 * the wait, 0 when it is not yet complete or another outcome already won,
 * and -1 for malformed input/state. Repeated reports are idempotent.
 */
static inline int pros_wait_set_signal(struct pros_wait_set *set,
                                       uint32_t object_index)
{
    uint32_t bit;
    uint32_t mask;
    uint32_t previous;
    if (!set || set->object_count == 0u ||
        set->object_count > PROS_WAIT_SET_MAX_OBJECTS ||
        (set->mode != PROS_WAIT_SET_ANY && set->mode != PROS_WAIT_SET_ALL) ||
        object_index >= set->object_count || set->reserved != 0u)
        return -1;
    int completion_state =
        pros_wait_completion_read(&set->completion, 0, 0);
    if (completion_state == 1)
        return 0;
    if (completion_state != 0)
        return -1;

    bit = 1u << object_index;
    mask = set->object_count == 32u ? UINT32_MAX :
           ((1u << set->object_count) - 1u);
    previous = __atomic_fetch_or(&set->signaled_mask, bit, __ATOMIC_ACQ_REL);
    if ((previous & bit) != 0u)
        return 0;

    if (set->mode == PROS_WAIT_SET_ANY)
        return pros_wait_completion_claim(&set->completion,
            PROS_WAIT_OUTCOME_SIGNALED, object_index);

    uint32_t observed = previous | bit;
    if ((observed & mask) != mask)
        return 0;
    return pros_wait_completion_claim(&set->completion,
        PROS_WAIT_OUTCOME_SIGNALED, PROS_WAIT_WINNER_NONE);
}

static inline int pros_wait_set_finish(struct pros_wait_set *set,
                                       uint32_t outcome)
{
    if (!set || set->object_count == 0u ||
        set->object_count > PROS_WAIT_SET_MAX_OBJECTS ||
        (set->mode != PROS_WAIT_SET_ANY && set->mode != PROS_WAIT_SET_ALL) ||
        outcome < PROS_WAIT_OUTCOME_TIMED_OUT ||
        outcome > PROS_WAIT_OUTCOME_REVOKED)
        return -1;
    return pros_wait_completion_claim(&set->completion, outcome,
                                      PROS_WAIT_WINNER_NONE);
}

#endif
