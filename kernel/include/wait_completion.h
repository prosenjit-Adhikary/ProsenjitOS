#ifndef PROSENJIT_WAIT_COMPLETION_H
#define PROSENJIT_WAIT_COMPLETION_H

#include <stdint.h>

struct pros_thread;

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
#define PROS_WAIT_SET_MAX_OBJECTS 64u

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
        outcome > PROS_WAIT_OUTCOME_REVOKED ||
        (winner_index != PROS_WAIT_WINNER_NONE &&
         (winner_index >= PROS_WAIT_SET_MAX_OBJECTS ||
          outcome != PROS_WAIT_OUTCOME_SIGNALED)))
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
        completion->reserved != 0u ||
        completion->outcome < PROS_WAIT_OUTCOME_SIGNALED ||
        completion->outcome > PROS_WAIT_OUTCOME_REVOKED ||
        (completion->winner_index != PROS_WAIT_WINNER_NONE &&
         (completion->winner_index >= PROS_WAIT_SET_MAX_OBJECTS ||
          completion->outcome != PROS_WAIT_OUTCOME_SIGNALED)))
        return -1;
    if (outcome_out)
        *outcome_out = completion->outcome;
    if (winner_index_out)
        *winner_index_out = completion->winner_index;
    return 1;
}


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
    volatile uint64_t signaled_mask;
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
    uint64_t bit;
    uint64_t mask;
    uint64_t previous;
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

    bit = 1ULL << object_index;
    mask = set->object_count == 64u ? UINT64_MAX :
           ((1ULL << set->object_count) - 1ULL);
    previous = __atomic_fetch_or(&set->signaled_mask, bit, __ATOMIC_ACQ_REL);
    if ((previous & bit) != 0u)
        return 0;

    if (set->mode == PROS_WAIT_SET_ANY)
        return pros_wait_completion_claim(&set->completion,
            PROS_WAIT_OUTCOME_SIGNALED, object_index);

    uint64_t observed = previous | bit;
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


/*
 * Foundational multi-owner coordinator lifecycle contract.
 *
 * This small record deliberately does not own queue links, object references,
 * scheduler state, or timeout storage. It serializes publication/arming,
 * exactly-once terminal selection, and detach-drain accounting. Production
 * owner backends must still retain each object before publishing its link,
 * hold only their own owner lock while linking/unlinking, and never acquire an
 * owner lock while holding this coordinator lock.
 */
#define PROS_WAIT_REGISTRATION_MAX_LINKS (PROS_WAIT_SET_MAX_OBJECTS + 1u) /* reserve one deadline link */

enum pros_wait_coordinator_state {
    PROS_WAIT_COORDINATOR_EMPTY = 0u,
    PROS_WAIT_COORDINATOR_ARMING = 1u,
    PROS_WAIT_COORDINATOR_PENDING = 2u,
    PROS_WAIT_COORDINATOR_COMPLETING = 3u,
    PROS_WAIT_COORDINATOR_COMPLETED = 4u,
    PROS_WAIT_COORDINATOR_DRAINING = 5u,
    PROS_WAIT_COORDINATOR_RETIRED = 6u,
};

struct pros_wait_coordinator {
    volatile uint32_t lock;
    uint32_t state;
    uint64_t generation;
    uint32_t expected_links;
    uint32_t published_links;
    uint32_t drained_links;
    uint32_t outcome;
    uint32_t winner_index;
    uint32_t wait_mode;
    uint32_t wait_object_count;
    uint64_t signaled_mask;
};

/* An unbound registration carries a canonical, all-zero EMPTY coordinator. */
static inline void pros_wait_coordinator_init_empty(
    struct pros_wait_coordinator *coordinator)
{
    if (!coordinator)
        return;
    coordinator->lock = 0u;
    coordinator->state = PROS_WAIT_COORDINATOR_EMPTY;
    coordinator->generation = 0u;
    coordinator->expected_links = 0u;
    coordinator->published_links = 0u;
    coordinator->drained_links = 0u;
    coordinator->outcome = PROS_WAIT_OUTCOME_NONE;
    coordinator->winner_index = PROS_WAIT_WINNER_NONE;
    coordinator->wait_mode = PROS_WAIT_SET_ANY;
    coordinator->wait_object_count = 0u;
    coordinator->signaled_mask = 0u;
}

static inline int pros_wait_coordinator_is_empty(
    const struct pros_wait_coordinator *coordinator)
{
    return coordinator &&
           __atomic_load_n(&coordinator->lock, __ATOMIC_ACQUIRE) == 0u &&
           coordinator->state == PROS_WAIT_COORDINATOR_EMPTY &&
           coordinator->generation == 0u &&
           coordinator->expected_links == 0u &&
           coordinator->published_links == 0u &&
           coordinator->drained_links == 0u &&
           coordinator->outcome == PROS_WAIT_OUTCOME_NONE &&
           coordinator->winner_index == PROS_WAIT_WINNER_NONE &&
           coordinator->wait_mode == PROS_WAIT_SET_ANY &&
           coordinator->wait_object_count == 0u &&
           coordinator->signaled_mask == 0u;
}

static inline void pros_wait_coordinator_lock(
    struct pros_wait_coordinator *coordinator)
{
    uint32_t expected;
    do {
        expected = 0u;
        if (__atomic_compare_exchange_n(&coordinator->lock, &expected, 1u,
                                        0, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED))
            return;
        __asm__ volatile ("pause");
    } while (1);
}

static inline void pros_wait_coordinator_unlock(
    struct pros_wait_coordinator *coordinator)
{
    __atomic_store_n(&coordinator->lock, 0u, __ATOMIC_RELEASE);
}

/*
 * Validate coordinator state while its lock is held. Mutators must reject
 * corrupt counters/results before advancing the lifecycle.
 */
static inline int pros_wait_coordinator_consistent_locked(
    const struct pros_wait_coordinator *coordinator)
{
    uint32_t state, outcome, winner;
    uint64_t object_mask;
    if (!coordinator || coordinator->generation == 0u ||
        coordinator->expected_links == 0u ||
        coordinator->expected_links > PROS_WAIT_REGISTRATION_MAX_LINKS ||
        coordinator->published_links > coordinator->expected_links ||
        coordinator->drained_links > coordinator->published_links ||
        (coordinator->wait_mode != PROS_WAIT_SET_ANY &&
         coordinator->wait_mode != PROS_WAIT_SET_ALL) ||
        coordinator->wait_object_count == 0u ||
        coordinator->wait_object_count > PROS_WAIT_SET_MAX_OBJECTS ||
        coordinator->wait_object_count > coordinator->expected_links)
        return 0;
    object_mask = coordinator->wait_object_count == 64u ? UINT64_MAX :
        ((1ULL << coordinator->wait_object_count) - 1ULL);
    if ((coordinator->signaled_mask & ~object_mask) != 0u ||
        (coordinator->wait_mode == PROS_WAIT_SET_ANY &&
         coordinator->signaled_mask != 0u) ||
        (coordinator->state == PROS_WAIT_COORDINATOR_PENDING &&
         coordinator->wait_mode == PROS_WAIT_SET_ALL &&
         coordinator->signaled_mask == object_mask))
        return 0;
    state = coordinator->state;
    outcome = coordinator->outcome;
    winner = coordinator->winner_index;
    if (state < PROS_WAIT_COORDINATOR_ARMING ||
        state > PROS_WAIT_COORDINATOR_RETIRED ||
        state == PROS_WAIT_COORDINATOR_COMPLETING)
        return 0;
    if (winner != PROS_WAIT_WINNER_NONE &&
        (winner >= PROS_WAIT_SET_MAX_OBJECTS ||
         outcome != PROS_WAIT_OUTCOME_SIGNALED))
        return 0;
    switch (state) {
    case PROS_WAIT_COORDINATOR_ARMING:
        return outcome == PROS_WAIT_OUTCOME_NONE &&
               winner == PROS_WAIT_WINNER_NONE &&
               coordinator->drained_links == 0u;
    case PROS_WAIT_COORDINATOR_PENDING:
        return coordinator->published_links == coordinator->expected_links &&
               coordinator->drained_links == 0u &&
               outcome == PROS_WAIT_OUTCOME_NONE &&
               winner == PROS_WAIT_WINNER_NONE;
    case PROS_WAIT_COORDINATOR_COMPLETED:
        return coordinator->published_links == coordinator->expected_links &&
               coordinator->drained_links == 0u &&
               outcome >= PROS_WAIT_OUTCOME_SIGNALED &&
               outcome <= PROS_WAIT_OUTCOME_REVOKED;
    case PROS_WAIT_COORDINATOR_DRAINING:
        if (outcome == PROS_WAIT_OUTCOME_NONE)
            return winner == PROS_WAIT_WINNER_NONE;
        return coordinator->published_links == coordinator->expected_links &&
               outcome >= PROS_WAIT_OUTCOME_SIGNALED &&
               outcome <= PROS_WAIT_OUTCOME_REVOKED;
    case PROS_WAIT_COORDINATOR_RETIRED:
        if (coordinator->drained_links != coordinator->published_links)
            return 0;
        if (outcome == PROS_WAIT_OUTCOME_NONE)
            return winner == PROS_WAIT_WINNER_NONE;
        return coordinator->published_links == coordinator->expected_links &&
               outcome >= PROS_WAIT_OUTCOME_SIGNALED &&
               outcome <= PROS_WAIT_OUTCOME_REVOKED;
    default:
        return 0;
    }
}

/* Initialize before the record is published to any owner. */
static inline int pros_wait_coordinator_init(
    struct pros_wait_coordinator *coordinator, uint64_t generation,
    uint32_t expected_links)
{
    if (!coordinator || generation == 0u || expected_links == 0u ||
        expected_links > PROS_WAIT_REGISTRATION_MAX_LINKS)
        return -1;
    coordinator->lock = 0u;
    coordinator->generation = generation;
    coordinator->expected_links = expected_links;
    coordinator->published_links = 0u;
    coordinator->drained_links = 0u;
    coordinator->outcome = PROS_WAIT_OUTCOME_NONE;
    coordinator->winner_index = PROS_WAIT_WINNER_NONE;
    coordinator->wait_mode = PROS_WAIT_SET_ANY;
    coordinator->wait_object_count = expected_links > PROS_WAIT_SET_MAX_OBJECTS
        ? PROS_WAIT_SET_MAX_OBJECTS : expected_links;
    coordinator->signaled_mask = 0u;
    coordinator->state = PROS_WAIT_COORDINATOR_ARMING;
    return 0;
}

/* Select the wait-set contract before any owner link is published. */
static inline int pros_wait_coordinator_set_mode(
    struct pros_wait_coordinator *coordinator, uint64_t generation,
    uint32_t mode, uint32_t object_count)
{
    int rc = -1;
    if (!coordinator || generation == 0u ||
        (mode != PROS_WAIT_SET_ANY && mode != PROS_WAIT_SET_ALL) ||
        object_count == 0u || object_count > PROS_WAIT_SET_MAX_OBJECTS)
        return -1;
    pros_wait_coordinator_lock(coordinator);
    if (pros_wait_coordinator_consistent_locked(coordinator) &&
        coordinator->generation == generation &&
        coordinator->state == PROS_WAIT_COORDINATOR_ARMING &&
        coordinator->published_links == 0u &&
        object_count <= coordinator->expected_links) {
        coordinator->wait_mode = mode;
        coordinator->wait_object_count = object_count;
        coordinator->signaled_mask = 0u;
        rc = 0;
    }
    pros_wait_coordinator_unlock(coordinator);
    return rc;
}

/* Signal one object index. ALL remains pending until every object is ready. */
static inline int pros_wait_coordinator_claim_object(
    struct pros_wait_coordinator *coordinator, uint64_t generation,
    uint32_t object_index)
{
    int rc = 0;
    uint64_t bit, mask, observed;
    if (!coordinator || generation == 0u)
        return -1;
    pros_wait_coordinator_lock(coordinator);
    if (!pros_wait_coordinator_consistent_locked(coordinator) ||
        coordinator->generation != generation ||
        object_index >= coordinator->wait_object_count ||
        coordinator->state < PROS_WAIT_COORDINATOR_ARMING ||
        coordinator->state > PROS_WAIT_COORDINATOR_RETIRED) {
        rc = -1;
    } else if (coordinator->state == PROS_WAIT_COORDINATOR_ARMING) {
        rc = 0;
    } else if (coordinator->state != PROS_WAIT_COORDINATOR_PENDING) {
        rc = 0;
    } else {
        bit = 1ULL << object_index;
        observed = coordinator->signaled_mask;
        if (coordinator->wait_mode == PROS_WAIT_SET_ANY) {
            coordinator->state = PROS_WAIT_COORDINATOR_COMPLETING;
            coordinator->outcome = PROS_WAIT_OUTCOME_SIGNALED;
            coordinator->winner_index = object_index;
            coordinator->state = PROS_WAIT_COORDINATOR_COMPLETED;
            rc = 1;
        } else {
            coordinator->signaled_mask = observed | bit;
            mask = coordinator->wait_object_count == 64u ? UINT64_MAX :
                ((1ULL << coordinator->wait_object_count) - 1ULL);
            if ((coordinator->signaled_mask & mask) == mask) {
                coordinator->state = PROS_WAIT_COORDINATOR_COMPLETING;
                coordinator->outcome = PROS_WAIT_OUTCOME_SIGNALED;
                coordinator->winner_index = PROS_WAIT_WINNER_NONE;
                coordinator->state = PROS_WAIT_COORDINATOR_COMPLETED;
                rc = 1;
            } else {
                rc = (observed & bit) ? 0 : 2;
            }
        }
    }
    pros_wait_coordinator_unlock(coordinator);
    return rc;
}

/* Retract partial ALL readiness when a manual-reset event is reset. */
static inline int pros_wait_coordinator_clear_object(
    struct pros_wait_coordinator *coordinator, uint64_t generation,
    uint32_t object_index)
{
    int rc = -1;
    if (!coordinator || generation == 0u)
        return -1;
    pros_wait_coordinator_lock(coordinator);
    if (pros_wait_coordinator_consistent_locked(coordinator) &&
        coordinator->generation == generation &&
        coordinator->state == PROS_WAIT_COORDINATOR_PENDING &&
        coordinator->wait_mode == PROS_WAIT_SET_ALL &&
        object_index < coordinator->wait_object_count) {
        coordinator->signaled_mask &= ~(1ULL << object_index);
        rc = 0;
    }
    pros_wait_coordinator_unlock(coordinator);
    return rc;
}

/* Called after one owner link is fully published under that owner's lock. */
static inline int pros_wait_coordinator_publish_link(
    struct pros_wait_coordinator *coordinator, uint64_t generation)
{
    int rc = -1;
    if (!coordinator || generation == 0u)
        return -1;
    pros_wait_coordinator_lock(coordinator);
    if (pros_wait_coordinator_consistent_locked(coordinator) &&
        coordinator->generation == generation &&
        coordinator->state == PROS_WAIT_COORDINATOR_ARMING &&
        coordinator->published_links < coordinator->expected_links) {
        ++coordinator->published_links;
        rc = 0;
    }
    pros_wait_coordinator_unlock(coordinator);
    return rc;
}

/* No owner may complete the wait until every expected link is published. */
static inline int pros_wait_coordinator_arm(
    struct pros_wait_coordinator *coordinator, uint64_t generation)
{
    int rc = -1;
    if (!coordinator || generation == 0u)
        return -1;
    pros_wait_coordinator_lock(coordinator);
    if (pros_wait_coordinator_consistent_locked(coordinator) &&
        coordinator->generation == generation &&
        coordinator->state == PROS_WAIT_COORDINATOR_ARMING &&
        coordinator->published_links == coordinator->expected_links) {
        coordinator->state = PROS_WAIT_COORDINATOR_PENDING;
        rc = 0;
    }
    pros_wait_coordinator_unlock(coordinator);
    return rc;
}

/* Exactly one signal/timeout/cancel/revoke source may publish a result. */
static inline int pros_wait_coordinator_claim(
    struct pros_wait_coordinator *coordinator, uint64_t generation,
    uint32_t outcome, uint32_t winner_index)
{
    int rc = 0;
    if (!coordinator || generation == 0u ||
        outcome < PROS_WAIT_OUTCOME_SIGNALED ||
        outcome > PROS_WAIT_OUTCOME_REVOKED ||
        (winner_index != PROS_WAIT_WINNER_NONE &&
         (winner_index >= PROS_WAIT_SET_MAX_OBJECTS ||
          outcome != PROS_WAIT_OUTCOME_SIGNALED)))
        return -1;
    pros_wait_coordinator_lock(coordinator);
    if (!pros_wait_coordinator_consistent_locked(coordinator) ||
        coordinator->generation != generation) {
        rc = -1;
    } else if (coordinator->state == PROS_WAIT_COORDINATOR_PENDING) {
        coordinator->state = PROS_WAIT_COORDINATOR_COMPLETING;
        coordinator->outcome = outcome;
        coordinator->winner_index = winner_index;
        coordinator->state = PROS_WAIT_COORDINATOR_COMPLETED;
        rc = 1;
    } else if (coordinator->state == PROS_WAIT_COORDINATOR_ARMING) {
        /* Early owner notifications are advisory; the arming caller rechecks
         * every condition after all links have been published. */
        rc = 0;
    } else if (coordinator->state < PROS_WAIT_COORDINATOR_PENDING ||
               coordinator->state > PROS_WAIT_COORDINATOR_RETIRED) {
        rc = -1;
    }
    pros_wait_coordinator_unlock(coordinator);
    return rc;
}

/*
 * Abort a partially published ARMING transaction after setup failure.
 * The caller must detach every successfully published link before retire.
 * This path is distinct from a terminal wait result: no owner may claim it.
 */
static inline int pros_wait_coordinator_abort_arming(
    struct pros_wait_coordinator *coordinator, uint64_t generation)
{
    int rc = -1;
    if (!coordinator || generation == 0u)
        return -1;
    pros_wait_coordinator_lock(coordinator);
    if (pros_wait_coordinator_consistent_locked(coordinator) &&
        coordinator->generation == generation &&
        coordinator->state == PROS_WAIT_COORDINATOR_ARMING &&
        coordinator->published_links <= coordinator->expected_links) {
        coordinator->state = PROS_WAIT_COORDINATOR_DRAINING;
        coordinator->outcome = PROS_WAIT_OUTCOME_NONE;
        coordinator->winner_index = PROS_WAIT_WINNER_NONE;
        rc = 0;
    }
    pros_wait_coordinator_unlock(coordinator);
    return rc;
}

/* Begin cleanup only after the terminal result is immutable. */
static inline int pros_wait_coordinator_begin_drain(
    struct pros_wait_coordinator *coordinator, uint64_t generation)
{
    int rc = -1;
    if (!coordinator || generation == 0u)
        return -1;
    pros_wait_coordinator_lock(coordinator);
    if (pros_wait_coordinator_consistent_locked(coordinator) &&
        coordinator->generation == generation &&
        coordinator->state == PROS_WAIT_COORDINATOR_COMPLETED) {
        coordinator->state = PROS_WAIT_COORDINATOR_DRAINING;
        rc = 0;
    }
    pros_wait_coordinator_unlock(coordinator);
    return rc;
}

/* Called exactly once after one owner/deadline link is detached. */
static inline int pros_wait_coordinator_detach_link(
    struct pros_wait_coordinator *coordinator, uint64_t generation)
{
    int rc = -1;
    if (!coordinator || generation == 0u)
        return -1;
    pros_wait_coordinator_lock(coordinator);
    if (pros_wait_coordinator_consistent_locked(coordinator) &&
        coordinator->generation == generation &&
        coordinator->state == PROS_WAIT_COORDINATOR_DRAINING &&
        coordinator->drained_links < coordinator->published_links) {
        ++coordinator->drained_links;
        rc = 0;
    }
    pros_wait_coordinator_unlock(coordinator);
    return rc;
}

/* Retire only after every published link has been detached. */
static inline int pros_wait_coordinator_retire(
    struct pros_wait_coordinator *coordinator, uint64_t generation)
{
    int rc = -1;
    if (!coordinator || generation == 0u)
        return -1;
    pros_wait_coordinator_lock(coordinator);
    if (pros_wait_coordinator_consistent_locked(coordinator) &&
        coordinator->generation == generation &&
        coordinator->state == PROS_WAIT_COORDINATOR_DRAINING &&
        coordinator->drained_links == coordinator->published_links) {
        coordinator->state = PROS_WAIT_COORDINATOR_RETIRED;
        rc = 0;
    }
    pros_wait_coordinator_unlock(coordinator);
    return rc;
}

static inline int pros_wait_coordinator_read(
    const struct pros_wait_coordinator *coordinator, uint64_t generation,
    uint32_t *state_out, uint32_t *outcome_out, uint32_t *winner_index_out)
{
    struct pros_wait_coordinator *mutable_coordinator =
        (struct pros_wait_coordinator *)coordinator;
    uint32_t state, outcome, winner;
    int valid = 1;
    if (!coordinator || generation == 0u)
        return -1;
    pros_wait_coordinator_lock(mutable_coordinator);
    if (!pros_wait_coordinator_consistent_locked(coordinator)) {
        pros_wait_coordinator_unlock(mutable_coordinator);
        return -1;
    }
    state = coordinator->state;
    outcome = coordinator->outcome;
    winner = coordinator->winner_index;

    if (coordinator->generation != generation ||
        state < PROS_WAIT_COORDINATOR_ARMING ||
        state > PROS_WAIT_COORDINATOR_RETIRED ||
        coordinator->expected_links == 0u ||
        coordinator->expected_links > PROS_WAIT_REGISTRATION_MAX_LINKS ||
        coordinator->published_links > coordinator->expected_links ||
        coordinator->drained_links > coordinator->published_links ||
        state == PROS_WAIT_COORDINATOR_COMPLETING)
        valid = 0;

    if (valid && (state == PROS_WAIT_COORDINATOR_ARMING ||
                  state == PROS_WAIT_COORDINATOR_PENDING)) {
        if (outcome != PROS_WAIT_OUTCOME_NONE ||
            winner != PROS_WAIT_WINNER_NONE ||
            coordinator->drained_links != 0u ||
            (state == PROS_WAIT_COORDINATOR_PENDING &&
             coordinator->published_links != coordinator->expected_links))
            valid = 0;
    } else if (valid && (state == PROS_WAIT_COORDINATOR_COMPLETED ||
                         state == PROS_WAIT_COORDINATOR_DRAINING ||
                         state == PROS_WAIT_COORDINATOR_RETIRED)) {
        if (outcome == PROS_WAIT_OUTCOME_NONE) {
            if (winner != PROS_WAIT_WINNER_NONE ||
                state == PROS_WAIT_COORDINATOR_COMPLETED)
                valid = 0;
        } else if (outcome < PROS_WAIT_OUTCOME_SIGNALED ||
                   outcome > PROS_WAIT_OUTCOME_REVOKED ||
                   (winner != PROS_WAIT_WINNER_NONE &&
                    (winner >= PROS_WAIT_SET_MAX_OBJECTS ||
                     outcome != PROS_WAIT_OUTCOME_SIGNALED))) {
            valid = 0;
        }
        if (valid && outcome != PROS_WAIT_OUTCOME_NONE &&
            coordinator->published_links != coordinator->expected_links)
            valid = 0;
        if (valid && state == PROS_WAIT_COORDINATOR_COMPLETED &&
            coordinator->drained_links != 0u)
            valid = 0;
        if (valid && state == PROS_WAIT_COORDINATOR_RETIRED &&
            coordinator->drained_links != coordinator->published_links)
            valid = 0;
    } else if (valid) {
        valid = 0;
    }

    if (!valid) {
        pros_wait_coordinator_unlock(mutable_coordinator);
        return -1;
    }
    if (state_out)
        *state_out = state;
    if (outcome_out)
        *outcome_out = outcome;
    if (winner_index_out)
        *winner_index_out = winner;
    pros_wait_coordinator_unlock(mutable_coordinator);
    return 0;
}


enum pros_wait_registration_state {
    PROS_WAIT_REGISTRATION_EMPTY = 0u,
    PROS_WAIT_REGISTRATION_ACTIVE = 1u,
    PROS_WAIT_REGISTRATION_RETIRED = 2u,
};

struct pros_wait_registration;

struct pros_wait_registration_link;

/*
 * Optional per-link owner dispatch table. A table is trusted kernel-static
 * data; it is never accepted from a user pointer.
 *
 * Lock/lifetime contract:
 * - retain_owner and release_owner are called with this link's owner lock
 *   already held by the backend. They MUST NOT acquire or re-enter that lock.
 * - retain_owner must only take a non-finalizing strong reference; it must not
 *   publish a queue link or invoke callbacks into the owner.
 * - release_owner drops only this registration's strong reference. It MUST
 *   NOT synchronously destroy/finalize the owner, block, or re-enter the owner
 *   subsystem. If dropping the reference makes finalization necessary, the
 *   backend must defer it until after releasing the owner lock.
 * - publish_locked, validate_locked, claim_locked, detach_locked and
 *   cancel_locked run with the named owner's lock held. retry and
 *   preflight_cancel must follow their backend's documented lock convention.
 * - lock_owner/unlock_owner are paired by the generic drain path. They must
 *   acquire/release only the named owner's lock and preserve the lock state in
 *   the token. The coordinator never holds two owner locks simultaneously.
 * - recheck_locked runs under that same owner's lock after coordinator ARMING
 *   has transitioned to PENDING. It returns 1 when the condition is ready (and
 *   claims the terminal coordinator result), 0 when still unsignaled, or -1
 *   on validation/error. It must not detach links or publish scheduler state.
 * - The backend detaches its queue entry before calling registration detach;
 *   the registration helper clears metadata before release_owner is called.
 *
 * Existing single-owner registrations may continue using the legacy
 * thread-wide wait_ops tuple (ops == NULL). Multi-owner dispatch must use a
 * complete, kind-matched table on every published link. These callbacks are
 * not yet a license to dispatch multiple owners without a coordinator that
 * enforces the lock-order and lifetime rules above.
 */
struct pros_wait_owner_ops {
    uint32_t kind;
    /* Strong owner lifetime: retain before queue publication; release after detach. */
    int (*retain_owner)(void *owner);
    int (*release_owner)(void *owner);
    int (*publish_locked)(struct pros_wait_registration_link *link);
    int (*validate_locked)(const struct pros_wait_registration_link *link);
    int (*claim_locked)(struct pros_wait_registration_link *link,
                        uint32_t outcome);
    /* Recheck condition under owner lock; 1=claimed/ready, 0=not ready. */
    int (*recheck_locked)(struct pros_wait_registration_link *link);
    int (*retry)(struct pros_wait_registration_link *link);
    int (*preflight_cancel)(struct pros_wait_registration_link *link);
    int (*detach_locked)(struct pros_wait_registration_link *link);
    int (*cancel_locked)(struct pros_wait_registration_link *link);
    /*
     * Generic coordinator drain acquires exactly one owner's lock at a time.
     * The token preserves that backend's interrupt/lock state for unlock.
     */
    int (*lock_owner)(void *owner, uint64_t *lock_token);
    void (*unlock_owner)(void *owner, uint64_t lock_token);
    /*
     * Optional post-detach handoff. Called after this owner lock is released
     * but before its retained owner reference is dropped. The callback may
     * reacquire only this owner lock and must not publish the waiting thread
     * READY; it may enqueue a separately retained deferred notification.
     */
    void (*post_detach)(void *owner, struct pros_thread *thread,
                        uint64_t generation, uint32_t kind,
                        uint32_t link_index, uint32_t outcome,
                        uint32_t winner_index);
};

static inline int pros_wait_owner_ops_valid(
    const struct pros_wait_owner_ops *ops, uint32_t kind)
{
    return ops && kind != 0u && ops->kind == kind &&
           ops->retain_owner && ops->release_owner &&
           ops->publish_locked && ops->validate_locked && ops->claim_locked &&
           ops->recheck_locked && ops->retry &&
           ops->preflight_cancel && ops->detach_locked && ops->cancel_locked &&
           ops->lock_owner && ops->unlock_owner;
}

struct pros_wait_registration_link {
    struct pros_wait_registration *registration;
    uint64_t generation;
    void *owner;
    const struct pros_wait_owner_ops *ops;
    uint32_t kind;
    uint32_t linked;
    /* Coordinator accounting is monotonic for this link's active generation. */
    uint32_t coordinator_published;
    uint32_t coordinator_drained;
};

/*
 * Common lifetime record for a thread wait. The base reference belongs to
 * the blocked thread; every published owner/deadline link takes one reference
 * and must drop it only after detaching from its protected queue. Callers
 * serialize link-table mutations with the relevant registration/owner locks.
 * This record does not itself retain an opaque owner object: each backend must
 * acquire its object reference before attach and release it after detach.
 */
struct pros_wait_registration {
    struct pros_thread *thread;
    uint64_t generation;
    volatile uint32_t references;
    uint32_t state;
    uint32_t link_count;
    uint32_t coordinator_bound;
    uint32_t reserved;
    struct pros_wait_coordinator coordinator;
    struct pros_wait_registration_link links[PROS_WAIT_REGISTRATION_MAX_LINKS];
};

/*
 * Validate the complete registration/link-table invariant before mutation or
 * dereference. This is structural checking, not a substitute for the owner
 * lock protecting queue membership.
 */
static inline int pros_wait_registration_consistent(
    const struct pros_wait_registration *registration)
{
    uint32_t observed_links = 0u;
    if (!registration || registration->reserved != 0u ||
        registration->coordinator_bound > 1u)
        return 0;
    if (registration->coordinator_bound) {
        uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
        if (registration->generation == 0u ||
            pros_wait_coordinator_read(&registration->coordinator,
                registration->generation, &coordinator_state, 0, 0) != 0 ||
            coordinator_state == PROS_WAIT_COORDINATOR_EMPTY)
            return 0;
    } else if (!pros_wait_coordinator_is_empty(&registration->coordinator)) {
        return 0;
    }
    if (registration->state == PROS_WAIT_REGISTRATION_EMPTY ||
        registration->state == PROS_WAIT_REGISTRATION_RETIRED) {
        if (registration->thread || registration->references != 0u ||
            registration->link_count != 0u ||
            (registration->state == PROS_WAIT_REGISTRATION_EMPTY &&
             registration->generation != 0u))
            return 0;
        for (uint32_t i = 0u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
            const struct pros_wait_registration_link *link =
                &registration->links[i];
            if (link->registration || link->generation != 0u ||
                link->owner || link->ops || link->kind != 0u || link->linked != 0u ||
                link->coordinator_published != 0u ||
                link->coordinator_drained != 0u)
                return 0;
        }
        return 1;
    }
    if (registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        !registration->thread || registration->generation == 0u ||
        registration->link_count > PROS_WAIT_REGISTRATION_MAX_LINKS ||
        registration->references != registration->link_count + 1u)
        return 0;
    for (uint32_t i = 0u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
        const struct pros_wait_registration_link *link =
            &registration->links[i];
        if (link->linked == 0u) {
            if (link->registration || link->generation != 0u ||
                link->owner || link->ops || link->kind != 0u ||
                link->coordinator_published != 0u ||
                link->coordinator_drained != 0u)
                return 0;
            continue;
        }
        if (link->linked != 1u || link->registration != registration ||
            link->generation != registration->generation || !link->owner ||
            link->kind == 0u ||
            link->coordinator_published > 1u ||
            link->coordinator_drained > link->coordinator_published ||
            (!registration->coordinator_bound &&
             (link->coordinator_published || link->coordinator_drained)) ||
            (registration->coordinator_bound && !link->ops) ||
            (link->ops && !pros_wait_owner_ops_valid(link->ops, link->kind)))
            return 0;
        ++observed_links;
        for (uint32_t j = i + 1u; j < PROS_WAIT_REGISTRATION_MAX_LINKS; ++j) {
            const struct pros_wait_registration_link *other =
                &registration->links[j];
            if (other->linked == 1u && other->kind == link->kind &&
                other->owner == link->owner)
                return 0;
        }
    }
    return observed_links == registration->link_count;
}

static inline void pros_wait_registration_init_empty(
    struct pros_wait_registration *registration)
{
    if (!registration)
        return;
    registration->thread = 0;
    registration->generation = 0u;
    registration->references = 0u;
    registration->state = PROS_WAIT_REGISTRATION_EMPTY;
    registration->link_count = 0u;
    registration->coordinator_bound = 0u;
    registration->reserved = 0u;
    pros_wait_coordinator_init_empty(&registration->coordinator);
    for (uint32_t i = 0u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
        registration->links[i].registration = 0;
        registration->links[i].generation = 0u;
        registration->links[i].owner = 0;
        registration->links[i].ops = 0;
        registration->links[i].kind = 0u;
        registration->links[i].linked = 0u;
        registration->links[i].coordinator_published = 0u;
        registration->links[i].coordinator_drained = 0u;
    }
}

static inline int pros_wait_registration_reset(
    struct pros_wait_registration *registration)
{
    if (!pros_wait_registration_consistent(registration) ||
        registration->state == PROS_WAIT_REGISTRATION_ACTIVE ||
        registration->references != 0u || registration->link_count != 0u)
        return -1;
    if (registration->coordinator_bound) {
        uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
        if (pros_wait_coordinator_read(&registration->coordinator,
                registration->generation, &coordinator_state, 0, 0) != 0 ||
            coordinator_state != PROS_WAIT_COORDINATOR_RETIRED)
            return -1;
    }
    registration->thread = 0;
    registration->generation = 0u;
    registration->references = 0u;
    registration->state = PROS_WAIT_REGISTRATION_EMPTY;
    registration->link_count = 0u;
    registration->coordinator_bound = 0u;
    registration->reserved = 0u;
    pros_wait_coordinator_init_empty(&registration->coordinator);
    for (uint32_t i = 0u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
        registration->links[i].registration = 0;
        registration->links[i].generation = 0u;
        registration->links[i].owner = 0;
        registration->links[i].ops = 0;
        registration->links[i].kind = 0u;
        registration->links[i].linked = 0u;
        registration->links[i].coordinator_published = 0u;
        registration->links[i].coordinator_drained = 0u;
    }
    return 0;
}

static inline int pros_wait_registration_begin(
    struct pros_wait_registration *registration, struct pros_thread *thread,
    uint64_t generation)
{
    if (!pros_wait_registration_consistent(registration) || !thread ||
        generation == 0u ||
        registration->state == PROS_WAIT_REGISTRATION_ACTIVE)
        return -1;
    /* A retired coordinator belongs only to the previous generation. */
    registration->coordinator_bound = 0u;
    pros_wait_coordinator_init_empty(&registration->coordinator);
    registration->thread = thread;
    registration->generation = generation;
    registration->references = 1u; /* blocked-thread/base ownership */
    registration->state = PROS_WAIT_REGISTRATION_ACTIVE;
    return 0;
}

/*
 * Start a wait whose expected owner/deadline links are known before any
 * publication. The coordinator and registration share one generation.
 * Legacy single-owner callers continue to use pros_wait_registration_begin().
 */
static inline int pros_wait_registration_begin_coordinated(
    struct pros_wait_registration *registration, struct pros_thread *thread,
    uint64_t generation, uint32_t expected_links)
{
    if (!registration || expected_links == 0u ||
        expected_links > PROS_WAIT_REGISTRATION_MAX_LINKS ||
        pros_wait_registration_begin(registration, thread, generation) != 0)
        return -1;
    if (pros_wait_coordinator_init(&registration->coordinator, generation,
                                   expected_links) != 0) {
        /* begin() owns only the base reference here; no link is published. */
        registration->references = 0u;
        registration->state = PROS_WAIT_REGISTRATION_RETIRED;
        registration->thread = 0;
        pros_wait_coordinator_init_empty(&registration->coordinator);
        return -1;
    }
    registration->coordinator_bound = 1u;
    return 0;
}

/* Returns the generation-matched coordinator only for an active registration. */
static inline struct pros_wait_coordinator *
pros_wait_registration_coordinator(struct pros_wait_registration *registration,
                                   uint64_t generation)
{
    if (!registration || generation == 0u ||
        !pros_wait_registration_consistent(registration) ||
        registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        !registration->coordinator_bound ||
        registration->generation != generation ||
        registration->coordinator.generation != generation)
        return 0;
    return &registration->coordinator;
}

/*
 * Account a successfully published owner queue link. The backend calls this
 * only after publish_locked has committed the queue entry, while still holding
 * that owner's lock. It never acquires an owner lock. The coordinator lock
 * serializes publication across distinct owners.
 */
static inline int pros_wait_registration_publish_link(
    struct pros_wait_registration_link *link)
{
    struct pros_wait_registration *registration;
    struct pros_wait_coordinator *coordinator;
    int rc = -1;
    if (!link || !link->linked || !link->registration)
        return -1;
    registration = link->registration;
    if (!registration->coordinator_bound || !link->ops ||
        !pros_wait_owner_ops_valid(link->ops, link->kind) ||
        link->generation == 0u ||
        registration->generation != link->generation ||
        !pros_wait_registration_consistent(registration))
        return -1;
    coordinator = &registration->coordinator;
    pros_wait_coordinator_lock(coordinator);
    if (pros_wait_coordinator_consistent_locked(coordinator) &&
        coordinator->generation == link->generation &&
        coordinator->state == PROS_WAIT_COORDINATOR_ARMING &&
        coordinator->published_links < coordinator->expected_links &&
        link->linked && link->registration == registration &&
        link->generation == registration->generation &&
        !link->coordinator_published && !link->coordinator_drained) {
        ++coordinator->published_links;
        link->coordinator_published = 1u;
        rc = 0;
    }
    pros_wait_coordinator_unlock(coordinator);
    return rc;
}

/*
 * Claim the shared terminal result from one published owner link. The caller
 * holds exactly this link's owner lock. For SIGNALED, the link's immutable
 * registration slot is recorded as the winner index. A claim during ARMING
 * returns zero; the owner must recheck readiness after the coordinator arms.
 */
/*
 * Arm a complete registration only after every expected typed owner link is
 * attached and accounted as published. This is the registration-level gate;
 * callers must perform the persistent-condition recheck immediately after it.
 * No owner lock may be held while this helper runs.
 */
static inline int pros_wait_registration_arm(
    struct pros_wait_registration *registration, uint64_t generation)
{
    uint32_t published = 0u;
    if (!registration || generation == 0u ||
        !pros_wait_registration_consistent(registration) ||
        registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        !registration->coordinator_bound ||
        registration->generation != generation ||
        !registration->thread ||
        registration->link_count != registration->coordinator.expected_links ||
        registration->references != registration->link_count + 1u)
        return -1;

    for (uint32_t i = 0u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
        const struct pros_wait_registration_link *link =
            &registration->links[i];
        if (!link->linked)
            continue;
        if (link->generation != generation || !link->ops ||
            !pros_wait_owner_ops_valid(link->ops, link->kind) ||
            !link->coordinator_published || link->coordinator_drained)
            return -1;
        ++published;
    }
    if (published != registration->link_count)
        return -1;

    struct pros_wait_coordinator *coordinator = &registration->coordinator;
    int rc = -1;
    pros_wait_coordinator_lock(coordinator);
    if (pros_wait_coordinator_consistent_locked(coordinator) &&
        coordinator->generation == generation &&
        coordinator->state == PROS_WAIT_COORDINATOR_ARMING &&
        coordinator->expected_links == registration->link_count &&
        coordinator->published_links == registration->link_count &&
        coordinator->drained_links == 0u) {
        coordinator->state = PROS_WAIT_COORDINATOR_PENDING;
        rc = 0;
    }
    pros_wait_coordinator_unlock(coordinator);
    return rc;
}

static inline int pros_wait_registration_claim_link(
    struct pros_wait_registration_link *link, uint32_t outcome)
{
    struct pros_wait_registration *registration;
    uint32_t winner_index = PROS_WAIT_WINNER_NONE;
    uint32_t found = 0u;

    if (!link || !link->linked || !link->registration)
        return -1;
    registration = link->registration;
    if (!registration->coordinator_bound || !link->ops ||
        !pros_wait_owner_ops_valid(link->ops, link->kind) ||
        link->generation == 0u ||
        registration->generation != link->generation ||
        link->coordinator_published != 1u ||
        link->coordinator_drained != 0u ||
        !pros_wait_registration_consistent(registration))
        return -1;

    if (outcome == PROS_WAIT_OUTCOME_SIGNALED) {
        for (uint32_t i = 0u; i < registration->link_count; ++i) {
            if (&registration->links[i] == link) {
                winner_index = i;
                ++found;
            }
        }
        if (found != 1u ||
            winner_index >= registration->coordinator.expected_links)
            return -1;
    }

    if (outcome == PROS_WAIT_OUTCOME_SIGNALED)
        return pros_wait_coordinator_claim_object(
            &registration->coordinator, link->generation, winner_index);
    return pros_wait_coordinator_claim(&registration->coordinator,
                                       link->generation, outcome,
                                       PROS_WAIT_WINNER_NONE);
}

/* Clear this object's partial WaitAll readiness after a manual-reset reset. */
static inline int pros_wait_registration_clear_link_signal(
    struct pros_wait_registration_link *link)
{
    struct pros_wait_registration *registration;
    uint32_t link_index = PROS_WAIT_WINNER_NONE;
    uint32_t matches = 0u;
    if (!link || !link->linked || !link->registration)
        return -1;
    registration = link->registration;
    if (!registration->coordinator_bound || !link->ops ||
        !pros_wait_owner_ops_valid(link->ops, link->kind) ||
        link->generation == 0u ||
        registration->generation != link->generation ||
        !pros_wait_registration_consistent(registration))
        return -1;
    for (uint32_t i = 0u; i < registration->link_count; ++i) {
        if (&registration->links[i] == link) {
            link_index = i;
            ++matches;
        }
    }
    if (matches != 1u ||
        link_index >= registration->coordinator.wait_object_count)
        return -1;
    return pros_wait_coordinator_clear_object(&registration->coordinator,
        link->generation, link_index);
}

/*
 * Account a queue link only after its owner queue entry has been detached.
 * The caller must have moved the coordinator to DRAINING first (or aborted
 * ARMING). Per-link state rejects duplicate drains.
 */
static inline int pros_wait_registration_drain_link(
    struct pros_wait_registration_link *link)
{
    struct pros_wait_registration *registration;
    struct pros_wait_coordinator *coordinator;
    int rc = -1;
    if (!link || !link->linked || !link->registration)
        return -1;
    registration = link->registration;
    if (!registration->coordinator_bound || !link->ops ||
        !pros_wait_owner_ops_valid(link->ops, link->kind) ||
        link->generation == 0u ||
        registration->generation != link->generation ||
        !pros_wait_registration_consistent(registration))
        return -1;
    coordinator = &registration->coordinator;
    pros_wait_coordinator_lock(coordinator);
    if (pros_wait_coordinator_consistent_locked(coordinator) &&
        coordinator->generation == link->generation &&
        coordinator->state == PROS_WAIT_COORDINATOR_DRAINING &&
        link->linked && link->registration == registration &&
        link->generation == registration->generation &&
        link->coordinator_published == 1u &&
        link->coordinator_drained == 0u &&
        coordinator->drained_links < coordinator->published_links) {
        ++coordinator->drained_links;
        link->coordinator_drained = 1u;
        rc = 0;
    }
    pros_wait_coordinator_unlock(coordinator);
    return rc;
}

/* Retire the coordinator after all registration links have been detached. */
static inline int pros_wait_registration_abort_coordinator(
    struct pros_wait_registration *registration, uint64_t generation)
{
    if (!registration || !registration->coordinator_bound ||
        registration->generation != generation)
        return -1;
    return pros_wait_coordinator_abort_arming(&registration->coordinator,
                                               generation);
}

static inline int pros_wait_registration_retire_coordinator(
    struct pros_wait_registration *registration, uint64_t generation)
{
    if (!registration || !registration->coordinator_bound ||
        registration->generation != generation ||
        registration->link_count != 0u)
        return -1;
    return pros_wait_coordinator_retire(&registration->coordinator,
                                        generation);
}

/*
 * Bind a trusted table to a registration slot. This is not owner-queue
 * publication and does not acquire the owner's strong reference. The backend
 * must retain the owner first, hold its owner lock while it publishes the
 * returned link, and unwind both operations on failure. Queue detach must
 * complete before registration_detach() and the backend's owner release.
 */
static inline int pros_wait_registration_attach_with_ops(
    struct pros_wait_registration *registration, uint32_t kind, void *owner,
    const struct pros_wait_owner_ops *ops)
{
    if (!pros_wait_owner_ops_valid(ops, kind) ||
        !pros_wait_registration_consistent(registration) ||
        registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        registration->generation == 0u || !registration->thread ||
        !owner || registration->references == UINT32_MAX ||
        registration->link_count >= PROS_WAIT_REGISTRATION_MAX_LINKS)
        return -1;
    for (uint32_t i = 0u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
        if (registration->links[i].linked &&
            registration->links[i].kind == kind &&
            registration->links[i].owner == owner)
            return -1;
    }
    for (uint32_t i = 0u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
        if (!registration->links[i].linked) {
            registration->links[i].registration = registration;
            registration->links[i].generation = registration->generation;
            registration->links[i].owner = owner;
            registration->links[i].ops = ops;
            registration->links[i].kind = kind;
            registration->links[i].linked = 1u;
            registration->links[i].coordinator_published = 0u;
            registration->links[i].coordinator_drained = 0u;
            ++registration->link_count;
            ++registration->references;
            return 0;
        }
    }
    return -1;
}

/* Legacy single-owner path: per-link dispatch remains deliberately absent. */
static inline int pros_wait_registration_attach(
    struct pros_wait_registration *registration, uint32_t kind, void *owner)
{
    if (!pros_wait_registration_consistent(registration) ||
        registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        registration->generation == 0u || !registration->thread ||
        kind == 0u || !owner || registration->references == UINT32_MAX ||
        registration->link_count >= PROS_WAIT_REGISTRATION_MAX_LINKS)
        return -1;
    for (uint32_t i = 0u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
        if (registration->links[i].linked &&
            registration->links[i].kind == kind &&
            registration->links[i].owner == owner)
            return -1;
    }
    for (uint32_t i = 0u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
        if (!registration->links[i].linked) {
            registration->links[i].registration = registration;
            registration->links[i].generation = registration->generation;
            registration->links[i].owner = owner;
            registration->links[i].ops = 0;
            registration->links[i].kind = kind;
            registration->links[i].linked = 1u;
            registration->links[i].coordinator_published = 0u;
            registration->links[i].coordinator_drained = 0u;
            ++registration->link_count;
            ++registration->references;
            return 0;
        }
    }
    return -1;
}

static inline int pros_wait_registration_detach(
    struct pros_wait_registration *registration, uint32_t kind, void *owner)
{
    if (!pros_wait_registration_consistent(registration) ||
        registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        !owner || kind == 0u || registration->references < 2u ||
        registration->link_count == 0u)
        return -1;
    for (uint32_t i = 0u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
        struct pros_wait_registration_link *link = &registration->links[i];
        if (!link->linked || link->kind != kind || link->owner != owner)
            continue;
        /*
         * A coordinator-published queue entry must be accounted as drained
         * before its registration metadata and generation are discarded.
         */
        if (registration->coordinator_bound &&
            link->coordinator_published != link->coordinator_drained)
            return -1;
        link->registration = 0;
        link->generation = 0u;
        link->owner = 0;
        link->ops = 0;
        link->kind = 0u;
        link->linked = 0u;
        link->coordinator_published = 0u;
        link->coordinator_drained = 0u;
        --registration->link_count;
        --registration->references;
        return 0;
    }
    return -1;
}

static inline int pros_wait_registration_abort(
    struct pros_wait_registration *registration)
{
    if (!pros_wait_registration_consistent(registration) ||
        registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        registration->references != 1u || registration->link_count != 0u ||
        !registration->thread || registration->coordinator_bound)
        return -1;
    registration->references = 0u;
    registration->state = PROS_WAIT_REGISTRATION_RETIRED;
    registration->thread = 0;
    return 0;
}

static inline int pros_wait_registration_retire(
    struct pros_wait_registration *registration)
{
    if (!pros_wait_registration_consistent(registration) ||
        registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        registration->link_count != 0u || registration->references != 1u ||
        registration->generation == 0u || !registration->thread)
        return -1;
    if (registration->coordinator_bound) {
        uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
        if (pros_wait_coordinator_read(&registration->coordinator,
                registration->generation, &coordinator_state, 0, 0) != 0 ||
            coordinator_state != PROS_WAIT_COORDINATOR_RETIRED)
            return -1;
    }
    registration->references = 0u;
    registration->state = PROS_WAIT_REGISTRATION_RETIRED;
    registration->thread = 0;
    return 0;
}

static inline int pros_wait_registration_has_link(
    const struct pros_wait_registration *registration,
    const struct pros_thread *thread, uint64_t generation,
    uint32_t kind, const void *owner)
{
    if (!pros_wait_registration_consistent(registration) || !thread ||
        !owner || kind == 0u ||
        registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        registration->thread != thread || registration->generation == 0u ||
        registration->generation != generation ||
        registration->references != registration->link_count + 1u ||
        registration->link_count == 0u)
        return 0;
    for (uint32_t i = 0u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
        const struct pros_wait_registration_link *link =
            &registration->links[i];
        if (link->linked && link->registration == registration &&
            link->generation == generation && link->kind == kind &&
            link->owner == owner)
            return 1;
    }
    return 0;
}

static inline struct pros_wait_registration_link *
pros_wait_registration_find_link(struct pros_wait_registration *registration,
                                 uint32_t kind, const void *owner)
{
    if (!pros_wait_registration_consistent(registration) ||
        registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        kind == 0u || !owner)
        return 0;
    for (uint32_t i = 0u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
        struct pros_wait_registration_link *link = &registration->links[i];
        if (link->linked && link->registration == registration &&
            link->generation == registration->generation &&
            link->kind == kind && link->owner == owner)
            return link;
    }
    return 0;
}

static inline int pros_wait_registration_link_valid(
    const struct pros_wait_registration_link *link,
    const struct pros_thread *thread, uint64_t generation,
    uint32_t kind, const void *owner)
{
    const struct pros_wait_registration *registration;
    if (!link || !thread || !owner || kind == 0u ||
        !link->linked || link->kind != kind || link->owner != owner ||
        link->generation == 0u || link->generation != generation)
        return 0;
    registration = link->registration;
    if (!pros_wait_registration_consistent(registration) ||
        registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        registration->thread != thread ||
        registration->generation != generation ||
        registration->references != registration->link_count + 1u ||
        registration->link_count == 0u)
        return 0;
    for (uint32_t i = 0u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
        if (&registration->links[i] == link)
            return 1;
    }
    return 0;
}

static inline int pros_wait_registration_idle(
    const struct pros_wait_registration *registration)
{
    if (!pros_wait_registration_consistent(registration))
        return 0;
    if (registration->coordinator_bound) {
        uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
        if (pros_wait_coordinator_read(&registration->coordinator,
                registration->generation, &coordinator_state, 0, 0) != 0 ||
            coordinator_state != PROS_WAIT_COORDINATOR_RETIRED)
            return 0;
    }
    return (registration->state == PROS_WAIT_REGISTRATION_EMPTY ||
            registration->state == PROS_WAIT_REGISTRATION_RETIRED) &&
           registration->references == 0u && registration->link_count == 0u &&
           registration->thread == 0;
}


/*
 * Bounded deferred completion notification queue.
 *
 * Producers enqueue only after claiming a terminal coordinator result and
 * after dropping the owner lock. The token is generation-pinned: consumers
 * must compare it with the thread's current wait generation before draining.
 * The borrowed push path owns no thread reference; its caller must retain
 * the blocked-thread lifetime until consumption/abandonment. The owned push
 * path transfers one strong reference into the queue and pop transfers it to
 * the consumer. A full queue is a retry condition, never success; failed or
 * duplicate owned insertions release their attempted reference after unlock.
 * Retain callbacks run before the queue lock and therefore require the caller
 * to hold an independent lifetime guard while the pointer is stabilized.
 * Never invoke an owned retain callback while holding an owner lock that is
 * also used by the object's reference-count implementation (EVENT currently
 * shares the object lock). Callers must exclude local IRQ preemption around
 * each queue operation; the atomic lock serializes CPUs, while IRQ exclusion
 * prevents same-CPU interrupt re-entry from spinning on a lock held by the
 * interrupted context. An ISR may call these helpers only with IRQs disabled.
 */
/*
 * Single-worker park gate for the deferred completion service.
 *
 * Worker ordering is mandatory:
 *   observed = pros_wait_worker_gate_observe(gate);
 *   drain the work queue until empty;
 *   with local IRQs disabled, call prepare_park(gate, observed);
 *   if it returns 0, execute STI; HLT as one adjacent instruction pair.
 *
 * Producers publish queue state before calling signal(). A return value of
 * one means a park transition was cancelled and the platform wake path must
 * ensure the target CPU observes it. Zero means the worker is already active.
 * This gate does not provide an SMP IPI, queue lock, or thread lifetime pin.
 */
#define PROS_WAIT_WORKER_GATE_RUNNING 0u
#define PROS_WAIT_WORKER_GATE_PARKING 1u
#define PROS_WAIT_WORKER_GATE_PARKED  2u
#define PROS_WAIT_WORKER_GATE_STOPPING 3u
#define PROS_WAIT_WORKER_GATE_FAILED  4u

struct pros_wait_worker_gate {
    volatile uint64_t sequence;
    volatile uint32_t state;
};

/* Initialize before publishing the gate to any producer or worker. */
static inline int pros_wait_worker_gate_init(
    struct pros_wait_worker_gate *gate)
{
    if (!gate)
        return -1;
    __atomic_store_n(&gate->sequence, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&gate->state, PROS_WAIT_WORKER_GATE_RUNNING,
                     __ATOMIC_RELEASE);
    return 0;
}

/* Snapshot BEFORE checking/draining the work queue. */
static inline uint64_t pros_wait_worker_gate_observe(
    const struct pros_wait_worker_gate *gate)
{
    return gate ? __atomic_load_n(&gate->sequence, __ATOMIC_ACQUIRE) : 0u;
}

/*
 * Called by a producer only after it has published work. Returns 1 when it
 * cancelled PARKING/PARKED and a platform wake is required, 0 when the worker
 * is already active, and -1 after shutdown/failure.
 */
static inline int pros_wait_worker_gate_signal(
    struct pros_wait_worker_gate *gate)
{
    if (!gate)
        return -1;
    for (;;) {
        uint32_t state = __atomic_load_n(&gate->state, __ATOMIC_ACQUIRE);
        if (state == PROS_WAIT_WORKER_GATE_STOPPING ||
            state == PROS_WAIT_WORKER_GATE_FAILED)
            return -1;
        if (state != PROS_WAIT_WORKER_GATE_RUNNING &&
            state != PROS_WAIT_WORKER_GATE_PARKING &&
            state != PROS_WAIT_WORKER_GATE_PARKED)
            return -1;
        __atomic_add_fetch(&gate->sequence, 1u, __ATOMIC_RELEASE);
        state = __atomic_load_n(&gate->state, __ATOMIC_ACQUIRE);
        if (state == PROS_WAIT_WORKER_GATE_RUNNING)
            return 0;
        if (state == PROS_WAIT_WORKER_GATE_STOPPING ||
            state == PROS_WAIT_WORKER_GATE_FAILED)
            return -1;
        if (state != PROS_WAIT_WORKER_GATE_PARKING &&
            state != PROS_WAIT_WORKER_GATE_PARKED)
            return -1;
        uint32_t expected = state;
        if (__atomic_compare_exchange_n(&gate->state, &expected,
                PROS_WAIT_WORKER_GATE_RUNNING, 0,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return 1;
    }
}

/*
 * Called after queue drain with local IRQs disabled. Returns 0 only when the
 * caller may execute its adjacent STI;HLT pair, 1 when it must keep running,
 * and -1 for invalid lifecycle state. A producer racing PARKING changes the
 * state back to RUNNING, causing the final CAS to fail rather than lose wake.
 */
static inline int pros_wait_worker_gate_prepare_park(
    struct pros_wait_worker_gate *gate, uint64_t observed_sequence)
{
    uint32_t expected = PROS_WAIT_WORKER_GATE_RUNNING;
    if (!gate || !__atomic_compare_exchange_n(&gate->state, &expected,
            PROS_WAIT_WORKER_GATE_PARKING, 0,
            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return -1;

    if (__atomic_load_n(&gate->sequence, __ATOMIC_ACQUIRE) !=
        observed_sequence) {
        __atomic_store_n(&gate->state, PROS_WAIT_WORKER_GATE_RUNNING,
                         __ATOMIC_RELEASE);
        return 1;
    }

    expected = PROS_WAIT_WORKER_GATE_PARKING;
    if (!__atomic_compare_exchange_n(&gate->state, &expected,
            PROS_WAIT_WORKER_GATE_PARKED, 0,
            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return expected == PROS_WAIT_WORKER_GATE_RUNNING ? 1 : -1;
    return 0;
}

/* The worker calls this immediately after STI;HLT returns from an interrupt. */
static inline int pros_wait_worker_gate_resume(
    struct pros_wait_worker_gate *gate)
{
    if (!gate)
        return -1;
    uint32_t state = __atomic_load_n(&gate->state, __ATOMIC_ACQUIRE);
    if (state == PROS_WAIT_WORKER_GATE_PARKED) {
        uint32_t expected = PROS_WAIT_WORKER_GATE_PARKED;
        if (__atomic_compare_exchange_n(&gate->state, &expected,
                PROS_WAIT_WORKER_GATE_RUNNING, 0,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return 0;
        state = expected;
    }
    if (state == PROS_WAIT_WORKER_GATE_RUNNING)
        return 0;
    if (state == PROS_WAIT_WORKER_GATE_STOPPING)
        return 1;
    return -1;
}

/*
 * Request orderly worker stop. Returns 1 when a parked/parking worker must
 * be woken to observe STOPPING, 0 when already active/stopping, and -1 after
 * failure or for an invalid state. This does not drain queued tokens.
 */
static inline int pros_wait_worker_gate_stop(
    struct pros_wait_worker_gate *gate)
{
    if (!gate)
        return -1;
    for (;;) {
        uint32_t state = __atomic_load_n(&gate->state, __ATOMIC_ACQUIRE);
        if (state == PROS_WAIT_WORKER_GATE_STOPPING)
            return 0;
        if (state == PROS_WAIT_WORKER_GATE_FAILED)
            return -1;
        if (state != PROS_WAIT_WORKER_GATE_RUNNING &&
            state != PROS_WAIT_WORKER_GATE_PARKING &&
            state != PROS_WAIT_WORKER_GATE_PARKED)
            return -1;
        uint32_t expected = state;
        if (__atomic_compare_exchange_n(&gate->state, &expected,
                PROS_WAIT_WORKER_GATE_STOPPING, 0,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return (state == PROS_WAIT_WORKER_GATE_PARKING ||
                    state == PROS_WAIT_WORKER_GATE_PARKED) ? 1 : 0;
    }
}

/* Permanently quarantine a broken worker gate; wake if it may be parked. */
static inline int pros_wait_worker_gate_fail(
    struct pros_wait_worker_gate *gate)
{
    if (!gate)
        return -1;
    for (;;) {
        uint32_t state = __atomic_load_n(&gate->state, __ATOMIC_ACQUIRE);
        if (state == PROS_WAIT_WORKER_GATE_FAILED)
            return 0;
        if (state != PROS_WAIT_WORKER_GATE_RUNNING &&
            state != PROS_WAIT_WORKER_GATE_PARKING &&
            state != PROS_WAIT_WORKER_GATE_PARKED &&
            state != PROS_WAIT_WORKER_GATE_STOPPING)
            return -1;
        uint32_t expected = state;
        if (__atomic_compare_exchange_n(&gate->state, &expected,
                PROS_WAIT_WORKER_GATE_FAILED, 0,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return (state == PROS_WAIT_WORKER_GATE_PARKING ||
                    state == PROS_WAIT_WORKER_GATE_PARKED) ? 1 : 0;
    }
}

/*
 * Deterministic state-machine regression for the worker park gate. This
 * validates the observable transitions only; it does not claim a platform
 * wake/IPI implementation or production worker integration.
 */
static inline int pros_wait_worker_gate_selftest(void)
{
    struct pros_wait_worker_gate gate;
    uint64_t observed;

    if (pros_wait_worker_gate_init(&gate) != 0)
        return -1;

    /*
     * A producer publishes work after the worker snapshots the sequence but
     * before it enters PARKING. The stale snapshot must reject the park.
     */
    observed = pros_wait_worker_gate_observe(&gate);
    if (observed != 0u ||
        pros_wait_worker_gate_signal(&gate) != 0 ||
        pros_wait_worker_gate_prepare_park(&gate, observed) != 1 ||
        __atomic_load_n(&gate.state, __ATOMIC_ACQUIRE) !=
            PROS_WAIT_WORKER_GATE_RUNNING)
        return -1;

    /* With a fresh snapshot, parking is allowed; a parked producer wakes it. */
    observed = pros_wait_worker_gate_observe(&gate);
    if (observed != 1u ||
        pros_wait_worker_gate_prepare_park(&gate, observed) != 0 ||
        __atomic_load_n(&gate.state, __ATOMIC_ACQUIRE) !=
            PROS_WAIT_WORKER_GATE_PARKED ||
        pros_wait_worker_gate_signal(&gate) != 1 ||
        __atomic_load_n(&gate.state, __ATOMIC_ACQUIRE) !=
            PROS_WAIT_WORKER_GATE_RUNNING ||
        pros_wait_worker_gate_resume(&gate) != 0)
        return -1;

    /* Shutdown/failure are terminal and cannot be mistaken for a wake. */
    if (pros_wait_worker_gate_stop(&gate) != 0 ||
        pros_wait_worker_gate_resume(&gate) != 1 ||
        pros_wait_worker_gate_fail(&gate) != 0 ||
        pros_wait_worker_gate_signal(&gate) != -1)
        return -1;
    return 0;
}

#define PROS_WAIT_DEFERRED_QUEUE_CAPACITY 64u

typedef int (*pros_wait_deferred_retain_fn)(void *thread);
typedef void (*pros_wait_deferred_release_fn)(void *thread);

struct pros_wait_deferred_token {
    void *thread;
    uint64_t generation;
    /* Non-NULL only when this token owns one strong thread reference. */
    pros_wait_deferred_release_fn release;
};

struct pros_wait_deferred_queue {
    volatile uint32_t lock;
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    uint32_t reserved_count;
    struct pros_wait_deferred_token entries[
        PROS_WAIT_DEFERRED_QUEUE_CAPACITY];
};

/*
 * A reservation owns one unit of queue capacity, but no thread reference.
 * The producer acquires its thread pin while the owner lock is held, then
 * commits the pin after dropping that lock. Contention leaves the reservation
 * active so the producer can retry without losing a claimed notification.
 */
struct pros_wait_deferred_reservation {
    struct pros_wait_deferred_queue *queue;
    uint32_t active;
};

/*
 * Never spin on this lock: a producer may run in interrupt context after
 * preempting the worker while it owns the queue. Contention is a retryable
 * result, not a reason to wait with interrupts disabled.
 */
static inline int pros_wait_deferred_queue_try_lock(
    struct pros_wait_deferred_queue *queue)
{
    uint32_t expected = 0u;
    return __atomic_compare_exchange_n(&queue->lock, &expected, 1u, 0,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static inline void pros_wait_deferred_queue_unlock(
    struct pros_wait_deferred_queue *queue)
{
    __atomic_store_n(&queue->lock, 0u, __ATOMIC_RELEASE);
}

/* Initialize only before the queue is published to producers/worker. */
static inline int pros_wait_deferred_queue_init(
    struct pros_wait_deferred_queue *queue)
{
    if (!queue)
        return -1;
    queue->head = 0u;
    queue->tail = 0u;
    queue->count = 0u;
    queue->reserved_count = 0u;
    for (uint32_t i = 0u; i < PROS_WAIT_DEFERRED_QUEUE_CAPACITY; ++i) {
        queue->entries[i].thread = 0;
        queue->entries[i].generation = 0u;
        queue->entries[i].release = 0;
    }
    __atomic_store_n(&queue->lock, 0u, __ATOMIC_RELEASE);
    return 0;
}

/* Validate the complete ring invariant before indexing or mutating it. */
static inline int pros_wait_deferred_queue_consistent_locked(
    const struct pros_wait_deferred_queue *queue)
{
    return queue &&
           queue->head < PROS_WAIT_DEFERRED_QUEUE_CAPACITY &&
           queue->tail < PROS_WAIT_DEFERRED_QUEUE_CAPACITY &&
           queue->count <= PROS_WAIT_DEFERRED_QUEUE_CAPACITY &&
           queue->reserved_count <=
               PROS_WAIT_DEFERRED_QUEUE_CAPACITY - queue->count &&
           queue->tail ==
               (queue->head + queue->count) %
                   PROS_WAIT_DEFERRED_QUEUE_CAPACITY;
}

/*
 * Internal insertion path. If release is non-NULL, ownership of one strong
 * reference transfers to the queue only on success. All rollback callbacks
 * run after dropping the queue lock to avoid lock-order inversion.
 */
static inline int pros_wait_deferred_queue_push_internal(
    struct pros_wait_deferred_queue *queue, void *thread,
    uint64_t generation, pros_wait_deferred_release_fn release)
{
    if (!queue || !thread || generation == 0u) {
        if (release && thread)
            release(thread);
        return -1;
    }
    if (!pros_wait_deferred_queue_try_lock(queue)) {
        if (release) release(thread);
        return -4; /* retry: queue lock is held by another context */
    }
    if (!pros_wait_deferred_queue_consistent_locked(queue)) {
        pros_wait_deferred_queue_unlock(queue);
        if (release) release(thread);
        return -1;
    }
    for (uint32_t i = 0u, slot = queue->head; i < queue->count; ++i) {
        const struct pros_wait_deferred_token *entry = &queue->entries[slot];
        if (entry->thread == thread && entry->generation == generation) {
            pros_wait_deferred_queue_unlock(queue);
            if (release) release(thread);
            return 1;
        }
        slot = (slot + 1u) % PROS_WAIT_DEFERRED_QUEUE_CAPACITY;
    }
    if (queue->count + queue->reserved_count >=
        PROS_WAIT_DEFERRED_QUEUE_CAPACITY) {
        pros_wait_deferred_queue_unlock(queue);
        if (release) release(thread);
        return -2;
    }
    queue->entries[queue->tail].thread = thread;
    queue->entries[queue->tail].generation = generation;
    queue->entries[queue->tail].release = release;
    queue->tail = (queue->tail + 1u) % PROS_WAIT_DEFERRED_QUEUE_CAPACITY;
    ++queue->count;
    pros_wait_deferred_queue_unlock(queue);
    return 0;
}

/*
 * Borrowed-token compatibility path. The caller remains responsible for the
 * thread lifetime until the token is consumed; production callers should use
 * push_owned after first stabilizing the pointer under its owner lock.
 */
static inline int pros_wait_deferred_queue_push(
    struct pros_wait_deferred_queue *queue, void *thread,
    uint64_t generation)
{
    return pros_wait_deferred_queue_push_internal(queue, thread, generation,
                                                   0);
}

/*
 * Retain before taking the queue lock. The caller must already have a valid
 * reference/owner lock that makes thread safe to dereference during retain.
 * Returns 0 inserted, 1 duplicate (the attempted ref is released), -2 full
 * (the attempted ref is released; caller keeps its retry obligation), -3
 * retain failed, or -1 invalid/corrupt. On success the queue owns that ref.
 */
static inline int pros_wait_deferred_queue_push_owned(
    struct pros_wait_deferred_queue *queue, void *thread,
    uint64_t generation, pros_wait_deferred_retain_fn retain,
    pros_wait_deferred_release_fn release)
{
    if (!queue || !thread || generation == 0u || !retain || !release)
        return -1;
    if (retain(thread) != 0)
        return -3;
    return pros_wait_deferred_queue_push_internal(queue, thread, generation,
                                                   release);
}

/*
 * Transfer a reference that the producer already acquired while holding the
 * owner lock (or another lifetime guard). This is the lock-order-safe path for
 * owners whose reference-count lock is the same lock as their waiter queue:
 * acquire the reference before dropping that lock, then call this helper
 * after unlock. The helper consumes the supplied reference on every outcome:
 * success transfers it to the queue; duplicate, full, or invalid insertion
 * releases it after the queue lock is dropped. Callers must keep the
 * generation/retry obligation independently when the return is nonzero.
 */
static inline int pros_wait_deferred_queue_push_pre_retained(
    struct pros_wait_deferred_queue *queue, void *thread,
    uint64_t generation, pros_wait_deferred_release_fn release)
{
    if (!release)
        return -1;
    return pros_wait_deferred_queue_push_internal(queue, thread, generation,
                                                   release);
}

/*
 * Reserve one bounded queue slot before a producer claims a terminal wait
 * outcome. Returns 0 on success, -2 when all capacity is committed/reserved,
 * -4 on try-lock contention, and -1 on invalid/corrupt state.
 */
static inline int pros_wait_deferred_queue_reserve(
    struct pros_wait_deferred_queue *queue,
    struct pros_wait_deferred_reservation *reservation)
{
    if (!queue || !reservation || reservation->active ||
        reservation->queue)
        return -1;
    if (!pros_wait_deferred_queue_try_lock(queue))
        return -4;
    if (!pros_wait_deferred_queue_consistent_locked(queue)) {
        pros_wait_deferred_queue_unlock(queue);
        return -1;
    }
    if (queue->count + queue->reserved_count >=
        PROS_WAIT_DEFERRED_QUEUE_CAPACITY) {
        pros_wait_deferred_queue_unlock(queue);
        return -2;
    }
    ++queue->reserved_count;
    reservation->queue = queue;
    reservation->active = 1u;
    pros_wait_deferred_queue_unlock(queue);
    return 0;
}

/*
 * Cancel an unused reservation. Contention and corruption leave the token
 * active so the caller can retry; successful cancellation is exactly once.
 */
static inline int pros_wait_deferred_queue_cancel_reservation(
    struct pros_wait_deferred_reservation *reservation)
{
    if (!reservation || !reservation->active || !reservation->queue)
        return -1;
    struct pros_wait_deferred_queue *queue = reservation->queue;
    if (!pros_wait_deferred_queue_try_lock(queue))
        return -4;
    if (!pros_wait_deferred_queue_consistent_locked(queue) ||
        queue->reserved_count == 0u) {
        pros_wait_deferred_queue_unlock(queue);
        return -1;
    }
    --queue->reserved_count;
    reservation->queue = 0;
    reservation->active = 0u;
    pros_wait_deferred_queue_unlock(queue);
    return 0;
}

/*
 * Commit a pre-retained thread pin into its reserved slot. On lock contention
 * the reservation and pin remain caller-owned and untouched (-4). On success
 * the queue takes the pin. A duplicate consumes the reservation and releases
 * the redundant pin after unlocking. Corruption never consumes either.
 */
static inline int pros_wait_deferred_queue_commit_pre_retained(
    struct pros_wait_deferred_reservation *reservation, void *thread,
    uint64_t generation, pros_wait_deferred_release_fn release)
{
    if (!reservation || !reservation->active || !reservation->queue ||
        !thread || generation == 0u || !release)
        return -1;
    struct pros_wait_deferred_queue *queue = reservation->queue;
    if (!pros_wait_deferred_queue_try_lock(queue))
        return -4;
    if (!pros_wait_deferred_queue_consistent_locked(queue) ||
        queue->reserved_count == 0u ||
        queue->count >= PROS_WAIT_DEFERRED_QUEUE_CAPACITY) {
        pros_wait_deferred_queue_unlock(queue);
        return -1;
    }
    for (uint32_t i = 0u, slot = queue->head; i < queue->count; ++i) {
        const struct pros_wait_deferred_token *entry = &queue->entries[slot];
        if (entry->thread == thread && entry->generation == generation) {
            --queue->reserved_count;
            reservation->queue = 0;
            reservation->active = 0u;
            pros_wait_deferred_queue_unlock(queue);
            release(thread);
            return 1;
        }
        slot = (slot + 1u) % PROS_WAIT_DEFERRED_QUEUE_CAPACITY;
    }
    --queue->reserved_count;
    queue->entries[queue->tail].thread = thread;
    queue->entries[queue->tail].generation = generation;
    queue->entries[queue->tail].release = release;
    queue->tail = (queue->tail + 1u) % PROS_WAIT_DEFERRED_QUEUE_CAPACITY;
    ++queue->count;
    reservation->queue = 0;
    reservation->active = 0u;
    pros_wait_deferred_queue_unlock(queue);
    return 0;
}

/* Release a popped token's transferred strong reference exactly once. */
static inline int pros_wait_deferred_token_release(
    struct pros_wait_deferred_token *token)
{
    if (!token || !token->thread)
        return -1;
    /* Even a stale/corrupt generation must not leak an owned reference. */
    void *thread = token->thread;
    pros_wait_deferred_release_fn release = token->release;
    token->thread = 0;
    token->generation = 0u;
    token->release = 0;
    if (release)
        release(thread);
    return 0;
}

/* Returns 1 with a token, 0 when empty, -2 when contended (retry), or -1
 * for invalid/corrupt state. A successful pop transfers ownership to caller.
 */
static inline int pros_wait_deferred_queue_pop(
    struct pros_wait_deferred_queue *queue,
    struct pros_wait_deferred_token *token_out)
{
    if (!queue || !token_out)
        return -1;
    if (!pros_wait_deferred_queue_try_lock(queue))
        return -2; /* worker retries; never spin behind an interrupt producer */
    if (!pros_wait_deferred_queue_consistent_locked(queue)) {
        pros_wait_deferred_queue_unlock(queue);
        return -1;
    }
    if (queue->count == 0u) {
        pros_wait_deferred_queue_unlock(queue);
        return 0;
    }
    *token_out = queue->entries[queue->head];
    if (!token_out->thread || token_out->generation == 0u) {
        pros_wait_deferred_queue_unlock(queue);
        return -1;
    }
    queue->entries[queue->head].thread = 0;
    queue->entries[queue->head].generation = 0u;
    queue->entries[queue->head].release = 0;
    queue->head = (queue->head + 1u) % PROS_WAIT_DEFERRED_QUEUE_CAPACITY;
    --queue->count;
    pros_wait_deferred_queue_unlock(queue);
    return 1;
}

struct pros_wait_deferred_selftest_ref {
    uint32_t references;
};

static inline int pros_wait_deferred_selftest_retain(void *opaque)
{
    struct pros_wait_deferred_selftest_ref *ref =
        (struct pros_wait_deferred_selftest_ref *)opaque;
    if (!ref || ref->references == 0u || ref->references == UINT32_MAX)
        return -1;
    ++ref->references;
    return 0;
}

static inline void pros_wait_deferred_selftest_release(void *opaque)
{
    struct pros_wait_deferred_selftest_ref *ref =
        (struct pros_wait_deferred_selftest_ref *)opaque;
    if (ref && ref->references > 1u)
        --ref->references;
}

/*
 * Exercise the actual bounded ring and reference-transfer implementation in
 * the boot self-test: duplicate, saturation, interrupt-style contention,
 * pop ownership, and exactly-once release.
 */
static inline int pros_wait_deferred_queue_selftest(void)
{
    struct pros_wait_deferred_queue queue;
    struct pros_wait_deferred_selftest_ref ref = { 1u };
    struct pros_wait_deferred_token token = { 0, 0u, 0 };

    if (pros_wait_deferred_queue_init(&queue) != 0 ||
        pros_wait_deferred_queue_push_owned(&queue, &ref, 1u,
            pros_wait_deferred_selftest_retain,
            pros_wait_deferred_selftest_release) != 0 ||
        ref.references != 2u ||
        pros_wait_deferred_queue_push_owned(&queue, &ref, 1u,
            pros_wait_deferred_selftest_retain,
            pros_wait_deferred_selftest_release) != 1 ||
        ref.references != 2u ||
        pros_wait_deferred_queue_pop(&queue, &token) != 1 ||
        token.thread != &ref || token.generation != 1u ||
        pros_wait_deferred_token_release(&token) != 0 ||
        token.thread || ref.references != 1u)
        return -1;

    for (uint64_t generation = 2u;
         generation < 2u + PROS_WAIT_DEFERRED_QUEUE_CAPACITY;
         ++generation) {
        if (pros_wait_deferred_queue_push_owned(&queue, &ref, generation,
                pros_wait_deferred_selftest_retain,
                pros_wait_deferred_selftest_release) != 0)
            return -2;
    }
    if (queue.count != PROS_WAIT_DEFERRED_QUEUE_CAPACITY ||
        ref.references != PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u ||
        pros_wait_deferred_queue_push_owned(&queue, &ref,
            2u + PROS_WAIT_DEFERRED_QUEUE_CAPACITY,
            pros_wait_deferred_selftest_retain,
            pros_wait_deferred_selftest_release) != -2 ||
        ref.references != PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u)
        return -3;

    for (uint32_t i = 0u; i < PROS_WAIT_DEFERRED_QUEUE_CAPACITY; ++i) {
        if (pros_wait_deferred_queue_pop(&queue, &token) != 1 ||
            token.thread != &ref ||
            pros_wait_deferred_token_release(&token) != 0 ||
            token.thread)
            return -4;
    }
    if (queue.count != 0u || ref.references != 1u)
        return -5;

    /*
     * Reservation guarantees capacity across the owner-unlock handoff:
     * reserved capacity blocks ordinary pushes, commit is retryable on lock
     * contention without consuming the pin, and cancellation is exactly once.
     */
    struct pros_wait_deferred_reservation reservation = { 0, 0u };
    for (uint64_t generation = 200u;
         generation < 200u + PROS_WAIT_DEFERRED_QUEUE_CAPACITY - 1u;
         ++generation) {
        if (pros_wait_deferred_queue_push_owned(&queue, &ref, generation,
                pros_wait_deferred_selftest_retain,
                pros_wait_deferred_selftest_release) != 0)
            return -9;
    }
    if (pros_wait_deferred_queue_reserve(&queue, &reservation) != 0 ||
        queue.count + queue.reserved_count !=
            PROS_WAIT_DEFERRED_QUEUE_CAPACITY ||
        pros_wait_deferred_queue_push_owned(&queue, &ref, 300u,
            pros_wait_deferred_selftest_retain,
            pros_wait_deferred_selftest_release) != -2 ||
        ref.references != PROS_WAIT_DEFERRED_QUEUE_CAPACITY)
        return -10;

    if (pros_wait_deferred_selftest_retain(&ref) != 0)
        return -11;
    __atomic_store_n(&queue.lock, 1u, __ATOMIC_RELEASE);
    int commit_contended = pros_wait_deferred_queue_commit_pre_retained(
        &reservation, &ref, 301u, pros_wait_deferred_selftest_release);
    __atomic_store_n(&queue.lock, 0u, __ATOMIC_RELEASE);
    if (commit_contended != -4 || !reservation.active ||
        reservation.queue != &queue ||
        ref.references != PROS_WAIT_DEFERRED_QUEUE_CAPACITY + 1u ||
        pros_wait_deferred_queue_commit_pre_retained(
            &reservation, &ref, 301u,
            pros_wait_deferred_selftest_release) != 0 ||
        reservation.active || reservation.queue ||
        queue.count != PROS_WAIT_DEFERRED_QUEUE_CAPACITY ||
        queue.reserved_count != 0u)
        return -12;

    for (uint32_t i = 0u; i < PROS_WAIT_DEFERRED_QUEUE_CAPACITY; ++i) {
        if (pros_wait_deferred_queue_pop(&queue, &token) != 1 ||
            pros_wait_deferred_token_release(&token) != 0)
            return -13;
    }
    if (ref.references != 1u ||
        pros_wait_deferred_queue_reserve(&queue, &reservation) != 0)
        return -14;

    /* Cancellation contention must preserve the live reservation exactly. */
    __atomic_store_n(&queue.lock, 1u, __ATOMIC_RELEASE);
    int cancel_contended =
        pros_wait_deferred_queue_cancel_reservation(&reservation);
    __atomic_store_n(&queue.lock, 0u, __ATOMIC_RELEASE);
    if (cancel_contended != -4 || !reservation.active ||
        reservation.queue != &queue || queue.reserved_count != 1u ||
        pros_wait_deferred_queue_cancel_reservation(&reservation) != 0 ||
        reservation.active || reservation.queue ||
        pros_wait_deferred_queue_cancel_reservation(&reservation) != -1 ||
        queue.reserved_count != 0u)
        return -15;

    /* Simulate an IRQ producer preempting a worker that owns the queue lock. */
    __atomic_store_n(&queue.lock, 1u, __ATOMIC_RELEASE);
    int contended = pros_wait_deferred_queue_push_owned(&queue, &ref, 99u,
        pros_wait_deferred_selftest_retain,
        pros_wait_deferred_selftest_release);
    __atomic_store_n(&queue.lock, 0u, __ATOMIC_RELEASE);
    if (contended != -4 || ref.references != 1u ||
        pros_wait_deferred_queue_push_owned(&queue, &ref, 0u,
            pros_wait_deferred_selftest_retain,
            pros_wait_deferred_selftest_release) != -1 ||
        ref.references != 1u ||
        !pros_wait_deferred_queue_consistent_locked(&queue))
        return -6;

    /*
     * A malformed head token must fail closed without consuming the entry
     * or leaving the queue lock held; repairing the token must permit retry.
     */
    uint32_t saved_head = queue.head;
    queue.entries[saved_head].thread = &ref;
    queue.entries[saved_head].generation = 0u;
    queue.entries[saved_head].release = 0;
    queue.tail = (saved_head + 1u) % PROS_WAIT_DEFERRED_QUEUE_CAPACITY;
    queue.count = 1u;
    if (pros_wait_deferred_queue_pop(&queue, &token) != -1 ||
        queue.head != saved_head || queue.count != 1u ||
        __atomic_load_n(&queue.lock, __ATOMIC_ACQUIRE) != 0u)
        return -7;
    queue.entries[saved_head].generation = 100u;
    if (pros_wait_deferred_queue_pop(&queue, &token) != 1 ||
        token.thread != &ref || token.generation != 100u ||
        pros_wait_deferred_token_release(&token) != 0 ||
        queue.count != 0u ||
        !pros_wait_deferred_queue_consistent_locked(&queue))
        return -8;
    return 0;
}

#endif
