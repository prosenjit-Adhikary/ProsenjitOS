#include <stddef.h>
#include "thread.h"
#include "syscall.h"
#include "ipc.h"
#include "heap.h"
#include "memory.h"
#include "paging.h"
#include "wait_completion.h"
#include "wait_worker.h"
#include "abi/windows_teb.h"

static uint64_t thread_irq_save(void) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static void thread_irq_restore(uint64_t flags) {
    __asm__ volatile ("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
}


static struct pros_thread *runq_head;
static struct pros_thread *runq_tail;
static struct pros_thread *current_thread;
static struct pros_thread *thread_registry;
static volatile uint8_t thread_scheduler_preemption_enabled;

/* IA32_KERNEL_GS_BASE holds the selected thread's user GS value while in CPL0. */
static void thread_write_kernel_gs_base(uint64_t value)
{
    uint32_t low = (uint32_t)value;
    uint32_t high = (uint32_t)(value >> 32);
    __asm__ volatile ("wrmsr" : : "c"(0xC0000102u), "a"(low), "d"(high) : "memory");
}

static int thread_waitable_notify(struct pros_thread *thread);

static void thread_process_anchor_finalizer(struct pros_object *object,
                                             void *context);

static int thread_ipc_wait_validate(struct pros_thread *thread, void *owner)
{
    return ipc_channel_waiter_valid((struct pros_ipc_channel *)owner,
                                    thread) ? 0 : -1;
}

static int thread_ipc_wait_preflight_cancel(
    struct pros_thread *thread, void *owner)
{
    return thread_ipc_wait_validate(thread, owner);
}

static int thread_ipc_wait_retry(struct pros_thread *thread, void *owner)
{
    (void)thread;
    return ipc_channel_wake_one((struct pros_ipc_channel *)owner);
}

static int thread_ipc_wait_cancel(struct pros_thread *thread, void *owner)
{
    return ipc_channel_cancel_waiter((struct pros_ipc_channel *)owner,
                                     thread);
}

static const struct pros_thread_wait_ops thread_ipc_wait_ops = {
    .validate = thread_ipc_wait_validate,
    .preflight_cancel = thread_ipc_wait_preflight_cancel,
    .retry = thread_ipc_wait_retry,
    .cancel = thread_ipc_wait_cancel,
};

static int thread_wait_selftest_validate(struct pros_thread *thread,
                                         void *owner)
{
    return thread && owner == thread ? 0 : -1;
}

static int thread_wait_selftest_preflight_cancel(
    struct pros_thread *thread, void *owner)
{
    return thread_wait_selftest_validate(thread, owner);
}

static int thread_wait_selftest_retry(struct pros_thread *thread, void *owner)
{
    return thread_wait_selftest_validate(thread, owner);
}

static int thread_wait_selftest_cancel(struct pros_thread *thread, void *owner)
{
    return thread_wait_selftest_validate(thread, owner);
}

static const struct pros_thread_wait_ops thread_wait_selftest_ops = {
    .validate = thread_wait_selftest_validate,
    .preflight_cancel = thread_wait_selftest_preflight_cancel,
    .retry = thread_wait_selftest_retry,
    .cancel = thread_wait_selftest_cancel,
};

static uint32_t thread_wait_owner_test_retain_calls;
static uint32_t thread_wait_owner_test_release_calls;
static uint32_t thread_wait_owner_test_publish_calls;
static uint32_t thread_wait_owner_test_claim_calls;
static uint8_t thread_wait_owner_test_fail_retain;
static uint8_t thread_wait_owner_test_fail_release;
static uint8_t thread_wait_owner_test_fail_publish;
static struct pros_wait_registration *thread_wait_owner_test_release_registration;
static uint32_t thread_wait_owner_test_release_expected_state;
static uint32_t thread_wait_owner_test_release_expected_links;
static uint8_t thread_wait_owner_test_release_state_ok;
static uint32_t thread_wait_owner_test_lock_depth;
static uint32_t thread_wait_owner_test_max_lock_depth;
static uint32_t thread_wait_owner_test_detach_calls;
static uint32_t thread_wait_owner_test_post_detach_calls;
static uint32_t thread_wait_owner_test_post_detach_last_index;
static uint32_t thread_wait_owner_test_post_detach_last_outcome;
static uint32_t thread_wait_owner_test_post_detach_last_winner;
static uint8_t thread_wait_owner_test_post_detach_state_ok;
static uint8_t thread_wait_owner_test_fail_detach;
static uint8_t thread_wait_owner_test_recheck_ready;

static int thread_wait_owner_test_lock(void *owner, uint64_t *lock_token)
{
    if (!owner || !lock_token || thread_wait_owner_test_lock_depth != 0u)
        return -1;
    *lock_token = 0x10u;
    ++thread_wait_owner_test_lock_depth;
    if (thread_wait_owner_test_lock_depth >
        thread_wait_owner_test_max_lock_depth)
        thread_wait_owner_test_max_lock_depth =
            thread_wait_owner_test_lock_depth;
    return 0;
}

static void thread_wait_owner_test_unlock(void *owner, uint64_t lock_token)
{
    if (!owner || lock_token != 0x10u ||
        thread_wait_owner_test_lock_depth != 1u) {
        thread_wait_owner_test_lock_depth = UINT32_MAX;
        return;
    }
    --thread_wait_owner_test_lock_depth;
}

static void thread_wait_owner_test_post_detach(
    void *owner, struct pros_thread *thread, uint64_t generation,
    uint32_t kind, uint32_t link_index, uint32_t outcome,
    uint32_t winner_index)
{
    if (!owner || !thread || generation == 0u || kind == 0u ||
        thread_wait_owner_test_lock_depth != 0u ||
        thread_wait_owner_test_release_calls !=
            thread_wait_owner_test_post_detach_calls)
        thread_wait_owner_test_post_detach_state_ok = 0u;
    thread_wait_owner_test_post_detach_last_index = link_index;
    thread_wait_owner_test_post_detach_last_outcome = outcome;
    thread_wait_owner_test_post_detach_last_winner = winner_index;
    ++thread_wait_owner_test_post_detach_calls;
}

static int thread_wait_owner_test_retain(void *owner)
{
    if (!owner)
        return -1;
    ++thread_wait_owner_test_retain_calls;
    if (thread_wait_owner_test_fail_retain) {
        thread_wait_owner_test_fail_retain = 0u;
        return -1;
    }
    return 0;
}

static int thread_wait_owner_test_release(void *owner)
{
    if (!owner)
        return -1;
    ++thread_wait_owner_test_release_calls;
    if (thread_wait_owner_test_lock_depth != 1u)
        thread_wait_owner_test_release_state_ok = 0u;
    if (thread_wait_owner_test_release_registration) {
        const struct pros_wait_registration *registration =
            thread_wait_owner_test_release_registration;
        if (!pros_wait_registration_consistent(registration)) {
            thread_wait_owner_test_release_state_ok = 0u;
        } else if (thread_wait_owner_test_release_expected_state == UINT32_MAX) {
            /* A multi-link drain releases refs after each detach: ACTIVE with
             * remaining links, then RETIRED only after the final link. */
            if (!((registration->state == PROS_WAIT_REGISTRATION_ACTIVE &&
                   registration->link_count != 0u) ||
                  (registration->state == PROS_WAIT_REGISTRATION_RETIRED &&
                   registration->link_count == 0u)))
                thread_wait_owner_test_release_state_ok = 0u;
        } else if (registration->state !=
                       thread_wait_owner_test_release_expected_state ||
                   registration->link_count !=
                       thread_wait_owner_test_release_expected_links) {
            thread_wait_owner_test_release_state_ok = 0u;
        }
    }
    if (thread_wait_owner_test_fail_release) {
        thread_wait_owner_test_fail_release = 0u;
        return -1;
    }
    return 0;
}

static int thread_wait_owner_test_publish(
    struct pros_wait_registration_link *link)
{
    ++thread_wait_owner_test_publish_calls;
    if (thread_wait_owner_test_fail_publish) {
        thread_wait_owner_test_fail_publish = 0u;
        return -1;
    }
    return link && link->linked == 1u && link->owner ? 0 : -1;
}

static int thread_wait_owner_test_validate(
    const struct pros_wait_registration_link *link)
{
    return link && link->linked == 1u && link->owner ? 0 : -1;
}

static int thread_wait_owner_test_claim(
    struct pros_wait_registration_link *link, uint32_t outcome);

static int thread_wait_owner_test_recheck_locked(
    struct pros_wait_registration_link *link)
{
    if (thread_wait_owner_test_lock_depth != 1u ||
        thread_wait_owner_test_validate(link) != 0)
        return -1;
    if (!thread_wait_owner_test_recheck_ready)
        return 0;

    /*
     * A persistent condition found during the post-ARM recheck must claim
     * the coordinator while this owner lock is still held. Returning only
     * "ready" leaves the coordinator PENDING and violates the owner contract.
     */
    return thread_wait_owner_test_claim(
        link, PROS_WAIT_OUTCOME_SIGNALED) == 1 ? 1 : -1;
}

static int thread_wait_owner_test_retry(
    struct pros_wait_registration_link *link)
{
    return thread_wait_owner_test_validate(link);
}

static int thread_wait_owner_test_preflight(
    struct pros_wait_registration_link *link)
{
    return thread_wait_owner_test_validate(link);
}

static int thread_wait_owner_test_detach(
    struct pros_wait_registration_link *link)
{
    if (thread_wait_owner_test_lock_depth != 1u ||
        thread_wait_owner_test_validate(link) != 0)
        return -1;
    ++thread_wait_owner_test_detach_calls;
    if (thread_wait_owner_test_fail_detach) {
        thread_wait_owner_test_fail_detach = 0u;
        return -1;
    }
    return 0;
}

static int thread_wait_owner_test_cancel(
    struct pros_wait_registration_link *link)
{
    return thread_wait_owner_test_validate(link);
}

static int thread_wait_owner_test_claim(
    struct pros_wait_registration_link *link, uint32_t outcome)
{
    ++thread_wait_owner_test_claim_calls;
    if (thread_wait_owner_test_validate(link) != 0)
        return -1;
    return pros_wait_registration_claim_link(link, outcome);
}

static const struct pros_wait_owner_ops thread_wait_owner_test_ops = {
    .kind = 4u,
    .retain_owner = thread_wait_owner_test_retain,
    .release_owner = thread_wait_owner_test_release,
    .publish_locked = thread_wait_owner_test_publish,
    .validate_locked = thread_wait_owner_test_validate,
    .claim_locked = thread_wait_owner_test_claim,
    .recheck_locked = thread_wait_owner_test_recheck_locked,
    .retry = thread_wait_owner_test_retry,
    .preflight_cancel = thread_wait_owner_test_preflight,
    .detach_locked = thread_wait_owner_test_detach,
    .cancel_locked = thread_wait_owner_test_cancel,
    .lock_owner = thread_wait_owner_test_lock,
    .unlock_owner = thread_wait_owner_test_unlock,
    .post_detach = thread_wait_owner_test_post_detach,
};

static const struct pros_wait_owner_ops thread_wait_primary_test_ops = {
    .kind = PROS_THREAD_WAIT_EVENT,
    .retain_owner = thread_wait_owner_test_retain,
    .release_owner = thread_wait_owner_test_release,
    .publish_locked = thread_wait_owner_test_publish,
    .validate_locked = thread_wait_owner_test_validate,
    .claim_locked = thread_wait_owner_test_claim,
    .recheck_locked = thread_wait_owner_test_recheck_locked,
    .retry = thread_wait_owner_test_retry,
    .preflight_cancel = thread_wait_owner_test_preflight,
    .detach_locked = thread_wait_owner_test_detach,
    .cancel_locked = thread_wait_owner_test_cancel,
    .lock_owner = thread_wait_owner_test_lock,
    .unlock_owner = thread_wait_owner_test_unlock,
    .post_detach = thread_wait_owner_test_post_detach,
};

/* Invoke a test owner's lock-held detach callback through its lock contract. */
static int thread_wait_owner_test_detach_with_lock(
    struct pros_wait_registration_link *link)
{
    if (!link || !link->ops || !link->owner ||
        !link->ops->lock_owner || !link->ops->unlock_owner ||
        !link->ops->detach_locked)
        return -1;
    uint64_t token = 0u;
    if (link->ops->lock_owner(link->owner, &token) != 0)
        return -1;
    int rc = link->ops->detach_locked(link);
    link->ops->unlock_owner(link->owner, token);
    return rc;
}

/* Exercise typed attach/retain under the same owner-lock contract as production. */
static int thread_wait_owner_test_attach_with_lock(
    struct pros_thread *thread, uint32_t kind, void *owner,
    const struct pros_wait_owner_ops *ops)
{
    if (!ops || !ops->lock_owner || !ops->unlock_owner || !owner)
        return -1;
    uint64_t token = 0u;
    if (ops->lock_owner(owner, &token) != 0)
        return -1;
    int rc = thread_wait_registration_attach_link_with_ops(
        thread, kind, owner, ops);
    ops->unlock_owner(owner, token);
    return rc;
}

/*
 * Wait-owner callbacks are installed only by trusted kernel subsystems.
 * Validate the complete typed registration before dispatching a callback;
 * never infer the owner structure from the opaque wait_channel pointer.
 */
/*
 * Validate a coordinator-bound registration without assuming a legacy
 * primary wait tuple. Each owner is inspected under only its own lock; the
 * coordinator lock is never held while an owner lock is acquired.
 */
static int thread_wait_registration_coordinated_valid(
    const struct pros_thread *thread)
{
    if (!thread ||
        (thread->state != PROS_THREAD_RUNNING &&
         thread->state != PROS_THREAD_BLOCKED &&
         thread->state != PROS_THREAD_READY))
        return 0;

    struct pros_wait_registration *registration =
        (struct pros_wait_registration *)&thread->wait_registration;
    struct {
        struct pros_wait_registration_link *link;
        const struct pros_wait_owner_ops *ops;
        void *owner;
        uint32_t kind;
        uint64_t generation;
    } snapshot[PROS_WAIT_REGISTRATION_MAX_LINKS];
    uint32_t count = 0u;
    uint32_t deadline_links = 0u;
    uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
    uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
    uint64_t flags = thread_irq_save();

    if (thread->wait_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_channel || thread->wait_ops ||
        thread->wait_pin_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_pin_owner || thread->wait_deadline_active > 1u ||
        thread->wait_deadline_reserved != 0u ||
        (!thread->wait_deadline_active && thread->wait_deadline_ticks != 0u) ||
        !registration->coordinator_bound ||
        registration->thread != thread ||
        registration->generation == 0u ||
        registration->generation != thread->wait_generation ||
        registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        !pros_wait_registration_consistent(registration) ||
        registration->references != registration->link_count + 1u ||
        thread->wait_registration_pins != registration->link_count ||
        pros_wait_coordinator_read(&registration->coordinator,
            thread->wait_generation, &coordinator_state, &outcome, 0) != 0 ||
        (coordinator_state != PROS_WAIT_COORDINATOR_ARMING &&
         coordinator_state != PROS_WAIT_COORDINATOR_PENDING &&
         coordinator_state != PROS_WAIT_COORDINATOR_COMPLETED &&
         coordinator_state != PROS_WAIT_COORDINATOR_DRAINING)) {
        thread_irq_restore(flags);
        return 0;
    }

    for (uint32_t i = 0u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
        struct pros_wait_registration_link *link = &registration->links[i];
        if (!link->linked)
            continue;
        if (count >= PROS_WAIT_REGISTRATION_MAX_LINKS || !link->owner ||
            link->generation != thread->wait_generation || !link->ops ||
            !pros_wait_owner_ops_valid(link->ops, link->kind)) {
            thread_irq_restore(flags);
            return 0;
        }
        snapshot[count].link = link;
        snapshot[count].ops = link->ops;
        snapshot[count].owner = link->owner;
        snapshot[count].kind = link->kind;
        snapshot[count].generation = link->generation;
        if (link->kind == PROS_THREAD_WAIT_DEADLINE)
            ++deadline_links;
        ++count;
    }
    if (count != registration->link_count ||
        deadline_links != (thread->wait_deadline_active ? 1u : 0u) ||
        (coordinator_state == PROS_WAIT_COORDINATOR_ARMING &&
         (outcome != PROS_WAIT_OUTCOME_NONE ||
          registration->coordinator.published_links != count)) ||
        (coordinator_state == PROS_WAIT_COORDINATOR_PENDING &&
         (outcome != PROS_WAIT_OUTCOME_NONE ||
          registration->coordinator.published_links != count)) ||
        ((coordinator_state == PROS_WAIT_COORDINATOR_COMPLETED ||
          (coordinator_state == PROS_WAIT_COORDINATOR_DRAINING &&
           outcome != PROS_WAIT_OUTCOME_NONE)) &&
         (outcome < PROS_WAIT_OUTCOME_SIGNALED ||
          outcome > PROS_WAIT_OUTCOME_REVOKED))) {
        thread_irq_restore(flags);
        return 0;
    }
    thread_irq_restore(flags);

    for (uint32_t i = 0u; i < count; ++i) {
        const struct pros_wait_owner_ops *ops = snapshot[i].ops;
        void *owner = snapshot[i].owner;
        uint64_t lock_token = 0u;
        if (ops->lock_owner(owner, &lock_token) != 0)
            return 0;

        flags = thread_irq_save();
        struct pros_wait_registration_link *link = snapshot[i].link;
        int current = thread->wait_generation == snapshot[i].generation &&
            registration->state == PROS_WAIT_REGISTRATION_ACTIVE &&
            registration->thread == thread &&
            registration->generation == snapshot[i].generation &&
            link->linked && link->registration == registration &&
            link->generation == snapshot[i].generation &&
            link->owner == owner && link->kind == snapshot[i].kind &&
            link->ops == ops;
        thread_irq_restore(flags);

        int valid = current && ops->validate_locked(link) == 0 &&
                    ops->preflight_cancel(link) == 0;
        ops->unlock_owner(owner, lock_token);
        if (!valid)
            return 0;
    }
    return 1;
}

static int thread_wait_registration_coordinated_retired_valid(
    const struct pros_thread *thread)
{
    if (!thread ||
        (thread->state != PROS_THREAD_RUNNING &&
         thread->state != PROS_THREAD_BLOCKED &&
         thread->state != PROS_THREAD_READY))
        return 0;

    struct pros_wait_registration *registration =
        (struct pros_wait_registration *)&thread->wait_registration;
    uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
    uint32_t coordinator_outcome = PROS_WAIT_OUTCOME_NONE;
    uint32_t coordinator_winner = PROS_WAIT_WINNER_NONE;
    uint32_t completion_outcome = PROS_WAIT_OUTCOME_NONE;
    uint32_t completion_winner = PROS_WAIT_WINNER_NONE;
    uint64_t flags = thread_irq_save();

    int valid = thread->wait_kind == PROS_THREAD_WAIT_NONE &&
        !thread->wait_channel && !thread->wait_ops &&
        thread->wait_registration_pins == 0u &&
        thread->wait_pin_kind == PROS_THREAD_WAIT_NONE &&
        thread->wait_pin_owner == 0 &&
        thread->wait_deadline_active == 0u &&
        thread->wait_deadline_ticks == 0u &&
        thread->wait_deadline_reserved == 0u &&
        registration->coordinator_bound == 1u &&
        registration->generation != 0u &&
        registration->generation == thread->wait_generation &&
        registration->state == PROS_WAIT_REGISTRATION_RETIRED &&
        pros_wait_registration_idle(registration) &&
        (thread->state != PROS_THREAD_READY || thread_is_queued(thread)) &&
        thread->wait_completion.generation == thread->wait_generation &&
        pros_wait_coordinator_read(&registration->coordinator,
            thread->wait_generation, &coordinator_state,
            &coordinator_outcome, &coordinator_winner) == 0 &&
        coordinator_state == PROS_WAIT_COORDINATOR_RETIRED &&
        coordinator_outcome >= PROS_WAIT_OUTCOME_SIGNALED &&
        coordinator_outcome <= PROS_WAIT_OUTCOME_REVOKED &&
        pros_wait_completion_read(&thread->wait_completion,
            &completion_outcome, &completion_winner) == 1 &&
        completion_outcome == coordinator_outcome &&
        completion_winner == coordinator_winner;
    thread_irq_restore(flags);
    return valid;
}

static int thread_wait_registration_valid(const struct pros_thread *thread)
{
    if (!thread) return 0;
    if (!thread->wait_channel) {
        if (thread->wait_kind != PROS_THREAD_WAIT_NONE ||
            thread->wait_ops != 0)
            return 0;
        if (thread->wait_registration.coordinator_bound)
            return thread_wait_registration_coordinated_valid(thread) ||
                   thread_wait_registration_coordinated_retired_valid(thread);
        return thread->wait_registration_pins == 0u &&
               thread->wait_pin_kind == PROS_THREAD_WAIT_NONE &&
               thread->wait_pin_owner == 0 &&
               pros_wait_registration_idle(&thread->wait_registration);
    }
    if (thread->wait_kind == PROS_THREAD_WAIT_NONE || !thread->wait_ops ||
        !thread->wait_ops->validate ||
        !thread->wait_ops->preflight_cancel ||
        !thread->wait_ops->retry || !thread->wait_ops->cancel)
        return 0;

    /*
     * The generic lifecycle paths (termination, invalid-frame cleanup and
     * scheduler retry) must dispatch only to the backend registered for the
     * declared wait kind. A complete foreign callback table is not authority.
     */
    if (thread->wait_kind == PROS_THREAD_WAIT_IPC &&
        !thread_ipc_wait_ops_match(thread))
        return 0;
    if (thread->wait_kind == PROS_THREAD_WAIT_EVENT &&
        !thread_event_wait_ops_match(thread))
        return 0;
    if (thread->wait_kind != PROS_THREAD_WAIT_IPC &&
        thread->wait_kind != PROS_THREAD_WAIT_EVENT)
        return 0;

    return thread->wait_ops->validate((struct pros_thread *)thread,
                                      thread->wait_channel) == 0;
}

static int thread_interrupt_frame_valid(
    const struct pros_interrupt_frame *frame,
    enum pros_interrupt_frame_kind frame_kind);

extern int cpu_set_kernel_stack(uint64_t stack_top);
extern uint64_t cpu_get_kernel_stack(void);
extern char stack_top[];

#define PROS_THREAD_STACK_ARENA_BASE 0xFFFF800800000000ULL
#define PROS_THREAD_STACK_SLOT_PAGES 6ULL
#define PROS_THREAD_STACK_SLOT_COUNT 64u

/*
 * One deferred completion token can exist per live thread generation. The
 * bounded queue must cover the maximum thread population; the service worker
 * itself consumes one stack slot, so the actual producer population is lower.
 */
_Static_assert(PROS_WAIT_DEFERRED_QUEUE_CAPACITY >=
                   PROS_THREAD_STACK_SLOT_COUNT,
               "deferred completion queue must cover all live threads");
#define PROS_THREAD_STACK_PAGE_COUNT 4u

/* Single-CPU allocator until scheduler/run-queue locking is implemented. */
static uint64_t thread_stack_slots[(PROS_THREAD_STACK_SLOT_COUNT + 63u) / 64u];
static uint8_t thread_test_fail_stack_allocation;
static uint8_t thread_test_fail_enqueue;
/* Narrow self-test observer: count successful READY publications for one thread. */
static struct pros_thread *thread_test_enqueue_watch;
static uint32_t thread_test_enqueue_success_count;

uint32_t thread_test_stack_slots_in_use(void) {
    uint32_t count = 0u;
    for (uint32_t i = 0u; i < PROS_THREAD_STACK_SLOT_COUNT; ++i) {
        if (thread_stack_slots[i >> 6] & (1ULL << (i & 63u)))
            ++count;
    }
    return count;
}

void thread_test_fail_kernel_stack_allocation_once(void) {
    thread_test_fail_stack_allocation = 1u;
}

void thread_test_fail_enqueue_once(void) {
    thread_test_fail_enqueue = 1u;
}

static int thread_kernel_stack_allocate(struct pros_thread *thread) {
    if (thread_test_fail_stack_allocation) {
        thread_test_fail_stack_allocation = 0u;
        return -1;
    }
    uint32_t slot = PROS_THREAD_STACK_SLOT_COUNT;
    for (uint32_t i = 0; i < PROS_THREAD_STACK_SLOT_COUNT; ++i) {
        uint64_t mask = 1ULL << (i & 63u);
        if (!(thread_stack_slots[i >> 6] & mask)) {
            thread_stack_slots[i >> 6] |= mask;
            slot = i;
            break;
        }
    }
    if (slot == PROS_THREAD_STACK_SLOT_COUNT) return -1;

    uint64_t slot_base = PROS_THREAD_STACK_ARENA_BASE +
                         (uint64_t)slot * PROS_THREAD_STACK_SLOT_PAGES *
                         PROSENJIT_PAGE_SIZE;
    uint64_t stack_base = slot_base + PROSENJIT_PAGE_SIZE;
    uint64_t pages[PROS_THREAD_STACK_PAGE_COUNT] = {0};
    uint32_t mapped = 0u;

    for (uint32_t i = 0; i < PROS_THREAD_STACK_PAGE_COUNT; ++i) {
        pages[i] = physical_page_alloc();
        if (!pages[i]) goto rollback;
        if (paging_map_page(stack_base + (uint64_t)i * PROSENJIT_PAGE_SIZE,
                            pages[i],
                            PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0)
            goto rollback;
        ++mapped;
    }

    thread->kernel_stack_base = (void *)(uintptr_t)stack_base;
    thread->kernel_stack_size = PROS_THREAD_KERNEL_STACK_SIZE;
    thread->kernel_stack_slot = slot;
    for (uint32_t i = 0; i < PROS_THREAD_STACK_PAGE_COUNT; ++i)
        thread->kernel_stack_pages[i] = pages[i];
    return 0;

rollback:
    while (mapped != 0u) {
        --mapped;
        paging_unmap_page(stack_base + (uint64_t)mapped * PROSENJIT_PAGE_SIZE);
    }
    for (uint32_t i = 0; i < PROS_THREAD_STACK_PAGE_COUNT; ++i)
        if (pages[i]) physical_page_free(pages[i]);
    thread_stack_slots[slot >> 6] &= ~(1ULL << (slot & 63u));
    return -1;
}

static int thread_kernel_stack_valid(const struct pros_thread *thread) {
    if (!thread || thread->kernel_stack_slot >= PROS_THREAD_STACK_SLOT_COUNT ||
        !thread->kernel_stack_base ||
        thread->kernel_stack_size != PROS_THREAD_KERNEL_STACK_SIZE)
        return 0;

    uint32_t slot = thread->kernel_stack_slot;

    /*
     * A stack slot and its physical pages have exactly one registry owner.
     * Per-record mapping checks alone are insufficient: two corrupted
     * records can otherwise both validate the same allocation, allowing the
     * first reap to free resources still referenced by the second record.
     */
    for (const struct pros_thread *other = thread_registry; other;
         other = other->registry_next) {
        if (other == thread) continue;
        if (other->kernel_stack_slot == slot ||
            other->kernel_stack_base == thread->kernel_stack_base)
            return 0;
        for (uint32_t i = 0; i < PROS_THREAD_STACK_PAGE_COUNT; ++i) {
            if (!thread->kernel_stack_pages[i]) return 0;
            for (uint32_t j = 0; j < PROS_THREAD_STACK_PAGE_COUNT; ++j) {
                if (other->kernel_stack_pages[j] &&
                    other->kernel_stack_pages[j] == thread->kernel_stack_pages[i])
                    return 0;
            }
        }
    }
    if (!(thread_stack_slots[slot >> 6] & (1ULL << (slot & 63u))))
        return 0;

    uint64_t slot_base = PROS_THREAD_STACK_ARENA_BASE +
                         (uint64_t)slot * PROS_THREAD_STACK_SLOT_PAGES *
                         PROSENJIT_PAGE_SIZE;
    uint64_t expected_base = slot_base + PROSENJIT_PAGE_SIZE;
    if ((uint64_t)(uintptr_t)thread->kernel_stack_base != expected_base ||
        paging_translate(slot_base) != 0u ||
        paging_translate(slot_base + 5u * PROSENJIT_PAGE_SIZE) != 0u)
        return 0;

    for (uint32_t i = 0; i < PROS_THREAD_STACK_PAGE_COUNT; ++i) {
        uint64_t va = expected_base + (uint64_t)i * PROSENJIT_PAGE_SIZE;
        if (!thread->kernel_stack_pages[i] ||
            paging_translate(va) != thread->kernel_stack_pages[i] ||
            !physical_page_is_allocated(thread->kernel_stack_pages[i]))
            return 0;
    }
    return 1;
}

/*
 * A saved interrupt frame is resumable only while it lives on the exact
 * guarded kernel stack owned by the interrupted thread. In particular, a
 * bootstrap/early-kernel frame must never be attached to an unrelated
 * process thread: its stack mapping may not be writable in that process CR3.
 */
static int thread_interrupt_frame_owned_by_thread(
    const struct pros_thread *thread,
    const struct pros_interrupt_frame *frame,
    enum pros_interrupt_frame_kind frame_kind)
{
    uint64_t frame_size;
    uint64_t stack_base;
    uint64_t stack_top;
    uint64_t frame_base;

    if (!thread || !frame || !thread_kernel_stack_valid(thread))
        return 0;

    if (frame_kind != PROS_INTERRUPT_FRAME_KERNEL &&
        frame_kind != PROS_INTERRUPT_FRAME_USER)
        return 0;

    /*
     * Long mode pushes and IRETQ consumes the complete SS:RSP tail even for
     * same-CPL returns. KERNEL frames therefore require all 20 qwords too.
     */
    frame_size = sizeof(*frame);

    stack_base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
    if (stack_base > UINT64_MAX - thread->kernel_stack_size)
        return 0;
    stack_top = stack_base + thread->kernel_stack_size;
    frame_base = (uint64_t)(uintptr_t)frame;

    if ((frame_base & (sizeof(uint64_t) - 1u)) != 0u ||
        frame_base < stack_base || frame_base > stack_top ||
        frame_size > stack_top - frame_base)
        return 0;

    return 1;
}

/*
 * A persisted IRET continuation has a stricter lifetime than an entry frame:
 * CPL3 frames must reside in the thread's embedded storage, while CPL0 frames
 * must remain wholly inside that thread's guarded kernel stack. This prevents
 * a syntactically valid but foreign/static frame pointer from being dispatched
 * under an address space that does not own its backing memory.
 */
static int thread_saved_interrupt_frame_owned_by_thread(
    const struct pros_thread *thread,
    const struct pros_interrupt_frame *frame,
    enum pros_interrupt_frame_kind frame_kind)
{
    if (!thread || !frame)
        return 0;

    if (frame_kind == PROS_INTERRUPT_FRAME_USER)
        return frame == &thread->user_interrupt_frame_storage;

    if (frame_kind == PROS_INTERRUPT_FRAME_KERNEL)
        return thread_interrupt_frame_owned_by_thread(
            thread, frame, PROS_INTERRUPT_FRAME_KERNEL);

    return 0;
}

static int thread_kernel_stack_release(struct pros_thread *thread) {
    if (!thread_kernel_stack_valid(thread)) return -1;
    uint32_t slot = thread->kernel_stack_slot;
    uint64_t stack_base = (uint64_t)(uintptr_t)thread->kernel_stack_base;

    for (uint32_t i = 0; i < PROS_THREAD_STACK_PAGE_COUNT; ++i) {
        uint64_t va = stack_base + (uint64_t)i * PROSENJIT_PAGE_SIZE;
        paging_unmap_page(va);
        physical_page_free(thread->kernel_stack_pages[i]);
        thread->kernel_stack_pages[i] = 0u;
    }
    thread_stack_slots[slot >> 6] &= ~(1ULL << (slot & 63u));
    thread->kernel_stack_base = 0;
    thread->kernel_stack_size = 0;
    thread->kernel_stack_slot = PROS_THREAD_STACK_SLOT_COUNT;
    return 0;
}

/*
 * Publish only a validated, owned supervisor stack as the TSS privilege-entry
 * stack. CPL3 INT 0x80 now uses IST=0 and therefore enters through this RSP0;
 * the timer IRQ remains on its current interrupt-entry path.
 */
static int thread_activate_kernel_stack(const struct pros_thread *thread) {
    if (!thread || !thread->kernel_stack_base ||
        thread->kernel_stack_size < PROS_THREAD_KERNEL_STACK_SIZE)
        return -1;

    uint64_t base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
    if (base > UINT64_MAX - thread->kernel_stack_size)
        return -1;
    uint64_t top = base + thread->kernel_stack_size;
    /* Guarded kernel stack mappings live in the canonical high-half supervisor range. */
    if (top <= base || (top & 0xFULL) != 0 ||
        top < 0xFFFF800000000000ULL)
        return -1;

    return cpu_set_kernel_stack(top);
}

static int thread_activate_bootstrap_stack(void) {
    uint64_t top = (uint64_t)(uintptr_t)stack_top;
    if (!top || (top & 0xFULL) != 0)
        return -1;
    if (cpu_set_kernel_stack(top) != 0)
        return -1;
    thread_write_kernel_gs_base(0u);
    return 0;
}

static void thread_restore_kernel_stack(const struct pros_thread *thread) {
    if (thread && thread_activate_kernel_stack(thread) == 0) {
        thread_write_kernel_gs_base(thread->user_gs_base);
        return;
    }
    (void)thread_activate_bootstrap_stack();
}

/*
 * Shared address-space/TSS activation transaction for both dispatch paths.
 * process_set_current() commits current_process only after the CR3 switch
 * succeeds, so a mismatch leaves the previous address space authoritative.
 * On every failure restore the predecessor's exact scheduler stack policy;
 * cooperative and IRET callers retain their own queue and restore semantics.
 */
static int thread_activate_dispatch_context(
    const struct pros_thread *next, const struct pros_thread *previous)
{
    if (!next)
        return -1;

    if (thread_activate_kernel_stack(next) != 0) {
        thread_restore_kernel_stack(previous);
        return -1;
    }

    process_set_current(next->process);
    if (process_current() != next->process) {
        thread_restore_kernel_stack(previous);
        return -1;
    }

    /* Publish only after the address-space transaction has committed. */
    thread_write_kernel_gs_base(next->user_gs_base);
    return 0;
}

/* Queue membership and thread state must change as one scheduler operation. */
int thread_is_queued(const struct pros_thread *thread) {
    uint64_t irq_flags = thread_irq_save();
    int queued = thread &&
                 (thread == runq_head || thread->next || thread->prev);
    thread_irq_restore(irq_flags);
    return queued;
}

/* Unlink a specific queued thread without disturbing other runnable entries. */
int thread_remove_queued(struct pros_thread *thread) {
    uint64_t irq_flags = thread_irq_save();
    struct pros_thread *it;

    if (!thread) {
        thread_irq_restore(irq_flags);
        return -1;
    }
    it = runq_head;
    while (it && it != thread) it = it->next;
    if (!it) {
        thread_irq_restore(irq_flags);
        return -1;
    }

    if (it->prev) it->prev->next = it->next;
    else runq_head = it->next;
    if (it->next) it->next->prev = it->prev;
    else runq_tail = it->prev;
    it->next = 0;
    it->prev = 0;
    thread_irq_restore(irq_flags);
    return 0;
}

static int thread_process_runnable(const struct pros_thread *thread) {
    if (!thread) return 0;
    if (thread->owner_kind == PROS_THREAD_OWNER_KERNEL)
        return thread->process == 0;
    if (thread->owner_kind != PROS_THREAD_OWNER_PROCESS || !thread->process)
        return 0;

    const struct pros_process *process = thread->process;
    uint32_t state = process_state(process);

    /* Only live, scheduler-eligible processes may own runnable threads.
     * In particular, BLOCKED and quarantined processes must never execute. */
    if (process->quarantined ||
        (state != PROS_PROCESS_READY && state != PROS_PROCESS_RUNNING))
        return 0;
    return 1;
}

/* Preserve a kernel worker's BLOCKED state so a later wake can requeue it. */
static uint32_t thread_ineligible_state(const struct pros_thread *thread) {
    if (thread && thread->owner_kind == PROS_THREAD_OWNER_KERNEL &&
        !thread->process)
        return PROS_THREAD_BLOCKED;
    if (!thread || thread->owner_kind != PROS_THREAD_OWNER_PROCESS ||
        !thread->process)
        return PROS_THREAD_DEAD;
    uint32_t state = process_state(thread->process);
    return (thread->process->quarantined ||
            state == PROS_PROCESS_BLOCKED)
        ? PROS_THREAD_BLOCKED : PROS_THREAD_DEAD;
}


/* Only the still-running interrupted thread may resume after a failed switch. */
static int thread_can_resume_interrupted(const struct pros_thread *thread) {
    return thread && thread->state == PROS_THREAD_RUNNING &&
           thread_process_runnable(thread);
}

/*
 * Keep the interrupt scheduler's no-successor and failed-switch park
 * decisions independently testable. These helpers select policy only; the
 * production caller still owns the non-returning interruptible idle loop.
 */
static int thread_interrupt_should_park_without_successor(
    const struct pros_thread *thread) {
    return thread && (thread->state != PROS_THREAD_RUNNING ||
                      !thread_process_runnable(thread));
}

static int thread_interrupt_should_park_after_switch_failure(
    const struct pros_thread *thread) {
    return thread && !thread_can_resume_interrupted(thread);
}

void thread_bootstrap(struct pros_thread *thread) {
    if (!thread || !thread->entry ||
        (thread->continuation_kind != PROS_THREAD_CONTINUATION_COOPERATIVE &&
         thread->continuation_kind != PROS_THREAD_CONTINUATION_INTERRUPT_FRAME))
        for (;;) __asm__ volatile ("cli; hlt");
    ((void (*)(void))(uintptr_t)thread->entry)();

    /*
     * A returning kernel continuation must not strand another cooperative
     * continuation on the run queue. In particular, the wait worker may have
     * yielded cooperatively to a short-lived kernel waiter; that waiter must
     * schedule the worker again before falling back to the bootstrap idle
     * stack. Keep current_thread pointing at this DEAD predecessor until the
     * scheduler has selected and activated its successor.
     */
    uint64_t flags = thread_irq_save();
    thread->interrupt_frame = 0;
    thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    thread->continuation_kind = PROS_THREAD_CONTINUATION_NONE;
    thread->blocked_syscall = 0u;
    thread->user_gs_base = 0u;
    thread_write_kernel_gs_base(0u);
    thread->state = PROS_THREAD_DEAD;
    (void)thread_waitable_notify(thread);

    /*
     * Keep local IRQs disabled across DEAD publication and the scheduler
     * handoff. The context-switch assembly restores the successor's saved
     * RFLAGS; if no cooperative successor exists, restore the caller's flags
     * only after moving back to the bootstrap stack.
     */
    if (thread_schedule_preempt() != 0) {
        if (current_thread == thread)
            current_thread = 0;
        (void)thread_activate_bootstrap_stack();
        thread_irq_restore(flags);
    }

    /* A DEAD thread is never requeued; successful handoff cannot return. */
    for (;;) __asm__ volatile ("cli; hlt");
}
extern void thread_start_trampoline(void);

int thread_manager_init(void) {
    uint64_t irq_flags = thread_irq_save();

    runq_head = 0;
    runq_tail = 0;
    current_thread = 0;
    thread_registry = 0;
    thread_scheduler_preemption_enabled = 0u;
    for (uint32_t i = 0; i < (PROS_THREAD_STACK_SLOT_COUNT + 63u) / 64u; ++i)
        thread_stack_slots[i] = 0u;

    thread_irq_restore(irq_flags);
    return 0;
}

/*
 * process_selftest() constructs temporary scheduler threads on its own
 * stack. They must never escape into the live timer scheduler: first move
 * TSS RSP0 back to the bootstrap stack, prove the current C stack is not
 * inside any owned thread stack, then release every uniquely-owned stack
 * and clear all scheduler registries/queues.
 */
int thread_manager_selftest_reset(void) {
    uint64_t rsp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    for (struct pros_thread *it = thread_registry; it; it = it->registry_next) {
        if (it->waitable_object.type != PROS_OBJECT_THREAD ||
            it->waitable_object.subtype != PROS_OBJECT_SUBTYPE_GENERIC ||
            it->waitable_object.reserved != 0u ||
            it->waitable_object.flags != 0u ||
            it->waitable_object.refcount != 1u ||
            it->waitable_waiter_count != 0u ||
            it->waitable_waiter_refs != 0u ||
            it->wait_registration_pins != 0u ||
            it->wait_pin_kind != PROS_THREAD_WAIT_NONE ||
            it->wait_pin_owner != 0 ||
            !pros_wait_registration_idle(&it->wait_registration))
            return -1;
        if (it->process &&
            (it->waitable_object.finalizer != thread_process_anchor_finalizer ||
             it->waitable_object.finalizer_context != &it->process->object))
            return -1;
        if (it->kernel_stack_base) {
            uint64_t base = (uint64_t)(uintptr_t)it->kernel_stack_base;
            if (base > UINT64_MAX - it->kernel_stack_size ||
                (rsp >= base && rsp < base + it->kernel_stack_size) ||
                !thread_kernel_stack_valid(it))
                return -1;
        } else if (it->kernel_stack_size != 0 ||
                   it->kernel_stack_slot != PROS_THREAD_STACK_SLOT_COUNT) {
            return -1;
        }
    }

    if (thread_activate_bootstrap_stack() != 0)
        return -1;

    struct pros_thread *it = thread_registry;
    while (it) {
        struct pros_thread *next = it->registry_next;
        if (it->kernel_stack_base && thread_kernel_stack_release(it) != 0)
            return -1;
        if (object_release_owner(&it->waitable_object) != 0)
            return -1;
        it->next = 0;
        it->prev = 0;
        it->registry_next = 0;
        it->interrupt_frame = 0;
        it->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
        it->continuation_kind = PROS_THREAD_CONTINUATION_NONE;
        it->wait_kind = PROS_THREAD_WAIT_NONE;
        it->wait_channel = 0;
        it->wait_ops = 0;
        it->blocked_syscall = 0;
        it->process = 0;
        it->state = PROS_THREAD_DEAD;
        it = next;
    }

    runq_head = 0;
    runq_tail = 0;
    current_thread = 0;
    thread_registry = 0;
    thread_scheduler_preemption_enabled = 0u;
    for (uint32_t i = 0; i < (PROS_THREAD_STACK_SLOT_COUNT + 63u) / 64u; ++i)
        thread_stack_slots[i] = 0u;
    return 0;
}

/*
 * Enable timer-driven interrupt scheduling only after execution is running
 * on a registered thread's owned stack. The bootstrap kernel stack is not a
 * scheduler context and must never be saved as a process/thread frame.
 */
int thread_scheduler_enable_preemption(void) {
    uint64_t flags = thread_irq_save();
    struct pros_thread *thread = current_thread;
    uint64_t rsp = 0u;
    uint64_t base;
    uint64_t top;

    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    if (!thread || thread->state != PROS_THREAD_RUNNING ||
        !thread_kernel_stack_valid(thread)) {
        thread_irq_restore(flags);
        return -1;
    }

    base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
    if (base > UINT64_MAX - thread->kernel_stack_size) {
        thread_irq_restore(flags);
        return -1;
    }
    top = base + thread->kernel_stack_size;
    if (rsp < base || rsp >= top || cpu_get_kernel_stack() != top) {
        thread_irq_restore(flags);
        return -1;
    }

    thread_scheduler_preemption_enabled = 1u;
    thread_irq_restore(flags);
    return 0;
}

static void thread_process_anchor_finalizer(struct pros_object *object,
                                             void *context)
{
    struct pros_process *process = (struct pros_process *)context;
    uint64_t irq_flags;
    if (!process || !object || object->type != PROS_OBJECT_NONE ||
        object->refcount != 0u)
        return;

    irq_flags = thread_irq_save();
    if (process->thread_object_anchors != 0u)
        --process->thread_object_anchors;
    thread_irq_restore(irq_flags);
    (void)object_release(&process->object);
}

static int thread_initialize(struct pros_thread *thread,
                              struct pros_process *process,
                              uint32_t owner_kind,
                              uint64_t tid, uint64_t entry) {
    if (!thread || tid == 0 || entry == 0 ||
        (owner_kind != PROS_THREAD_OWNER_PROCESS &&
         owner_kind != PROS_THREAD_OWNER_KERNEL) ||
        (owner_kind == PROS_THREAD_OWNER_PROCESS && !process) ||
        (owner_kind == PROS_THREAD_OWNER_KERNEL && process))
        return -1;
    if (process && (process_state(process) == PROS_PROCESS_DEAD ||
                    process_state(process) == PROS_PROCESS_ZOMBIE))
        return -1;
    for (struct pros_thread *existing = thread_registry; existing; existing = existing->registry_next) {
        /* Registry nodes are embedded in caller-owned thread objects. Reusing
         * an already-registered object would overwrite registry_next and can
         * detach the remainder of the registry (or create a self-cycle). */
        if (existing == thread)
            return -1;
        if (existing->tid == tid && existing->state != PROS_THREAD_DEAD)
            return -1;
    }

    if (thread_kernel_stack_allocate(thread) != 0) return -1;
    uint64_t stack_top = (uint64_t)(uintptr_t)thread->kernel_stack_base +
                         thread->kernel_stack_size;

    object_init(&thread->waitable_object, PROS_OBJECT_THREAD);
    thread->waitable_waiter_count = 0u;
    thread->waitable_waiter_refs = 0u;
    for (uint32_t i = 0u; i < PROS_THREAD_WAITERS_MAX; ++i)
        thread->waitable_waiters[i] = 0;
    if (process) {
        uint64_t anchor_flags = thread_irq_save();
        if (process->thread_object_anchors == UINT32_MAX ||
            object_retain(&process->object) != 0) {
            thread_irq_restore(anchor_flags);
            (void)object_release_owner(&thread->waitable_object);
            (void)thread_kernel_stack_release(thread);
            return -1;
        }
        ++process->thread_object_anchors;
        thread_irq_restore(anchor_flags);

        if (object_set_finalizer(&thread->waitable_object,
                                 thread_process_anchor_finalizer,
                                 process) != 0) {
            anchor_flags = thread_irq_save();
            --process->thread_object_anchors;
            thread_irq_restore(anchor_flags);
            (void)object_release(&process->object);
            (void)object_release_owner(&thread->waitable_object);
            (void)thread_kernel_stack_release(thread);
            return -1;
        }
    }

    thread->tid = tid;
    thread->process = process;
    thread->owner_kind = owner_kind;
    thread->state = PROS_THREAD_NEW;
    thread->priority = 0;
    thread->entry = entry;
    thread->interrupt_frame = 0;
    thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    thread->continuation_kind = PROS_THREAD_CONTINUATION_FIRST_RUN_COOPERATIVE;
    for (size_t i = 0; i < sizeof(thread->user_interrupt_frame_storage) / sizeof(uint64_t); ++i)
        ((uint64_t *)&thread->user_interrupt_frame_storage)[i] = 0;
    thread->wait_kind = PROS_THREAD_WAIT_NONE;
    thread->wait_channel = 0;
    thread->wait_ops = 0;
    thread->wait_generation = 0u;
    thread->wait_registration_pins = 0u;
    thread->wait_pin_kind = PROS_THREAD_WAIT_NONE;
    thread->wait_pin_owner = 0;
    thread->wait_deadline_ticks = 0u;
    thread->wait_deadline_active = 0u;
    thread->wait_deadline_reserved = 0u;
    thread->wait_api_object_count = 0u;
    thread->wait_api_mode = 0u;
    thread->user_gs_base = 0u;
    thread->teb_user_va = 0u;
    pros_wait_registration_init_empty(&thread->wait_registration);
    (void)pros_wait_completion_init(&thread->wait_completion, 1u);
    thread->blocked_syscall = 0;
    thread->context.r15 = 0;
    thread->context.r14 = 0;
    thread->context.r13 = 0;
    thread->context.r12 = 0;
    thread->context.rbx = 0;
    thread->context.rbp = 0;
    uint64_t *stack = (uint64_t *)(uintptr_t)stack_top;
    /*
     * thread_context_switch restores in this order:
     *   r15, r14, r13, r12, rbp, rbx, ret
     * Build the initial stack in reverse so the first POP sees r15.
     */
    *(--stack) = (uint64_t)(uintptr_t)thread_start_trampoline; /* ret */
    *(--stack) = 0; /* rbx */
    *(--stack) = 0; /* rbp */
    *(--stack) = (uint64_t)(uintptr_t)thread; /* r12 */
    *(--stack) = 0; /* r13 */
    *(--stack) = 0; /* r14 */
    *(--stack) = 0; /* r15 */
    thread->context.rsp = (uint64_t)(uintptr_t)stack;
    thread->context.rip = entry;
    thread->context.rflags = 0x202;
    thread->next = 0;
    thread->prev = 0;
    thread->registry_next = thread_registry;
    thread_registry = thread;
    return 0;
}

int thread_init(struct pros_thread *thread, struct pros_process *process,
                uint64_t tid, uint64_t entry) {
    return thread_initialize(thread, process, PROS_THREAD_OWNER_PROCESS,
                             tid, entry);
}

int thread_init_kernel(struct pros_thread *thread, uint64_t tid,
                       uint64_t entry) {
    return thread_initialize(thread, 0, PROS_THREAD_OWNER_KERNEL, tid, entry);
}

/*
 * Bind a user GS base only after the caller has mapped the complete writable
 * TEB range in this thread's own process address space. Clear the base before
 * the thread becomes reapable. The mapping remains address-space-owned and is
 * released once by process address-space destruction.
 */
int thread_set_user_gs_base(struct pros_thread *thread, uint64_t teb_user_va)
{
    uint64_t irq_flags = thread_irq_save();
    int rc = -1;

    if (!thread || thread->owner_kind != PROS_THREAD_OWNER_PROCESS ||
        !thread->process || thread->state == PROS_THREAD_DEAD)
        goto out;

    if (teb_user_va != 0u) {
        if ((teb_user_va & 0xFFFu) != 0u ||
            address_space_validate_user_range(&thread->process->address_space,
                                              teb_user_va,
                                              PROS_WIN_TEB_MAPPING_SIZE, 1) != 0)
            goto out;
    }

    thread->user_gs_base = teb_user_va;
    if (thread == current_thread)
        thread_write_kernel_gs_base(teb_user_va);
    rc = 0;

out:
    thread_irq_restore(irq_flags);
    return rc;
}

/*
 * Attach a Windows TEB only to an explicitly-created Windows user thread.
 * Both physical pages are owned by the process address space after mapping, so
 * process teardown remains the single authority that frees it. Thread reap
 * only clears the descriptor; it must not unmap/free this page a second time.
 */
static void thread_teb_rollback_page(struct pros_address_space *space,
                                      uint64_t user_va,
                                      uint64_t expected_physical)
{
    uint64_t unmapped_physical = 0u;
    if (address_space_unmap_user_page(space, user_va,
                                      &unmapped_physical) == 0 &&
        unmapped_physical == expected_physical)
        physical_page_free(unmapped_physical);
}

int thread_attach_windows_teb(struct pros_thread *thread, uint64_t teb_user_va,
                              uint64_t stack_base, uint64_t stack_limit)
{
    if (!thread || thread->owner_kind != PROS_THREAD_OWNER_PROCESS ||
        !thread->process || thread->state != PROS_THREAD_NEW ||
        thread->teb_user_va != 0u || thread->user_gs_base != 0u ||
        (teb_user_va & (PROS_WIN_TEB_PAGE_SIZE - 1u)) != 0u ||
        pros_win_teb_validate(teb_user_va, stack_base, stack_limit,
                              thread->process->pid, thread->tid) != 0)
        return -1;

    /*
     * Windows x64 TlsSlots begins at 0x1480, so the compatibility TEB spans
     * two pages. Keep its kernel backing physically contiguous for safe
     * initialization while mapping both pages as independent user leaves.
     */
    uint64_t physical = physical_page_alloc_user_contiguous(
        PROS_WIN_TEB_PAGE_COUNT, 1u);
    if (!physical)
        return -1;

    if (address_space_map_user_page_owned(&thread->process->address_space,
                                          teb_user_va, physical,
                                          PROSENJIT_PAGE_WRITABLE |
                                          PROSENJIT_PAGE_NX) != 0) {
        (void)physical_page_free_contiguous(physical,
                                            PROS_WIN_TEB_PAGE_COUNT);
        return -1;
    }

    uint64_t second_physical = physical + PROS_WIN_TEB_PAGE_SIZE;
    uint64_t second_user_va = teb_user_va + PROS_WIN_TEB_PAGE_SIZE;
    if (address_space_map_user_page_owned(&thread->process->address_space,
                                          second_user_va, second_physical,
                                          PROSENJIT_PAGE_WRITABLE |
                                          PROSENJIT_PAGE_NX) != 0) {
        thread_teb_rollback_page(&thread->process->address_space,
                                 teb_user_va, physical);
        /* The second page was never mapped and remains solely ours. */
        physical_page_free(second_physical);
        return -1;
    }

    /* Contiguous kernel backing spans both mapped user pages. */
    for (uint32_t i = 0; i < PROS_WIN_TEB_MAPPING_SIZE / sizeof(uint64_t); ++i)
        ((uint64_t *)(uintptr_t)physical)[i] = 0u;

    struct pros_win64_teb *teb =
        (struct pros_win64_teb *)(uintptr_t)physical;
    if (pros_win_teb_initialize(teb, teb_user_va, stack_base, stack_limit,
                                thread->process->pid, thread->tid) != 0 ||
        pros_win_teb_set_peb(teb, thread->process->windows_peb_user_va) != 0 ||
        thread_set_user_gs_base(thread, teb_user_va) != 0) {
        thread_teb_rollback_page(&thread->process->address_space,
                                 second_user_va, second_physical);
        thread_teb_rollback_page(&thread->process->address_space,
                                 teb_user_va, physical);
        return -1;
    }

    thread->teb_user_va = teb_user_va;
    return 0;
}

/*
 * Deferred wait tokens own the same refcounted identity used by thread
 * HANDLEs. The queue may therefore outlive registry unlink/reap without
 * retaining a raw pointer into a released process slot or kernel descriptor.
 * Call retain only while the producer already holds a lifetime guard.
 */
int thread_wait_deferred_retain(void *opaque) {
    struct pros_thread *thread = (struct pros_thread *)opaque;
    if (!thread || thread->waitable_object.type != PROS_OBJECT_THREAD)
        return -1;
    return object_retain(&thread->waitable_object);
}

/*
 * EVENT's queue lock is object_handle_lock itself. The producer must acquire
 * its worker token pin before dropping that lock, but the ordinary retain
 * helper would recursively acquire it. This variant is intentionally narrow:
 * callers must already hold object_handle_lock and have proved the thread
 * pointer is protected by an owner registration.
 */
int thread_wait_deferred_retain_locked(void *opaque) {
    struct pros_thread *thread = (struct pros_thread *)opaque;
    if (!thread || thread->waitable_object.type != PROS_OBJECT_THREAD)
        return -1;
    return object_retain_locked(&thread->waitable_object);
}

int thread_wait_deferred_release_locked(void *opaque) {
    struct pros_thread *thread = (struct pros_thread *)opaque;
    if (!thread || thread->waitable_object.type != PROS_OBJECT_THREAD)
        return -1;
    return object_release_locked_nonfinalizing(&thread->waitable_object);
}

void thread_wait_deferred_release(void *opaque) {
    struct pros_thread *thread = (struct pros_thread *)opaque;
    if (!thread || thread->waitable_object.type != PROS_OBJECT_THREAD)
        return;
    (void)object_release(&thread->waitable_object);
}

/*
 * Build the first user-mode IRET frame without publishing the thread runnable.
 * The caller owns the later process/run-queue publication transaction.
 */
int thread_build_initial_user_frame(struct pros_thread *thread,
                                    uint64_t entry,
                                    uint64_t user_stack_top,
                                    uint64_t initial_arg0) {
    if (!thread) return -1;

    uint64_t irq_flags = thread_irq_save();
    int rc = -1;
    struct pros_process *process = thread->process;
    int current_boot_handoff =
        process && thread->state == PROS_THREAD_RUNNING &&
        current_thread == thread && process_current() == process &&
        cpu_get_kernel_stack() ==
            (uint64_t)(uintptr_t)thread->kernel_stack_base +
                thread->kernel_stack_size;

    if (!process || thread->owner_kind != PROS_THREAD_OWNER_PROCESS ||
        (thread->state != PROS_THREAD_NEW && !current_boot_handoff) ||
        thread->wait_kind != PROS_THREAD_WAIT_NONE || thread->wait_channel ||
        thread->wait_ops ||
        thread->blocked_syscall ||
        thread_is_queued(thread) || !thread_kernel_stack_valid(thread) ||
        process->quarantined ||
        (process_state(process) != PROS_PROCESS_NEW &&
         process_state(process) != PROS_PROCESS_READY &&
         process_state(process) != PROS_PROCESS_RUNNING) ||
        process->user_entry != entry ||
        process->user_stack_top != user_stack_top ||
        (thread->state == PROS_THREAD_NEW &&
         (thread->continuation_kind !=
              PROS_THREAD_CONTINUATION_FIRST_RUN_COOPERATIVE ||
          thread->interrupt_frame ||
          thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE)) ||
        (current_boot_handoff &&
         ((!thread->interrupt_frame &&
           thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE) ||
          (thread->interrupt_frame &&
           thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_KERNEL &&
           !(thread->interrupt_frame ==
                 &thread->user_interrupt_frame_storage &&
             thread->interrupt_frame_kind == PROS_INTERRUPT_FRAME_USER)))) ||
        (user_stack_top & 0xFULL) != 0u ||
        user_stack_top < sizeof(uint64_t) ||
        address_space_validate_user_entry(&process->address_space, entry) != 0 ||
        address_space_validate_user_stack(&process->address_space,
                                          user_stack_top) != 0)
        goto out;

    /*
     * Windows x64 entry points are entered with a return-address slot and
     * 32-byte caller shadow space. With a 16-byte-aligned stack allocation
     * top, RSP = top - 40 gives the ABI-required 8-mod-16 entry alignment.
     * The zeroed stack page supplies a fail-closed null return address and
     * zeroed shadow space; normal CRT startup exits through its process API.
     * Native ELF keeps its existing stack and argument register unchanged.
     */
    const int windows_abi = thread->teb_user_va != 0u;
    const uint64_t entry_stack_reserve = windows_abi ? 40u : sizeof(uint64_t);
    if (user_stack_top < entry_stack_reserve ||
        address_space_validate_user_range(
            &process->address_space,
            user_stack_top - entry_stack_reserve,
            entry_stack_reserve, 1) != 0)
        goto out;

    struct pros_interrupt_frame frame = {0};
    if (windows_abi)
        frame.rcx = initial_arg0;
    else
        frame.rdi = initial_arg0;
    frame.rip = entry;
    frame.cs = 0x1Bu;
    frame.rflags = 0x202u;
    frame.user_rsp = user_stack_top - (windows_abi ? 40u : 0u);
    frame.user_ss = 0x23u;

    thread->user_interrupt_frame_storage = frame;
    thread->interrupt_frame = &thread->user_interrupt_frame_storage;
    thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    thread->continuation_kind = PROS_THREAD_CONTINUATION_INTERRUPT_FRAME;
    rc = 0;

out:
    thread_irq_restore(irq_flags);
    return rc;
}

int thread_process_is_current(const struct pros_process *process) {
    return process && current_thread && current_thread->process == process;
}

int thread_process_has_live(const struct pros_process *process) {
    if (!process) return 0;
    for (struct pros_thread *thread = thread_registry; thread; thread = thread->registry_next)
        if (thread->process == process && thread->state != PROS_THREAD_DEAD)
            return 1;
    return 0;
}

int thread_process_reapable(const struct pros_process *process) {
    if (!process || thread_process_is_current(process) ||
        thread_process_has_live(process)) return 0;

    /*
     * Read-only preflight before process handles/address space are released.
     * A late TSS/RSP/stack failure must leave the zombie retryable.
     */
    uint64_t rsp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    uint64_t active_tss_stack = cpu_get_kernel_stack();

    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process != process) continue;
        if (thread->user_gs_base != 0u ||
            thread->state != PROS_THREAD_DEAD ||
            thread->continuation_kind != PROS_THREAD_CONTINUATION_NONE ||
            thread->interrupt_frame ||
            thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE ||
            thread->wait_kind != PROS_THREAD_WAIT_NONE ||
            thread->wait_ops || thread_is_queued(thread)) return 0;

        if (thread->kernel_stack_base) {
            uint64_t stack_base =
                (uint64_t)(uintptr_t)thread->kernel_stack_base;
            if (stack_base > UINT64_MAX - thread->kernel_stack_size)
                return 0;
            uint64_t stack_top = stack_base + thread->kernel_stack_size;
            if (active_tss_stack == stack_top ||
                (rsp >= stack_base && rsp < stack_top) ||
                !thread_kernel_stack_valid(thread))
                return 0;
        } else if (thread->kernel_stack_size ||
                   thread->kernel_stack_slot != PROS_THREAD_STACK_SLOT_COUNT ||
                   thread->kernel_stack_pages[0] ||
                   thread->kernel_stack_pages[1] ||
                   thread->kernel_stack_pages[2] ||
                   thread->kernel_stack_pages[3]) {
            return 0;
        }
    }
    return 1;
}

/*
 * A process teardown may cancel a pending wait or finish detaching a wait
 * whose cancellation already won. A signal/timeout/revoke winner must first
 * be retried by its owner; CLAIMING and corrupt states are never safe to
 * detach. This is stable under the current UP IRQ-exclusion contract.
 */
static int thread_wait_termination_completion_valid(
    const struct pros_thread *thread)
{
    if (!thread)
        return 0;
    if (thread->wait_kind == PROS_THREAD_WAIT_NONE) {
        if (thread->wait_channel || thread->wait_ops)
            return 0;
        if (!thread->wait_registration.coordinator_bound)
            return 1;
        uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
        uint32_t coordinator_outcome = PROS_WAIT_OUTCOME_NONE;
        if (pros_wait_coordinator_read(
                &thread->wait_registration.coordinator,
                thread->wait_generation, &coordinator_state,
                &coordinator_outcome, 0) != 0)
            return 0;
        if (coordinator_state == PROS_WAIT_COORDINATOR_RETIRED)
            return thread_wait_registration_coordinated_retired_valid(thread);
        if (coordinator_state == PROS_WAIT_COORDINATOR_ARMING ||
            coordinator_state == PROS_WAIT_COORDINATOR_PENDING ||
            (coordinator_state == PROS_WAIT_COORDINATOR_DRAINING &&
             coordinator_outcome == PROS_WAIT_OUTCOME_NONE))
            return coordinator_outcome == PROS_WAIT_OUTCOME_NONE;
        return (coordinator_state == PROS_WAIT_COORDINATOR_COMPLETED ||
                coordinator_state == PROS_WAIT_COORDINATOR_DRAINING) &&
               coordinator_outcome == PROS_WAIT_OUTCOME_CANCELLED;
    }

    uint32_t state = __atomic_load_n(&thread->wait_completion.state,
                                     __ATOMIC_ACQUIRE);
    if (state == PROS_WAIT_COMPLETION_PENDING)
        return 1;
    if (state != PROS_WAIT_COMPLETION_DONE)
        return 0;

    uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
    return pros_wait_completion_read(&thread->wait_completion,
                                     &outcome, 0) == 1 &&
           outcome == PROS_WAIT_OUTCOME_CANCELLED;
}

int thread_process_termination_preflight(struct pros_process *process) {
    if (!process) return -1;
    uint64_t irq_flags = thread_irq_save();
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process != process) continue;
        if (thread->state == PROS_THREAD_DEAD) {
            if (thread->continuation_kind != PROS_THREAD_CONTINUATION_NONE ||
                thread->interrupt_frame ||
                thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE ||
                thread->wait_kind != PROS_THREAD_WAIT_NONE || thread->wait_channel ||
                thread->wait_ops) {
                thread_irq_restore(irq_flags);
                return -1;
            }
            continue;
        }
        /*
         * The saved-frame pointer and tag are one integrity unit. Reject
         * impossible combinations and malformed selectors before teardown:
         * otherwise a corrupted tag could make a live CPL0 continuation look
         * like a safe USER/NONE continuation and discard kernel resources.
         */
        if (thread->continuation_kind ==
                PROS_THREAD_CONTINUATION_INTERRUPT_FRAME) {
            /*
             * A syscall may terminate its own process while executing on the
             * current thread's owned RSP0 stack. In that case the transient
             * CPL3 frame is still on this stack, not published as a resumable
             * saved frame; teardown will abandon this stack after switching
             * to the bootstrap stack. Permit only this exact current/RUNNING,
             * frame-less state. A non-current thread must retain a validated
             * USER frame before its continuation can be discarded.
             */
            int current_syscall_abandonable =
                thread == current_thread &&
                thread->state == PROS_THREAD_RUNNING &&
                !thread->interrupt_frame &&
                thread->interrupt_frame_kind == PROS_INTERRUPT_FRAME_NONE;
            if (!thread->interrupt_frame && !current_syscall_abandonable) {
                thread_irq_restore(irq_flags);
                return -1;
            }
        } else if ((thread->continuation_kind !=
                        PROS_THREAD_CONTINUATION_FIRST_RUN_COOPERATIVE &&
                    thread->continuation_kind !=
                        PROS_THREAD_CONTINUATION_FIRST_RUN_IRET &&
                    thread->continuation_kind !=
                        PROS_THREAD_CONTINUATION_COOPERATIVE) ||
                   thread->interrupt_frame ||
                   thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE) {
            thread_irq_restore(irq_flags);
            return -1;
        }
        if (!thread->interrupt_frame) {
            if (thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE) {
                thread_irq_restore(irq_flags);
                return -1;
            }
        } else if (thread->interrupt_frame_kind ==
                       PROS_INTERRUPT_FRAME_KERNEL) {
            if (!thread_saved_interrupt_frame_owned_by_thread(
                    thread, thread->interrupt_frame,
                    PROS_INTERRUPT_FRAME_KERNEL) ||
                !thread_interrupt_frame_valid(thread->interrupt_frame,
                    PROS_INTERRUPT_FRAME_KERNEL)) {
                thread_irq_restore(irq_flags);
                return -1;
            }
            /* A valid saved CPL0 continuation must run to completion. */
            thread_irq_restore(irq_flags);
            return -1;
        } else if (thread->interrupt_frame_kind ==
                       PROS_INTERRUPT_FRAME_USER) {
            if (!thread_saved_interrupt_frame_owned_by_thread(
                    thread, thread->interrupt_frame,
                    PROS_INTERRUPT_FRAME_USER) ||
                !thread_interrupt_frame_valid(thread->interrupt_frame,
                    PROS_INTERRUPT_FRAME_USER)) {
                thread_irq_restore(irq_flags);
                return -1;
            }
        } else {
            thread_irq_restore(irq_flags);
            return -1;
        }
        /*
         * Teardown is backend-neutral: validate the complete typed owner
         * registration through its trusted operations table. The callback
         * owns its own queue membership and lifetime checks.
         */
        if (!thread_wait_registration_valid(thread) ||
            (thread->wait_channel &&
             thread->wait_ops->preflight_cancel(thread,
                                                thread->wait_channel) != 0)) {
            thread_irq_restore(irq_flags);
            return -1;
        }
        /*
         * The commit phase below must cancel every active owner registration
         * after it has already unlinked this process from the run queue.
         * Reject a wait whose terminal result has already been claimed: its
         * owner cancellation is required to fail closed so a pending wake can
         * be retried, and discovering that only after run-queue mutation would
         * leave process termination partially committed. IRQ exclusion makes
         * this UP preflight stable until the cancellation pass.
         */
        if (!thread_wait_termination_completion_valid(thread)) {
            thread_irq_restore(irq_flags);
            return -1;
        }
    }
    thread_irq_restore(irq_flags);
    return 0;
}

int thread_terminate_process(struct pros_process *process) {
    if (!process) return -1;

    /* Keep the waiter preflight and termination commit atomic on this UP kernel. */
    uint64_t irq_flags = thread_irq_save();
    if (thread_process_termination_preflight(process) != 0) {
        thread_irq_restore(irq_flags);
        return -1;
    }

    int terminated_current = 0;

    /*
     * Detach every typed owner before mutating the run queue or thread state.
     * Preflight has proved each completion cancellable; IRQ exclusion keeps
     * that proof stable on this UP kernel.
     */
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process != process || thread->state == PROS_THREAD_DEAD)
            continue;
        if (thread == current_thread)
            terminated_current = 1;
        if (thread->wait_registration.coordinator_bound) {
            if (!thread_wait_registration_valid(thread) ||
                thread_wait_registration_cancel_and_drain_coordinated(
                    thread) != 0) {
                thread_irq_restore(irq_flags);
                return -1;
            }
        } else if (thread->wait_channel &&
                   (!thread_wait_registration_valid(thread) ||
                    thread->wait_ops->cancel(thread,
                                             thread->wait_channel) != 0)) {
            thread_irq_restore(irq_flags);
            return -1;
        }
        if (!thread->wait_channel &&
            (thread->wait_kind != PROS_THREAD_WAIT_NONE || thread->wait_ops)) {
            thread_irq_restore(irq_flags);
            return -1;
        }
        if (thread->wait_registration_pins != 0u ||
            thread->wait_pin_kind != PROS_THREAD_WAIT_NONE ||
            thread->wait_pin_owner != 0) {
            thread_irq_restore(irq_flags);
            return -1;
        }
    }

    /* All owner registrations are detached; commit scheduler removal now. */
    struct pros_thread *prev = 0;
    struct pros_thread *it = runq_head;
    while (it) {
        struct pros_thread *next = it->next;
        if (it->process == process) {
            if (prev) prev->next = next; else runq_head = next;
            if (next) next->prev = prev; else runq_tail = prev;
            it->next = 0;
            it->prev = 0;
        } else {
            prev = it;
        }
        it = next;
    }

    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process != process)
            continue;
        if (thread == current_thread)
            terminated_current = 1;
        /* Clear saved GS for already-dead threads as well as live ones. */
        thread->user_gs_base = 0u;
        if (thread->state == PROS_THREAD_DEAD)
            continue;
        thread->wait_kind = PROS_THREAD_WAIT_NONE;
        thread->wait_channel = 0;
        thread->wait_ops = 0;
        thread->blocked_syscall = 0;
        thread->interrupt_frame = 0;
        thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
        thread->continuation_kind = PROS_THREAD_CONTINUATION_NONE;
        thread->next = 0;
        thread->prev = 0;
        thread->state = PROS_THREAD_DEAD;
    }

    if (terminated_current) {
        current_thread = 0;
        (void)thread_activate_bootstrap_stack();
    }
    thread_irq_restore(irq_flags);
    /* Snapshot and notify every terminal THREAD HANDLE without walking a
     * mutable registry outside its lock. */
    (void)thread_waitable_service();
    return 0;
}

int thread_reap_process(struct pros_process *process) {
    uint64_t irq_flags = thread_irq_save();
    if (!thread_process_reapable(process)) {
        thread_irq_restore(irq_flags);
        return -1;
    }
    uint64_t rsp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    uint64_t active_tss_stack = cpu_get_kernel_stack();

    /*
     * Phase A: validate every matching record and every stack allocation
     * before releasing any resource or changing registry links.
     */
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process != process) continue;
        uint64_t stack_base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
        if (thread->user_gs_base != 0u ||
            thread->state != PROS_THREAD_DEAD ||
            thread->continuation_kind != PROS_THREAD_CONTINUATION_NONE ||
            thread->interrupt_frame ||
            thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE ||
            thread->wait_kind != PROS_THREAD_WAIT_NONE || thread->wait_channel ||
            thread->wait_ops || thread_is_queued(thread) ||
            thread->wait_registration_pins != 0u ||
            thread->wait_pin_kind != PROS_THREAD_WAIT_NONE ||
            thread->wait_pin_owner != 0 ||
            !pros_wait_registration_idle(&thread->wait_registration) ||
            thread->waitable_object.type != PROS_OBJECT_THREAD ||
            thread->waitable_object.subtype != PROS_OBJECT_SUBTYPE_GENERIC ||
            thread->waitable_object.reserved != 0u ||
            (thread->waitable_object.flags & ~PROS_OBJECT_FLAGS_ALL) != 0u ||
            thread->waitable_object.refcount == 0u ||
            thread->waitable_waiter_count != 0u ||
            thread->waitable_waiter_refs != 0u ||
            (!process->owned_storage &&
             thread->waitable_object.refcount != 1u) ||
            thread->waitable_object.finalizer != thread_process_anchor_finalizer ||
            thread->waitable_object.finalizer_context != &process->object) {
            thread_irq_restore(irq_flags);
            return -1;
        }
        if (thread->kernel_stack_base) {
            if (stack_base > UINT64_MAX - thread->kernel_stack_size) {
                thread_irq_restore(irq_flags);
                return -1;
            }
            uint64_t stack_top = stack_base + thread->kernel_stack_size;
            if (active_tss_stack == stack_top ||
                (rsp >= stack_base && rsp < stack_top) ||
                !thread_kernel_stack_valid(thread)) {
                thread_irq_restore(irq_flags);
                return -1;
            }
        } else if (thread->kernel_stack_size ||
                   thread->kernel_stack_slot != PROS_THREAD_STACK_SLOT_COUNT ||
                   thread->kernel_stack_pages[0] ||
                   thread->kernel_stack_pages[1] ||
                   thread->kernel_stack_pages[2] ||
                   thread->kernel_stack_pages[3]) {
            thread_irq_restore(irq_flags);
            return -1;
        }
    }

    /*
     * Phase B: release stacks while every registry record is still linked.
     * IRQ exclusion plus the complete preflight makes the commit deterministic
     * on this UP kernel; registry mutation is deferred until cleanup succeeds.
     */
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process == process && thread->kernel_stack_base &&
            thread_kernel_stack_release(thread) != 0) {
            thread_irq_restore(irq_flags);
            return -1;
        }
    }

    /* Phase C: all fallible validation/cleanup is complete; unlink records. */
    struct pros_thread **link = &thread_registry;
    while (*link) {
        struct pros_thread *thread = *link;
        if (thread->process != process) {
            link = &thread->registry_next;
            continue;
        }
        /*
         * Drop scheduler ownership only after the full reap preflight. A
         * retained thread HANDLE keeps this descriptor alive, and its final
         * release drops the process-object anchor that pins the pool slot.
         */
        if (object_release(&thread->waitable_object) != 0) {
            thread_irq_restore(irq_flags);
            return -1;
        }
        *link = thread->registry_next;
        thread->registry_next = 0;
        thread->process = 0;
        /* The process address space still owns the TEB mapping until destroy. */
        thread->teb_user_va = 0u;
        thread->interrupt_frame = 0;
        thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
        thread->continuation_kind = PROS_THREAD_CONTINUATION_NONE;
        thread->wait_kind = PROS_THREAD_WAIT_NONE;
        thread->wait_channel = 0;
        thread->wait_ops = 0;
        thread->blocked_syscall = 0;
    }
    thread_irq_restore(irq_flags);
    return 0;
}
int thread_reap_kernel(struct pros_thread *thread) {
    __asm__ volatile ("outb %b0, $0xE9" : : "a"((uint8_t)'1'));
    if (!thread || thread->owner_kind != PROS_THREAD_OWNER_KERNEL ||
        thread->process || thread == current_thread ||
        thread->state != PROS_THREAD_DEAD || thread->user_gs_base != 0u ||
        thread->continuation_kind != PROS_THREAD_CONTINUATION_NONE ||
        thread->interrupt_frame ||
        thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE ||
        thread->wait_kind != PROS_THREAD_WAIT_NONE || thread->wait_channel ||
        thread->wait_ops || thread_is_queued(thread) ||
        thread->wait_registration_pins != 0u ||
        thread->wait_pin_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_pin_owner != 0 ||
        !thread_kernel_stack_valid(thread))
        return -1;

    uint64_t rsp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    uint64_t stack_base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
    if (stack_base > UINT64_MAX - thread->kernel_stack_size)
        return -1;
    uint64_t stack_top = stack_base + thread->kernel_stack_size;
    if (cpu_get_kernel_stack() == stack_top ||
        (rsp >= stack_base && rsp < stack_top))
        return -1;

    struct pros_thread **link = &thread_registry;
    while (*link && *link != thread) link = &(*link)->registry_next;
    if (!*link || thread->waitable_object.type != PROS_OBJECT_THREAD ||
        thread->waitable_object.subtype != PROS_OBJECT_SUBTYPE_GENERIC ||
        thread->waitable_object.reserved != 0u ||
        thread->waitable_object.flags != 0u ||
        thread->waitable_object.refcount != 1u ||
        thread->waitable_waiter_count != 0u ||
        thread->waitable_waiter_refs != 0u ||
        thread->waitable_object.finalizer != 0 ||
        thread->waitable_object.finalizer_context != 0)
        return -1;
    __asm__ volatile ("outb %b0, $0xE9" : : "a"((uint8_t)'2'));
    if (thread_kernel_stack_release(thread) != 0) {
        __asm__ volatile ("outb %b0, $0xE9" : : "a"((uint8_t)'E'));
        return -1;
    }
    __asm__ volatile ("outb %b0, $0xE9" : : "a"((uint8_t)'3'));
    if (object_release_owner(&thread->waitable_object) != 0) {
        __asm__ volatile ("outb %b0, $0xE9" : : "a"((uint8_t)'F'));
        return -1;
    }
    __asm__ volatile ("outb %b0, $0xE9" : : "a"((uint8_t)'4'));
    *link = thread->registry_next;
    thread->registry_next = 0;
    thread->interrupt_frame = 0;
    thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    thread->continuation_kind = PROS_THREAD_CONTINUATION_NONE;
    thread->wait_kind = PROS_THREAD_WAIT_NONE;
    thread->wait_channel = 0;
    thread->wait_ops = 0;
    thread->blocked_syscall = 0;
    return 0;
}

int thread_set_state(struct pros_thread *thread, uint32_t state) {
    uint64_t irq_flags = thread_irq_save();
    int rc = -1;

    /*
     * State publication and run-queue validation share the scheduler's UP
     * IRQ-exclusion domain with thread_object_is_signaled() and reaping.
     */
    if (!thread || state > PROS_THREAD_DEAD)
        goto out;
    if (thread->state == PROS_THREAD_DEAD && state != PROS_THREAD_DEAD)
        goto out;
    /* A queued thread cannot become BLOCKED/DEAD behind the run queue's back.
     * Callers must use the scheduler/wait/termination paths to unlink it first. */
    if (state != thread->state && thread_is_queued(thread))
        goto out;
    thread->state = state;
    rc = 0;

out:
    thread_irq_restore(irq_flags);
    if (rc == 0 && state == PROS_THREAD_DEAD)
        (void)thread_waitable_notify(thread);
    return rc;
}

uint32_t thread_state(const struct pros_thread *thread) {
    return thread ? thread->state : PROS_THREAD_DEAD;
}

/*
 * A retained thread HANDLE remains backed by its descriptor after scheduler
 * unlink. The process-object anchor in the thread finalizer pins owned pool
 * storage until the last thread HANDLE closes.
 */
int thread_object_is_signaled(const struct pros_thread *thread)
{
    uint64_t irq_flags = thread_irq_save();
    int result = -1;

    if (thread && thread->waitable_object.type == PROS_OBJECT_THREAD &&
        thread->waitable_object.subtype == PROS_OBJECT_SUBTYPE_GENERIC &&
        thread->waitable_object.reserved == 0u &&
        thread->waitable_object.refcount != 0u &&
        (thread->waitable_object.flags & ~PROS_OBJECT_FLAGS_ALL) == 0u &&
        (thread->waitable_object.flags & PROS_OBJECT_FLAG_REVOKED) == 0u &&
        thread->state <= PROS_THREAD_DEAD)
        result = thread->state == PROS_THREAD_DEAD ? 1 : 0;

    thread_irq_restore(irq_flags);
    return result;
}


#define PROS_THREAD_WAIT_SERVICE_MAX 128u

struct thread_wait_notice {
    struct pros_wait_deferred_reservation reservation;
    struct pros_thread *thread;
    uint64_t generation;
    uint8_t commit;
};

static const struct pros_wait_owner_ops thread_coordinated_wait_ops_table;

static int thread_waiter_find_locked(
    const struct pros_thread *owner,
    const struct pros_wait_registration_link *link, uint32_t *index_out)
{
    uint32_t found = 0u, matches = 0u;
    if (!owner || !link)
        return -1;
    for (uint32_t i = 0u; i < owner->waitable_waiter_count; ++i) {
        if (owner->waitable_waiters[i] == link) {
            found = i;
            ++matches;
        }
    }
    if (matches != 1u)
        return -1;
    if (index_out)
        *index_out = found;
    return 0;
}

static int thread_waitable_valid_locked(const struct pros_thread *owner)
{
    if (!owner || owner->waitable_object.type != PROS_OBJECT_THREAD ||
        owner->waitable_object.subtype != PROS_OBJECT_SUBTYPE_GENERIC ||
        owner->waitable_object.reserved != 0u ||
        owner->waitable_object.refcount == 0u ||
        (owner->waitable_object.flags & ~PROS_OBJECT_FLAGS_ALL) != 0u ||
        owner->waitable_waiter_count > PROS_THREAD_WAITERS_MAX ||
        owner->waitable_waiter_refs < owner->waitable_waiter_count)
        return 0;
    for (uint32_t i = 0u; i < owner->waitable_waiter_count; ++i) {
        struct pros_wait_registration_link *link =
            owner->waitable_waiters[i];
        struct pros_thread *waiter =
            (link && link->registration) ? link->registration->thread : 0;
        if (!link || !waiter || link->ops !=
                &thread_coordinated_wait_ops_table ||
            !pros_wait_registration_link_valid(link, waiter,
                link->generation, PROS_THREAD_WAIT_THREAD, (void *)owner) ||
            waiter->wait_generation != link->generation ||
            (waiter->state != PROS_THREAD_RUNNING &&
             waiter->state != PROS_THREAD_BLOCKED) ||
            waiter->wait_kind != PROS_THREAD_WAIT_NONE ||
            waiter->wait_channel || waiter->wait_ops)
            return 0;
        for (uint32_t j = i + 1u; j < owner->waitable_waiter_count; ++j)
            if (owner->waitable_waiters[j] == link)
                return 0;
    }
    for (uint32_t i = owner->waitable_waiter_count;
         i < PROS_THREAD_WAITERS_MAX; ++i)
        if (owner->waitable_waiters[i])
            return 0;
    return 1;
}

static int thread_waitable_publish_locked(
    struct pros_wait_registration_link *link)
{
    struct pros_thread *owner =
        link ? (struct pros_thread *)link->owner : 0;
    if (!owner || !thread_waitable_valid_locked(owner) ||
        owner->waitable_waiter_count >= PROS_THREAD_WAITERS_MAX)
        return -1;
    for (uint32_t i = 0u; i < owner->waitable_waiter_count; ++i)
        if (owner->waitable_waiters[i] == link)
            return -1;
    owner->waitable_waiters[owner->waitable_waiter_count++] = link;
    return 0;
}

static int thread_waitable_validate_locked(
    const struct pros_wait_registration_link *link)
{
    struct pros_thread *owner =
        link ? (struct pros_thread *)link->owner : 0;
    struct pros_thread *waiter =
        (link && link->registration) ? link->registration->thread : 0;
    return owner && waiter && link->ops ==
        &thread_coordinated_wait_ops_table &&
        thread_waitable_valid_locked(owner) &&
        pros_wait_registration_link_valid(link, waiter, link->generation,
            PROS_THREAD_WAIT_THREAD, owner) &&
        thread_waiter_find_locked(owner, link, 0) == 0 ? 0 : -1;
}

static int thread_waitable_claim_locked(
    struct pros_wait_registration_link *link, uint32_t outcome)
{
    if (thread_waitable_validate_locked(link) != 0)
        return -1;
    return pros_wait_registration_claim_link(link, outcome);
}

static int thread_waitable_recheck_locked(
    struct pros_wait_registration_link *link)
{
    struct pros_thread *owner =
        link ? (struct pros_thread *)link->owner : 0;
    if (!owner || thread_waitable_validate_locked(link) != 0)
        return -1;
    uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
    if (owner->waitable_object.flags & PROS_OBJECT_FLAG_REVOKED)
        outcome = PROS_WAIT_OUTCOME_REVOKED;
    else if (owner->state == PROS_THREAD_DEAD)
        outcome = PROS_WAIT_OUTCOME_SIGNALED;
    else if (owner->state <= PROS_THREAD_BLOCKED)
        return 0;
    else
        return -1;
    int rc = thread_waitable_claim_locked(link, outcome);
    if (rc == 1)
        return 1;
    if (rc == 2)
        return 0; /* DEAD is persistent and contributes a WaitAll bit. */
    if (rc == 0) {
        uint32_t state = PROS_WAIT_COORDINATOR_EMPTY;
        if (pros_wait_coordinator_read(&link->registration->coordinator,
                link->generation, &state, 0, 0) == 0 &&
            state >= PROS_WAIT_COORDINATOR_COMPLETED)
            return 1;
    }
    return rc < 0 ? -1 : 0;
}

static int thread_waitable_detach_locked(
    struct pros_wait_registration_link *link)
{
    struct pros_thread *owner =
        link ? (struct pros_thread *)link->owner : 0;
    uint32_t index = 0u;
    if (!owner || thread_waitable_validate_locked(link) != 0 ||
        thread_waiter_find_locked(owner, link, &index) != 0)
        return -1;
    for (uint32_t i = index + 1u; i < owner->waitable_waiter_count; ++i)
        owner->waitable_waiters[i - 1u] = owner->waitable_waiters[i];
    --owner->waitable_waiter_count;
    owner->waitable_waiters[owner->waitable_waiter_count] = 0;
    return 0;
}

static int thread_waitable_lock_owner(void *owner, uint64_t *token)
{
    if (!owner || !token)
        return -1;
    *token = thread_irq_save();
    return 0;
}

static void thread_waitable_unlock_owner(void *owner, uint64_t token)
{
    (void)owner;
    thread_irq_restore(token);
}

static int thread_waitable_retain_owner(void *opaque)
{
    struct pros_thread *owner = (struct pros_thread *)opaque;
    if (!owner || owner->waitable_waiter_refs == UINT32_MAX ||
        object_retain(&owner->waitable_object) != 0)
        return -1;
    ++owner->waitable_waiter_refs;
    return 0;
}

static int thread_waitable_release_owner(void *opaque)
{
    struct pros_thread *owner = (struct pros_thread *)opaque;
    if (!owner || owner->waitable_waiter_refs == 0u ||
        object_release(&owner->waitable_object) != 0)
        return -1;
    --owner->waitable_waiter_refs;
    return 0;
}

static int thread_waitable_preflight_cancel(
    struct pros_wait_registration_link *link)
{
    return thread_waitable_validate_locked(link);
}

static int thread_waitable_cancel_locked(
    struct pros_wait_registration_link *link)
{
    return thread_waitable_detach_locked(link);
}

static int thread_waitable_notify_locked(
    struct pros_thread *owner, struct thread_wait_notice *notices,
    uint32_t *notice_count)
{
    if (!owner || !notices || !notice_count ||
        !thread_waitable_valid_locked(owner))
        return -1;
    if (owner->state != PROS_THREAD_DEAD &&
        !(owner->waitable_object.flags & PROS_OBJECT_FLAG_REVOKED))
        return 0;

    for (uint32_t i = 0u; i < owner->waitable_waiter_count; ++i) {
        struct pros_wait_registration_link *link = owner->waitable_waiters[i];
        struct pros_thread *waiter = link->registration->thread;
        struct thread_wait_notice notice = { { 0, 0u }, 0, 0u, 0u };
        if (*notice_count >= PROS_THREAD_WAITERS_MAX)
            return -1;
        if (thread_waitable_validate_locked(link) != 0)
            return -1;
        if (thread_wait_worker_reserve(&notice.reservation) != 0)
            continue;
        if (thread_wait_deferred_retain(waiter) != 0) {
            (void)thread_wait_worker_cancel_reservation(
                &notice.reservation);
            continue;
        }
        uint32_t outcome =
            (owner->waitable_object.flags & PROS_OBJECT_FLAG_REVOKED)
                ? PROS_WAIT_OUTCOME_REVOKED
                : PROS_WAIT_OUTCOME_SIGNALED;
        int claim = thread_waitable_claim_locked(link, outcome);
        notice.thread = waiter;
        notice.generation = link->generation;
        notice.commit = claim == 1u ? 1u : 0u;
        notices[(*notice_count)++] = notice;
    }
    return 0;
}

static int thread_waitable_dispatch_notices(
    struct thread_wait_notice *notices, uint32_t count)
{
    int result = 0;
    for (uint32_t i = 0u; i < count; ++i) {
        struct thread_wait_notice *notice = &notices[i];
        if (notice->commit) {
            int rc;
            do {
                rc = thread_wait_worker_commit_pre_retained(
                    &notice->reservation, notice->thread,
                    notice->generation);
                if (rc == -4)
                    __asm__ volatile ("pause");
            } while (rc == -4);
            if (rc == 0 || rc == 1 || rc == -2)
                continue;
            if (thread_wait_worker_cancel_reservation(
                    &notice->reservation) == 0)
                thread_wait_deferred_release(notice->thread);
            result = -1;
        } else {
            if (thread_wait_worker_cancel_reservation(
                    &notice->reservation) != 0)
                result = -1;
            thread_wait_deferred_release(notice->thread);
        }
    }
    return result;
}

static int thread_waitable_notify(struct pros_thread *owner)
{
    struct thread_wait_notice notices[PROS_THREAD_WAITERS_MAX] = { 0 };
    uint32_t count = 0u;
    uint64_t flags = thread_irq_save();
    int rc = thread_waitable_notify_locked(owner, notices, &count);
    thread_irq_restore(flags);
    int dispatch_rc = thread_waitable_dispatch_notices(notices, count);
    return rc == 0 && dispatch_rc == 0 ? 0 : -1;
}

static int thread_waitable_retry(struct pros_wait_registration_link *link)
{
    struct pros_thread *owner =
        link ? (struct pros_thread *)link->owner : 0;
    return owner ? thread_waitable_notify(owner) : -1;
}

static const struct pros_wait_owner_ops thread_coordinated_wait_ops_table = {
    .kind = PROS_THREAD_WAIT_THREAD,
    .retain_owner = thread_waitable_retain_owner,
    .release_owner = thread_waitable_release_owner,
    .publish_locked = thread_waitable_publish_locked,
    .validate_locked = thread_waitable_validate_locked,
    .claim_locked = thread_waitable_claim_locked,
    .recheck_locked = thread_waitable_recheck_locked,
    .retry = thread_waitable_retry,
    .preflight_cancel = thread_waitable_preflight_cancel,
    .detach_locked = thread_waitable_detach_locked,
    .cancel_locked = thread_waitable_cancel_locked,
    .lock_owner = thread_waitable_lock_owner,
    .unlock_owner = thread_waitable_unlock_owner,
};

const struct pros_wait_owner_ops *thread_coordinated_wait_ops(void)
{
    return &thread_coordinated_wait_ops_table;
}

int thread_waitable_service(void)
{
    struct pros_thread *snapshot[PROS_THREAD_WAIT_SERVICE_MAX];
    uint32_t count = 0u;
    uint64_t flags = thread_irq_save();
    int rc = 0;
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (count == PROS_THREAD_WAIT_SERVICE_MAX ||
            object_retain(&thread->waitable_object) != 0) {
            rc = -1;
            break;
        }
        snapshot[count++] = thread;
    }
    thread_irq_restore(flags);
    for (uint32_t i = 0u; i < count; ++i) {
        if (thread_waitable_notify(snapshot[i]) != 0)
            rc = -1;
        if (object_release(&snapshot[i]->waitable_object) != 0)
            rc = -1;
    }
    return rc;
}

int thread_enqueue(struct pros_thread *thread) {
    uint64_t irq_flags = thread_irq_save();

    if (thread_test_fail_enqueue) {
        thread_test_fail_enqueue = 0u;
        thread_irq_restore(irq_flags);
        return -1;
    }
    if (!thread || thread->state == PROS_THREAD_DEAD ||
        thread->state == PROS_THREAD_BLOCKED ||
        !thread_process_runnable(thread)) {
        thread_irq_restore(irq_flags);
        return -1;
    }
    if (thread->next || thread->prev || runq_head == thread) {
        thread_irq_restore(irq_flags);
        return -1;
    }

    thread->state = PROS_THREAD_READY;
    thread->next = 0;
    thread->prev = runq_tail;
    if (runq_tail) runq_tail->next = thread;
    else runq_head = thread;
    runq_tail = thread;
    if (thread == thread_test_enqueue_watch)
        ++thread_test_enqueue_success_count;
    thread_irq_restore(irq_flags);
    return 0;
}

struct pros_thread *thread_dequeue(void) {
    uint64_t irq_flags = thread_irq_save();
    struct pros_thread *thread = runq_head;

    if (!thread) {
        thread_irq_restore(irq_flags);
        return 0;
    }
    runq_head = thread->next;
    if (runq_head) runq_head->prev = 0;
    else runq_tail = 0;
    thread->next = 0;
    thread->prev = 0;
    thread_irq_restore(irq_flags);
    return thread;
}

struct pros_thread *thread_current(void) {
    return current_thread;
}

enum thread_dispatch_path {
    THREAD_DISPATCH_COOPERATIVE = 1,
    THREAD_DISPATCH_INTERRUPT = 2,
};

static int thread_interrupt_frame_valid(
    const struct pros_interrupt_frame *frame,
    enum pros_interrupt_frame_kind frame_kind);

/* Restore a candidate to the tail without consuming the public enqueue-failure
 * hook: this is rollback of a speculative dequeue, not a new publication. */
static int thread_requeue_dequeued_candidate(struct pros_thread *thread)
{
    if (!thread || thread->state == PROS_THREAD_DEAD ||
        thread->state == PROS_THREAD_BLOCKED || thread->next || thread->prev ||
        runq_head == thread || !thread_process_runnable(thread))
        return -1;

    thread->state = PROS_THREAD_READY;
    thread->next = 0;
    thread->prev = runq_tail;
    if (runq_tail) runq_tail->next = thread;
    else runq_head = thread;
    runq_tail = thread;
    return 0;
}

static int thread_continuation_payload_consistent(
    const struct pros_thread *thread)
{
    if (!thread) return 0;
    switch (thread->continuation_kind) {
    case PROS_THREAD_CONTINUATION_FIRST_RUN_COOPERATIVE:
    case PROS_THREAD_CONTINUATION_COOPERATIVE:
        return !thread->interrupt_frame &&
               thread->interrupt_frame_kind == PROS_INTERRUPT_FRAME_NONE;
    case PROS_THREAD_CONTINUATION_INTERRUPT_FRAME:
        return thread_saved_interrupt_frame_owned_by_thread(
                   thread, thread->interrupt_frame,
                   (enum pros_interrupt_frame_kind)thread->interrupt_frame_kind) &&
               thread_interrupt_frame_valid(
                   thread->interrupt_frame,
                   (enum pros_interrupt_frame_kind)thread->interrupt_frame_kind);
    case PROS_THREAD_CONTINUATION_NONE:
    case PROS_THREAD_CONTINUATION_FIRST_RUN_IRET:
    default:
        return 0;
    }
}

static int thread_continuation_matches_dispatch(
    const struct pros_thread *thread, enum thread_dispatch_path path)
{
    if (!thread_continuation_payload_consistent(thread)) return 0;
    if (thread->continuation_kind ==
        PROS_THREAD_CONTINUATION_FIRST_RUN_COOPERATIVE)
        return path == THREAD_DISPATCH_COOPERATIVE ||
               path == THREAD_DISPATCH_INTERRUPT;
    if (thread->continuation_kind ==
        PROS_THREAD_CONTINUATION_COOPERATIVE)
        return path == THREAD_DISPATCH_COOPERATIVE;
    if (thread->continuation_kind ==
        PROS_THREAD_CONTINUATION_INTERRUPT_FRAME)
        return path == THREAD_DISPATCH_INTERRUPT;
    return 0;
}

/*
 * Both restore paths consume the same run queue. Scan only the entries that
 * existed at entry, rotating valid-but-incompatible continuations to the tail.
 * Thus one path cannot steal or discard a continuation owned by the other.
 */
static struct pros_thread *thread_dequeue_for_dispatch(
    enum thread_dispatch_path path)
{
    uint64_t irq_flags = thread_irq_save();
    uint64_t scan_limit = 0u;
    struct pros_thread *selected = 0;

    /*
     * The initial length snapshot, candidate rotation, and dequeue must be
     * one UP transaction. Nested queue helpers preserve this disabled state.
     */
    for (struct pros_thread *it = runq_head;
         it && scan_limit < 65536u; it = it->next)
        ++scan_limit;

    if (scan_limit == 65536u) {
        thread_irq_restore(irq_flags);
        return 0; /* Corrupt/cyclic queue: fail closed. */
    }

    for (uint64_t scanned = 0u; scanned < scan_limit; ++scanned) {
        struct pros_thread *next = thread_dequeue();
        if (!next) break;

        if (!thread_process_runnable(next)) {
            next->state = thread_ineligible_state(next);
            if (next->state == PROS_THREAD_DEAD) {
                next->interrupt_frame = 0;
                next->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
                next->continuation_kind = PROS_THREAD_CONTINUATION_NONE;
                next->blocked_syscall = 0u;
            }
            continue;
        }

        if (next->state == PROS_THREAD_DEAD) {
            next->interrupt_frame = 0;
            next->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
            next->continuation_kind = PROS_THREAD_CONTINUATION_NONE;
            next->blocked_syscall = 0u;
            continue;
        }
        if (next->state == PROS_THREAD_BLOCKED)
            continue;

        if (!thread_continuation_payload_consistent(next)) {
            /* A READY thread with no valid continuation is not dispatchable. */
            next->interrupt_frame = 0;
            next->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
            next->continuation_kind = PROS_THREAD_CONTINUATION_NONE;
            next->blocked_syscall = 0u;
            next->state = PROS_THREAD_DEAD;
            (void)thread_waitable_notify(next);
            continue;
        }

        if (thread_continuation_matches_dispatch(next, path)) {
            selected = next;
            break;
        }

        if (thread_requeue_dequeued_candidate(next) != 0)
            break;
    }

    thread_irq_restore(irq_flags);
    return selected;
}

int thread_schedule(void) {
    uint64_t irq_flags = thread_irq_save();
    struct pros_thread *next;
    struct pros_thread *prev = current_thread;

    next = thread_dequeue_for_dispatch(THREAD_DISPATCH_COOPERATIVE);
    if (!next) {
        thread_irq_restore(irq_flags);
        return -1;
    }

    /*
     * Queue the previous runnable thread before changing address spaces.
     * This keeps the old current thread/address space authoritative if either
     * queueing or the subsequent CR3 switch fails.
     */
    if (prev && prev != next && prev->state == PROS_THREAD_RUNNING) {
        if (thread_enqueue(prev) != 0) {
            (void)thread_enqueue(next);
            thread_irq_restore(irq_flags);
            return -1;
        }
    }

    if (thread_activate_dispatch_context(next, prev) != 0) {
        /*
         * The shared TSS/CR3 transaction rolled the predecessor context back.
         * Restore its queue ownership before returning to the caller.
         */
        if (prev && prev != next && prev->state == PROS_THREAD_READY &&
            thread_remove_queued(prev) == 0)
            prev->state = PROS_THREAD_RUNNING;
        (void)thread_enqueue(next);
        thread_irq_restore(irq_flags);
        return -1;
    }

    current_thread = next;
    current_thread->state = PROS_THREAD_RUNNING;
    thread_irq_restore(irq_flags);
    return 0;
}

/*
 * A CPL3 IRET frame is copied into storage owned by the thread object.
 * Its user RSP/SS tail is consumed by IRETQ, so it need not remain on the
 * transient syscall-entry stack. CPL0 frames stay on the kernel stack because
 * ring-0 IRET does not switch RSP.
 */
static struct pros_interrupt_frame *thread_capture_interrupt_frame(
    struct pros_thread *thread, struct pros_interrupt_frame *frame,
    enum pros_interrupt_frame_kind frame_kind) {
    if (!thread || !frame) return 0;
    if (frame_kind != PROS_INTERRUPT_FRAME_USER) return frame;

    uint64_t *destination = (uint64_t *)&thread->user_interrupt_frame_storage;
    const uint64_t *source = (const uint64_t *)frame;
    for (size_t i = 0; i < sizeof(thread->user_interrupt_frame_storage) / sizeof(uint64_t); ++i)
        destination[i] = source[i];
    return &thread->user_interrupt_frame_storage;
}

static int thread_interrupt_frame_valid(
    const struct pros_interrupt_frame *frame,
    enum pros_interrupt_frame_kind frame_kind) {
    if (!frame) return 0;
    if (frame_kind == PROS_INTERRUPT_FRAME_KERNEL)
        return frame->cs == 0x08u;
    if (frame_kind == PROS_INTERRUPT_FRAME_USER)
        return frame->cs == 0x1Bu &&
               frame->user_ss == 0x23u &&
               frame->user_rsp != 0u &&
               frame->user_rsp < 0x0000800000000000ULL &&
               (frame->rflags & 0x2u) != 0u &&
               (frame->rflags & ((3ULL << 12) | (1ULL << 14) |
                                 (1ULL << 17))) == 0u;
    return 0;
}

/*
 * Publish the fresh interrupt frame before retrying a blocked USER syscall.
 * This helper deliberately does not select a successor, switch CR3, or alter
 * TSS RSP0. The production IRQ scheduler calls it only after its preemption
 * and owned-stack gates; boot self-tests may exercise it without dispatching
 * from the bootstrap stack.
 */
static int thread_capture_and_retry_wait_frame(
    struct pros_thread *thread, struct pros_interrupt_frame *current_frame,
    enum pros_interrupt_frame_kind frame_kind)
{
    if (!thread || !current_frame ||
        !thread_interrupt_frame_valid(current_frame, frame_kind))
        return -1;

    struct pros_interrupt_frame *saved_frame =
        thread_capture_interrupt_frame(thread, current_frame, frame_kind);
    if (!saved_frame)
        return -1;

    thread->interrupt_frame = saved_frame;
    thread->interrupt_frame_kind = (uint32_t)frame_kind;
    thread->continuation_kind = PROS_THREAD_CONTINUATION_INTERRUPT_FRAME;

    if (thread->state == PROS_THREAD_BLOCKED &&
        thread->blocked_syscall != 0u &&
        frame_kind == PROS_INTERRUPT_FRAME_USER) {

        if (thread->wait_channel &&
            thread_wait_registration_valid(thread)) {

            (void)thread->wait_ops->retry(thread, thread->wait_channel);
        } else if (!thread->wait_channel &&
                   thread->wait_kind == PROS_THREAD_WAIT_NONE &&
                   !thread->wait_ops &&
                   thread->wait_registration.coordinator_bound) {
            /*
             * Coordinated waits intentionally publish no legacy primary
             * wait_channel/wait_ops tuple. Retry only after a terminal
             * coordinator claim; the scheduler IRQ path is non-reentrant
             * while it drains the generation-bound owner links.
             */

            uint64_t irq_flags = thread_irq_save();
            struct pros_wait_registration *registration =
                &thread->wait_registration;
            uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
            /*
             * Active registrations still own their thread pointer. Retirement
             * deliberately clears that pointer after the final owner link and
             * reference are gone, while preserving the generation/coordinator
             * record for a blocked thread's completion retry.
             */
            int registration_identity_valid =
                registration->generation == thread->wait_generation &&
                thread->wait_generation != 0u &&
                registration->coordinator_bound != 0u &&
                ((registration->state == PROS_WAIT_REGISTRATION_ACTIVE &&
                  registration->thread == thread) ||
                 (registration->state == PROS_WAIT_REGISTRATION_RETIRED &&
                  registration->thread == 0 &&
                  pros_wait_registration_idle(registration)));
            int valid_coordinated_wait =
                registration_identity_valid &&
                pros_wait_coordinator_read(&registration->coordinator,
                    thread->wait_generation, &coordinator_state, 0, 0) == 0;

            thread_irq_restore(irq_flags);

            if (valid_coordinated_wait &&
                (coordinator_state == PROS_WAIT_COORDINATOR_COMPLETED ||
                 coordinator_state == PROS_WAIT_COORDINATOR_DRAINING ||
                 coordinator_state == PROS_WAIT_COORDINATOR_RETIRED)) {

                (void)thread_wait_registration_complete_coordinated(thread);
            } else if (valid_coordinated_wait) {

            }
        }
    }
    return 0;
}

/* Kernel boot-selftest entry; validates stack ownership but never dispatches. */
int thread_scheduler_selftest_capture_wait_frame(
    struct pros_thread *thread, struct pros_interrupt_frame *current_frame,
    enum pros_interrupt_frame_kind frame_kind)
{
    if (!thread || !current_frame ||
        !thread_interrupt_frame_owned_by_thread(thread, current_frame,
                                                frame_kind) ||
        !thread_interrupt_frame_valid(current_frame, frame_kind))
        return -1;
    return thread_capture_and_retry_wait_frame(thread, current_frame,
                                               frame_kind);
}

/*
 * Retire a thread whose saved continuation cannot safely be resumed. Owner
 * callbacks run before scheduler metadata is cleared; any failed detach leaves
 * the thread's registration intact. The scheduler caller must then force the
 * thread to BLOCKED before abandoning the malformed continuation.
 */
static int thread_invalid_frame_cleanup(struct pros_thread *thread)
{
    if (!thread ||
        (thread->state != PROS_THREAD_RUNNING &&
         thread->state != PROS_THREAD_BLOCKED) ||
        thread_is_queued(thread))
        return -1;

    if (thread->wait_channel) {
        if (!thread_wait_registration_valid(thread) ||
            thread->wait_ops->cancel(thread, thread->wait_channel) != 0)
            return -1;
    } else if (thread->wait_registration.coordinator_bound) {
        if (thread_wait_registration_cancel_and_drain_coordinated(thread) != 0)
            return -1;
    } else if (!thread_wait_registration_valid(thread)) {
        return -1;
    }

    uint64_t flags = thread_irq_save();
    if (thread->wait_channel || thread->wait_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_ops || thread->wait_registration_pins != 0u ||
        thread->wait_pin_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_pin_owner ||
        !pros_wait_registration_idle(&thread->wait_registration)) {
        thread_irq_restore(flags);
        return -1;
    }

    thread->wait_kind = PROS_THREAD_WAIT_NONE;
    thread->wait_channel = 0;
    thread->wait_ops = 0;
    thread->blocked_syscall = 0u;
    thread->interrupt_frame = 0;
    thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    thread->continuation_kind = PROS_THREAD_CONTINUATION_NONE;
    thread->state = PROS_THREAD_DEAD;
    thread_irq_restore(flags);
    (void)thread_waitable_notify(thread);
    return 0;
}

struct pros_interrupt_frame *thread_schedule_interrupt(
    struct pros_interrupt_frame *current_frame,
    enum pros_interrupt_frame_kind frame_kind) {
    struct pros_thread *prev = current_thread;
    if (!current_frame) return current_frame;

    /* The selector privilege level must agree with the entry stub's tag. */
    if (!thread_interrupt_frame_valid(current_frame, frame_kind)) {
        /*
         * Never IRET through a frame whose kind/selectors disagree. The
         * cleanup helper retires either the legacy single-owner registration
         * or every link in a coordinated multi-owner registration. Failure
         * preserves the blocked thread and all still-owned queue references.
         */
        if (prev && thread_invalid_frame_cleanup(prev) != 0) {
            /*
             * A failed detach is a quarantine outcome, not permission to
             * resume a malformed continuation. Keep the owner registration
             * intact and force the thread off the runnable state.
             */
            uint64_t cleanup_flags = thread_irq_save();
            if (prev->state != PROS_THREAD_DEAD)
                prev->state = PROS_THREAD_BLOCKED;
            thread_irq_restore(cleanup_flags);
        }
        current_thread = 0;
        (void)thread_activate_bootstrap_stack();
        for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
    }

    /*
     * Boot self-tests and early initialization run on the bootstrap stack
     * even after temporary scheduler records have been reset. Until the first
     * real thread confirms its owned stack, timer IRQs may advance time but
     * must not dispatch a runnable thread from this non-schedulable context.
     */
    if (!thread_scheduler_preemption_enabled)
        return current_frame;

    /*
     * A non-NULL current thread may still be executing an early bootstrap
     * continuation on stack_top. Do not save/switch that frame as if it were
     * on the thread's owned stack. Keep the interrupted runnable context in
     * place; once execution is on its owned stack, normal preemption resumes.
     */
    if (prev && !thread_interrupt_frame_owned_by_thread(
                    prev, current_frame, frame_kind)) {
        if (thread_can_resume_interrupted(prev))
            return current_frame;
        current_thread = 0;
        (void)thread_activate_bootstrap_stack();
        for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
    }

    /*
     * current_thread is NULL only while the scheduler is parked in its
     * interruptible idle loop because no runnable thread existed. In that
     * case this frame belongs to the idle loop, not to a blocked thread.
     */
    if (prev &&
        thread_capture_and_retry_wait_frame(prev, current_frame,
                                            frame_kind) != 0) {
        prev->interrupt_frame = 0;
        prev->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
        prev->continuation_kind = PROS_THREAD_CONTINUATION_NONE;
        prev->state = PROS_THREAD_DEAD;
        (void)thread_waitable_notify(prev);
        current_thread = 0;
        (void)thread_activate_bootstrap_stack();
        for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
    }
    struct pros_thread *next =
        thread_dequeue_for_dispatch(THREAD_DISPATCH_INTERRUPT);
    if (!next) {
        /*
         * There is not yet a dedicated idle thread. Returning the saved
         * interrupt frame is safe only while the interrupted thread is
         * still eligible to execute. A process may have been blocked or
         * quarantined while its thread was running; resuming that frame
         * would bypass the process policy. Park the CPU until an interrupt
         * makes a runnable thread available instead of returning to it.
         */
        if (thread_interrupt_should_park_without_successor(prev)) {
            if (prev->state == PROS_THREAD_RUNNING) {
                prev->state = thread_ineligible_state(prev);
            }
            /*
             * A BLOCKED thread must never fall through to IRET merely
             * because its process remains runnable. Detach it before
             * enabling interrupts so an idle IRQ cannot overwrite its
             * saved syscall frame.
             */
            current_thread = 0;
            (void)thread_activate_bootstrap_stack();
            for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
        }
        return current_frame;
    }

    /*
     * Queue the interrupted thread before changing address spaces. If the
     * queue operation fails, the interrupted frame and current address space
     * remain authoritative. If the CR3 switch fails, the previous thread is
     * already safely queued and the candidate is requeued.
     */
    /*
     * BLOCKED predecessors are not queued. A predecessor that became READY
     * through the post-publication IPC wake retry is already on the run queue;
     * only the still-running interrupted predecessor needs enqueueing here.
     */
    if (prev && prev->state == PROS_THREAD_RUNNING) {
        if (!thread_process_runnable(prev)) {
            prev->state = thread_ineligible_state(prev);
        } else if (thread_enqueue(prev) != 0) {
            (void)thread_enqueue(next);
            return current_frame;
        }
    }

    if (thread_activate_dispatch_context(next, prev) != 0) {
        /* Undo predecessor requeue before deciding whether it may IRET-resume. */
        if (prev && prev->state == PROS_THREAD_READY &&
            thread_remove_queued(prev) == 0)
            prev->state = PROS_THREAD_RUNNING;
        (void)thread_enqueue(next);

        /*
         * Never IRET back into a process that became blocked/quarantined while
         * running, even if its replacement could not be activated. Keep the
         * CPU in an interruptible idle loop; a later IRQ can retry scheduling.
         */
        if (thread_interrupt_should_park_after_switch_failure(prev)) {
            prev->state = thread_ineligible_state(prev);
            current_thread = 0;
            (void)thread_activate_bootstrap_stack();
            for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
        }
        return current_frame;
    }

    current_thread = next;
    current_thread->state = PROS_THREAD_RUNNING;

    if (next->interrupt_frame) {
        if (frame_kind == PROS_INTERRUPT_FRAME_USER)
            syscall_debug_selected_frame(next->interrupt_frame);
        return next->interrupt_frame;
    }

    /* First interrupt-driven run: synthesize a complete long-mode IRET frame. */
    /*
     * Long mode always restores SS:RSP with IRETQ, including a CPL0 return.
     * Keep all five IRET words in every frame; a three-word kernel tail makes
     * IRETQ read the guard page above this stack while loading RSP/SS.
     */
    const size_t kernel_frame_size = sizeof(struct pros_interrupt_frame);
    const size_t cooperative_frame_size =
        PROS_THREAD_COOPERATIVE_STARTUP_WORDS * sizeof(uint64_t);
    /*
     * thread_initialize() owns the top seven qwords as its cooperative
     * startup image. Keep the first IRET image immediately below that range:
     * IRETQ still loads RSP from frame->user_rsp (kernel_stack_top), while
     * neither first-run restore format can overwrite the other's image.
     */
    uint64_t kernel_stack_top =
        (uint64_t)(uintptr_t)next->kernel_stack_base +
        next->kernel_stack_size;
    if (kernel_stack_top < kernel_frame_size + cooperative_frame_size)
        return current_frame;
    struct pros_interrupt_frame *frame =
        (struct pros_interrupt_frame *)(uintptr_t)(
            kernel_stack_top - kernel_frame_size - cooperative_frame_size);
    next->continuation_kind = PROS_THREAD_CONTINUATION_FIRST_RUN_IRET;
    frame->rax = frame->rbx = frame->rcx = frame->rdx = 0;
    frame->rsi = frame->rdi = frame->rbp = 0;
    frame->r8 = frame->r9 = frame->r10 = frame->r11 = 0;
    frame->r12 = (uint64_t)(uintptr_t)next;
    frame->r13 = frame->r14 = frame->r15 = 0;
    frame->rip = (uint64_t)(uintptr_t)thread_start_trampoline;
    frame->cs = 0x08;
    frame->rflags = 0x202;
    frame->user_rsp = kernel_stack_top;
    frame->user_ss = 0; /* Long-mode kernel SS is the permitted null selector. */
    next->interrupt_frame = frame;
    next->interrupt_frame_kind = PROS_INTERRUPT_FRAME_KERNEL;
    next->continuation_kind = PROS_THREAD_CONTINUATION_INTERRUPT_FRAME;
    if (frame_kind == PROS_INTERRUPT_FRAME_USER)
        syscall_debug_selected_frame(frame);
    return frame;
}

/*
 * The scheduler's current wake/cancel handoff is legacy single-owner only.
 * Until the coordinated detach-all handoff is implemented, fail closed for
 * coordinator-bound registrations rather than publishing READY while another
 * independently-owned queue/deadline link may still reference this thread.
 */
static int thread_wait_legacy_handoff_allowed(
    const struct pros_thread *thread)
{
    return thread && thread->wait_registration.coordinator_bound == 0u;
}

static int thread_wait_ops_complete(
    const struct pros_thread_wait_ops *wait_ops)
{
    return wait_ops && wait_ops->validate &&
           wait_ops->preflight_cancel && wait_ops->retry &&
           wait_ops->cancel;
}

/* Start a new immutable completion generation before queue publication. */
static int thread_wait_completion_begin(struct pros_thread *thread)
{
    if (!thread || thread->wait_generation == UINT64_MAX)
        return -1;
    uint64_t generation = thread->wait_generation + 1u;
    if (pros_wait_completion_init(&thread->wait_completion, generation) != 0)
        return -1;
    thread->wait_generation = generation;
    return 0;
}

/*
 * Owner queues store pointers to generation-tagged registration-link nodes;
 * each node refers back to the pinned thread descriptor through its owning
 * registration. The registration's base reference protects the blocked wait,
 * and each published owner link carries an additional reference until detach.
 * IRQ exclusion serializes these mutations on the current UP kernel only; it
 * is not an SMP locking primitive.
 */
/*
 * Start the shared registration before any owner queue is touched. This is
 * deliberately distinct from the legacy single-owner pin path: the thread
 * remains RUNNING and no primary owner tuple is published while owners are
 * being attached. Callers must still hold the relevant owner lock for each
 * individual retain/attach/queue-publication transaction.
 */
int thread_wait_registration_begin_coordinated_mode(
    struct pros_thread *thread, uint32_t expected_links,
    uint32_t wait_mode, uint32_t object_count)
{
    if (!thread || expected_links == 0u ||
        expected_links > PROS_WAIT_REGISTRATION_MAX_LINKS ||
        (wait_mode != PROS_WAIT_SET_ANY && wait_mode != PROS_WAIT_SET_ALL) ||
        object_count == 0u || object_count > PROS_WAIT_SET_MAX_OBJECTS ||
        object_count > expected_links)
        return -1;

    uint64_t flags = thread_irq_save();
    if (thread->state != PROS_THREAD_RUNNING ||
        thread->wait_generation == UINT64_MAX ||
        thread->wait_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_channel || thread->wait_ops ||
        thread->wait_registration_pins != 0u ||
        thread->wait_pin_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_pin_owner ||
        !pros_wait_registration_idle(&thread->wait_registration)) {
        thread_irq_restore(flags);
        return -1;
    }

    uint64_t generation = thread->wait_generation + 1u;
    if (pros_wait_registration_begin_coordinated(
            &thread->wait_registration, thread, generation,
            expected_links) != 0 ||
        pros_wait_coordinator_set_mode(&thread->wait_registration.coordinator,
            generation, wait_mode, object_count) != 0) {
        if (thread->wait_registration.state == PROS_WAIT_REGISTRATION_ACTIVE) {
            if (pros_wait_registration_abort_coordinator(
                    &thread->wait_registration, generation) == 0 &&
                pros_wait_registration_retire_coordinator(
                    &thread->wait_registration, generation) == 0)
                (void)pros_wait_registration_retire(
                    &thread->wait_registration);
        }
        thread_irq_restore(flags);
        return -1;
    }
    if (pros_wait_completion_init(&thread->wait_completion, generation) != 0) {
        if (pros_wait_registration_abort_coordinator(
                &thread->wait_registration, generation) == 0 &&
            pros_wait_registration_retire_coordinator(
                &thread->wait_registration, generation) == 0)
            (void)pros_wait_registration_retire(
                &thread->wait_registration);
        thread_irq_restore(flags);
        return -1;
    }

    thread->wait_generation = generation;
    thread_irq_restore(flags);
    return 0;
}

int thread_wait_registration_begin_coordinated(struct pros_thread *thread,
                                                uint32_t expected_links)
{
    return thread_wait_registration_begin_coordinated_mode(
        thread, expected_links, PROS_WAIT_SET_ANY, expected_links);
}

/*
 * Roll back only a still-unpublished ARMING transaction. Once any owner link
 * is published, its owner must detach it under that owner's lock; this helper
 * intentionally refuses partial or terminal registrations.
 */
int thread_wait_registration_abort_coordinated(struct pros_thread *thread)
{
    if (!thread)
        return -1;
    uint64_t flags = thread_irq_save();
    struct pros_wait_registration *registration = &thread->wait_registration;
    uint64_t generation = thread->wait_generation;
    if (thread->state != PROS_THREAD_RUNNING || generation == 0u ||
        thread->wait_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_channel || thread->wait_ops ||
        thread->wait_registration_pins != 0u ||
        thread->wait_pin_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_pin_owner ||
        registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        registration->thread != thread ||
        registration->generation != generation ||
        !registration->coordinator_bound ||
        registration->link_count != 0u || registration->references != 1u ||
        registration->coordinator.state != PROS_WAIT_COORDINATOR_ARMING ||
        registration->coordinator.generation != generation ||
        registration->coordinator.published_links != 0u ||
        registration->coordinator.drained_links != 0u) {
        thread_irq_restore(flags);
        return -1;
    }

    if (pros_wait_registration_abort_coordinator(registration,
                                                  generation) != 0 ||
        pros_wait_registration_retire_coordinator(registration,
                                                   generation) != 0 ||
        pros_wait_registration_retire(registration) != 0) {
        thread_irq_restore(flags);
        return -1;
    }
    thread_irq_restore(flags);
    return 0;
}

/*
 * Abort a partially published ARMING transaction. Published links are
 * removed under their own owner locks by the common drain path; if any detach
 * fails, the coordinator remains DRAINING and this function is retryable.
 */
int thread_wait_registration_abort_and_drain_coordinated(
    struct pros_thread *thread)
{
    if (!thread)
        return -1;

    uint64_t flags = thread_irq_save();
    struct pros_wait_registration *registration = &thread->wait_registration;
    uint64_t generation = thread->wait_generation;
    uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
    uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
    uint32_t winner_index = PROS_WAIT_WINNER_NONE;
    if (thread->state != PROS_THREAD_RUNNING || generation == 0u ||
        thread->wait_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_channel || thread->wait_ops ||
        thread->wait_registration_pins != registration->link_count ||
        thread->wait_pin_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_pin_owner ||
        registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        registration->thread != thread ||
        registration->generation != generation ||
        !registration->coordinator_bound ||
        registration->link_count == 0u ||
        registration->references != registration->link_count + 1u ||
        !pros_wait_registration_consistent(registration) ||
        pros_wait_coordinator_read(&registration->coordinator, generation,
            &coordinator_state, &outcome, &winner_index) != 0 ||
        outcome != PROS_WAIT_OUTCOME_NONE ||
        winner_index != PROS_WAIT_WINNER_NONE ||
        (coordinator_state != PROS_WAIT_COORDINATOR_ARMING &&
         coordinator_state != PROS_WAIT_COORDINATOR_DRAINING)) {
        thread_irq_restore(flags);
        return -1;
    }

    if (coordinator_state == PROS_WAIT_COORDINATOR_ARMING &&
        pros_wait_registration_abort_coordinator(registration,
                                                  generation) != 0) {
        thread_irq_restore(flags);
        return -1;
    }
    thread_irq_restore(flags);

    return thread_wait_registration_drain_coordinated(thread);
}

/*
 * Cancel a coordinated wait without resuming its thread. Used when a saved
 * continuation is no longer safe to execute (for example, an invalid IRET
 * frame). A pending wait claims CANCELLED; an already-completed result is
 * preserved, but every owner link is still drained before the caller retires
 * the thread. A failed owner detach leaves the DRAINING registration intact
 * so cleanup can be retried without losing queue membership or references.
 */
int thread_wait_registration_cancel_and_drain_coordinated(
    struct pros_thread *thread)
{
    if (!thread)
        return -1;

    uint64_t flags = thread_irq_save();
    struct pros_wait_registration *registration = &thread->wait_registration;
    uint64_t generation = thread->wait_generation;
    uint32_t state = PROS_WAIT_COORDINATOR_EMPTY;
    uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
    uint32_t winner = PROS_WAIT_WINNER_NONE;

    if ((thread->state != PROS_THREAD_RUNNING &&
         thread->state != PROS_THREAD_BLOCKED) ||
        thread->wait_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_channel || thread->wait_ops ||
        thread->wait_pin_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_pin_owner || generation == 0u ||
        !registration->coordinator_bound ||
        registration->generation != generation ||
        !pros_wait_registration_consistent(registration)) {
        thread_irq_restore(flags);
        return -1;
    }

    if (registration->state == PROS_WAIT_REGISTRATION_RETIRED) {
        int idle = pros_wait_registration_idle(registration) &&
                   thread->wait_registration_pins == 0u;
        int retired = pros_wait_coordinator_read(&registration->coordinator,
            generation, &state, &outcome, &winner) == 0 &&
            state == PROS_WAIT_COORDINATOR_RETIRED;
        thread_irq_restore(flags);
        return idle && retired ? 0 : -1;
    }
    if (registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        registration->thread != thread ||
        pros_wait_coordinator_read(&registration->coordinator, generation,
            &state, &outcome, &winner) != 0) {
        thread_irq_restore(flags);
        return -1;
    }

    /* A frame can be lost before the first owner link is published. */
    if (registration->link_count == 0u) {
        thread_irq_restore(flags);
        return thread_wait_registration_abort_coordinated(thread);
    }
    if (thread->wait_registration_pins != registration->link_count ||
        registration->references != registration->link_count + 1u) {
        thread_irq_restore(flags);
        return -1;
    }

    if (state == PROS_WAIT_COORDINATOR_ARMING) {
        if (outcome != PROS_WAIT_OUTCOME_NONE ||
            winner != PROS_WAIT_WINNER_NONE ||
            pros_wait_registration_abort_coordinator(
                registration, generation) != 0) {
            thread_irq_restore(flags);
            return -1;
        }
    } else if (state == PROS_WAIT_COORDINATOR_PENDING) {
        if (outcome != PROS_WAIT_OUTCOME_NONE ||
            winner != PROS_WAIT_WINNER_NONE ||
            pros_wait_coordinator_claim(&registration->coordinator,
                generation, PROS_WAIT_OUTCOME_CANCELLED,
                PROS_WAIT_WINNER_NONE) != 1) {
            thread_irq_restore(flags);
            return -1;
        }
    } else if (state != PROS_WAIT_COORDINATOR_COMPLETED &&
               state != PROS_WAIT_COORDINATOR_DRAINING) {
        thread_irq_restore(flags);
        return -1;
    }

    thread_irq_restore(flags);
    return thread_wait_registration_drain_coordinated(thread);
}

static int thread_wait_registration_pin(struct pros_thread *thread,
                                         uint32_t wait_kind, void *owner)
{
    if (!thread || !owner || wait_kind == PROS_THREAD_WAIT_NONE)
        return -1;
    /*
     * Inspect and publish the registration under the same IRQ-excluded
     * critical section. Checking idle before disabling interrupts leaves a
     * needless window in which an interrupt-side teardown could change it.
     */
    uint64_t flags = thread_irq_save();
    if (thread->state == PROS_THREAD_DEAD ||
        thread->wait_registration_pins != 0u ||
        thread->wait_pin_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_pin_owner != 0 ||
        !pros_wait_registration_idle(&thread->wait_registration)) {
        thread_irq_restore(flags);
        return -1;
    }
    if (pros_wait_registration_begin(&thread->wait_registration, thread,
                                     thread->wait_generation + 1u) != 0) {
        thread_irq_restore(flags);
        return -1;
    }
    if (pros_wait_registration_attach(&thread->wait_registration, wait_kind,
                                      owner) != 0) {
        (void)pros_wait_registration_abort(&thread->wait_registration);
        thread_irq_restore(flags);
        return -1;
    }
    thread->wait_registration_pins = 1u;
    thread->wait_pin_kind = wait_kind;
    thread->wait_pin_owner = owner;
    thread_irq_restore(flags);
    return 0;
}

static int thread_wait_registration_attach_link_internal(
    struct pros_thread *thread, uint32_t wait_kind, void *wait_owner,
    const struct pros_wait_owner_ops *ops)
{
    if (!thread || !wait_owner || wait_kind == PROS_THREAD_WAIT_NONE ||
        (ops && !pros_wait_owner_ops_valid(ops, wait_kind)))
        return -1;
    uint64_t flags = thread_irq_save();
    struct pros_wait_registration *registration = &thread->wait_registration;
    int coordinated_arming = registration->coordinator_bound != 0u;
    int valid_registration = 0;
    if (coordinated_arming) {
        uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
        valid_registration =
            ops != 0 &&
            thread->state == PROS_THREAD_RUNNING &&
            thread->wait_kind == PROS_THREAD_WAIT_NONE &&
            !thread->wait_channel && !thread->wait_ops &&
            thread->wait_pin_kind == PROS_THREAD_WAIT_NONE &&
            !thread->wait_pin_owner &&
            registration->link_count <
                registration->coordinator.expected_links &&
            pros_wait_coordinator_read(&registration->coordinator,
                thread->wait_generation, &coordinator_state, 0, 0) == 0 &&
            coordinator_state == PROS_WAIT_COORDINATOR_ARMING;
        /* A coordinated transaction may contain only typed owner links. */
        for (uint32_t i = 0u; valid_registration &&
             i < registration->link_count; ++i) {
            if (!registration->links[i].ops)
                valid_registration = 0;
        }
    } else {
        valid_registration =
            thread->state == PROS_THREAD_BLOCKED &&
            thread->wait_kind != PROS_THREAD_WAIT_NONE &&
            thread->wait_channel && thread->wait_ops &&
            thread->wait_pin_kind != PROS_THREAD_WAIT_NONE &&
            thread->wait_pin_kind == thread->wait_kind &&
            thread->wait_pin_owner == thread->wait_channel &&
            thread->wait_pin_owner &&
            registration->link_count != 0u &&
            pros_wait_registration_has_link(registration, thread,
                thread->wait_generation, thread->wait_pin_kind,
                thread->wait_pin_owner);
    }
    if (thread->state == PROS_THREAD_DEAD ||
        thread->wait_generation == 0u ||
        registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        registration->thread != thread ||
        registration->generation != thread->wait_generation ||
        pros_wait_completion_read(&thread->wait_completion, 0, 0) != 0 ||
        registration->link_count >= PROS_WAIT_REGISTRATION_MAX_LINKS ||
        thread->wait_registration_pins != registration->link_count ||
        registration->references != registration->link_count + 1u ||
        !valid_registration) {
        thread_irq_restore(flags);
        return -1;
    }
    int rc = ops
        ? pros_wait_registration_attach_with_ops(registration, wait_kind,
                                                  wait_owner, ops)
        : pros_wait_registration_attach(registration, wait_kind, wait_owner);
    if (rc != 0) {
        thread_irq_restore(flags);
        return -1;
    }
    ++thread->wait_registration_pins;
    thread_irq_restore(flags);
    return 0;
}

int thread_wait_registration_attach_link(struct pros_thread *thread,
                                          uint32_t wait_kind, void *wait_owner)
{
    return thread_wait_registration_attach_link_internal(
        thread, wait_kind, wait_owner, 0);
}

int thread_wait_registration_attach_link_with_ops(
    struct pros_thread *thread, uint32_t wait_kind, void *wait_owner,
    const struct pros_wait_owner_ops *ops)
{
    /*
     * The caller holds the owner's lock from its condition check through
     * queue publication. Retain before publishing registration metadata so
     * the owner cannot disappear while the link is being installed.
     */
    if (!pros_wait_owner_ops_valid(ops, wait_kind) || !wait_owner ||
        ops->retain_owner(wait_owner) != 0)
        return -1;
    if (thread_wait_registration_attach_link_internal(
            thread, wait_kind, wait_owner, ops) != 0) {
        /* Failed attach never published a queue link; unwind the strong ref. */
        (void)ops->release_owner(wait_owner);
        return -1;
    }
    return 0;
}

int thread_wait_registration_publish_link_with_ops(
    struct pros_thread *thread, uint32_t wait_kind, void *wait_owner,
    const struct pros_wait_owner_ops *ops,
    struct pros_wait_owner_release *release)
{
    if (!release)
        return -1;
    release->ops = 0;
    release->owner = 0;
    release->kind = PROS_THREAD_WAIT_NONE;
    release->state = PROS_WAIT_OWNER_RELEASE_EMPTY;
    if (!thread || !wait_owner ||
        !pros_wait_owner_ops_valid(ops, wait_kind))
        return -1;

    /*
     * The caller holds this owner's lock. Retain before exposing the
     * generation-bound link; publish_locked then installs the queue node
     * under the same lock, closing the metadata/queue gap. If attachment
     * fails after retain succeeds, return a deferred release token so the
     * caller can drop the reference only after unlocking.
     */
    if (ops->retain_owner(wait_owner) != 0)
        return -1;
    if (thread_wait_registration_attach_link_internal(
            thread, wait_kind, wait_owner, ops) != 0) {
        release->ops = ops;
        release->owner = wait_owner;
        release->kind = wait_kind;
        release->state = PROS_WAIT_OWNER_RELEASE_PENDING;
        return -1;
    }
    struct pros_wait_registration_link *link =
        pros_wait_registration_find_link(&thread->wait_registration,
                                         wait_kind, wait_owner);
    if (link && ops->publish_locked(link) == 0) {
        if (!thread->wait_registration.coordinator_bound ||
            pros_wait_registration_publish_link(link) == 0)
            return 0;

        /*
         * Queue publication succeeded but coordinator accounting did not.
         * Roll back under this owner's lock before dropping registration
         * metadata or its strong owner reference.
         */
        if (ops->detach_locked(link) != 0)
            return -1;
    }

    /*
     * A failed link publication aborts the whole arming transaction. Other
     * already-published links must be drained by their respective owners.
     */
    if (thread->wait_registration.coordinator_bound &&
        pros_wait_registration_abort_coordinator(
            &thread->wait_registration, thread->wait_generation) != 0)
        return -1;

    /*
     * publish_locked is contractually all-or-nothing. Remove the metadata
     * while still under the owner's lock, but defer dropping the strong owner
     * reference until the caller has released that lock.
     */
    if (thread_wait_registration_detach_link_deferred(
            thread, wait_kind, wait_owner, release) != 0)
        return -1;
    return -1;
}

int thread_wait_registration_detach_link_deferred(
    struct pros_thread *thread, uint32_t wait_kind, void *wait_owner,
    struct pros_wait_owner_release *release)
{
    if (!thread || !wait_owner || wait_kind == PROS_THREAD_WAIT_NONE ||
        !release)
        return -1;
    release->ops = 0;
    release->owner = 0;
    release->kind = PROS_THREAD_WAIT_NONE;
    release->state = PROS_WAIT_OWNER_RELEASE_EMPTY;
    uint64_t flags = thread_irq_save();
    struct pros_wait_registration *registration = &thread->wait_registration;
    int primary = thread->wait_pin_kind == wait_kind &&
                  thread->wait_pin_owner == wait_owner;
    struct pros_wait_registration_link *link =
        pros_wait_registration_find_link(registration, wait_kind, wait_owner);
    const struct pros_wait_owner_ops *owner_ops = link ? link->ops : 0;
    if (thread->wait_generation == 0u ||
        registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        registration->thread != thread ||
        registration->generation != thread->wait_generation ||
        registration->link_count == 0u ||
        thread->wait_registration_pins != registration->link_count ||
        registration->references != registration->link_count + 1u ||
        !link || !pros_wait_registration_has_link(registration, thread,
            thread->wait_generation, wait_kind, wait_owner) ||
        (owner_ops && !pros_wait_owner_ops_valid(owner_ops, wait_kind)) ||
        (primary && (thread->wait_kind != PROS_THREAD_WAIT_NONE ||
                     thread->wait_channel || thread->wait_ops)) ||
        (!primary && registration->link_count == 1u &&
         (thread->wait_kind != PROS_THREAD_WAIT_NONE ||
          thread->wait_channel || thread->wait_ops))) {
        thread_irq_restore(flags);
        return -1;
    }

    /*
     * The backend has already removed the queue entry under this owner's
     * lock. Account that detach before clearing the generation-bound link.
     */
    if (registration->coordinator_bound &&
        link->coordinator_published && !link->coordinator_drained &&
        pros_wait_registration_drain_link(link) != 0) {
        thread_irq_restore(flags);
        return -1;
    }
    if (pros_wait_registration_detach(registration, wait_kind,
                                      wait_owner) != 0) {
        thread_irq_restore(flags);
        return -1;
    }
    --thread->wait_registration_pins;
    if (primary) {
        thread->wait_pin_kind = PROS_THREAD_WAIT_NONE;
        thread->wait_pin_owner = 0;
    }
    if (registration->link_count == 0u) {
        if (thread->wait_registration_pins != 0u ||
            thread->wait_pin_kind != PROS_THREAD_WAIT_NONE ||
            thread->wait_pin_owner != 0 ||
            (registration->coordinator_bound &&
             pros_wait_registration_retire_coordinator(
                 registration, thread->wait_generation) != 0) ||
            pros_wait_registration_retire(registration) != 0) {
            thread_irq_restore(flags);
            return -1;
        }
    }
    if (owner_ops) {
        release->ops = owner_ops;
        release->owner = wait_owner;
        release->kind = wait_kind;
        release->state = PROS_WAIT_OWNER_RELEASE_PENDING;
    }
    thread_irq_restore(flags);
    return 0;
}

int thread_wait_owner_release_dispatch(struct pros_wait_owner_release *release)
{
    if (!release || release->state != PROS_WAIT_OWNER_RELEASE_PENDING ||
        !release->ops || !release->owner ||
        !pros_wait_owner_ops_valid(release->ops, release->kind))
        return -1;
    const struct pros_wait_owner_ops *ops = release->ops;
    void *owner = release->owner;
    uint64_t owner_lock_token = 0u;

    /*
     * Every release callback runs with exactly its owner's lock held.
     * Deferred tokens reach this function only after the original caller has
     * dropped that lock, so reacquire it here. A lock failure leaves the token
     * pending and retryable; callback failure consumes it to prevent a
     * potentially unsafe double decrement.
     */
    if (ops->lock_owner(owner, &owner_lock_token) != 0)
        return -1;

    release->ops = 0;
    release->owner = 0;
    release->kind = PROS_THREAD_WAIT_NONE;
    release->state = PROS_WAIT_OWNER_RELEASE_CONSUMED;
    int rc = ops->release_owner(owner);
    ops->unlock_owner(owner, owner_lock_token);
    return rc;
}

/*
 * Drain a coordinated registration only after a terminal claim or an
 * explicit ARMING abort. Each backend lock is acquired independently; no
 * callback or reference release is allowed to run under another owner's lock.
 */
int thread_wait_registration_drain_coordinated(struct pros_thread *thread)
{
    if (!thread)
        return -1;

    uint64_t flags = thread_irq_save();
    struct pros_wait_registration *registration = &thread->wait_registration;
    uint64_t generation = thread->wait_generation;
    uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
    if (generation == 0u || !registration->coordinator_bound ||
        registration->thread != thread ||
        registration->generation != generation ||
        registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        pros_wait_coordinator_read(&registration->coordinator, generation,
            &coordinator_state, 0, 0) != 0 ||
        (coordinator_state != PROS_WAIT_COORDINATOR_COMPLETED &&
         coordinator_state != PROS_WAIT_COORDINATOR_DRAINING)) {
        thread_irq_restore(flags);
        return -1;
    }
    thread_irq_restore(flags);

    if (coordinator_state == PROS_WAIT_COORDINATOR_COMPLETED &&
        pros_wait_coordinator_begin_drain(&registration->coordinator,
                                          generation) != 0)
        return -1;

    for (;;) {
        flags = thread_irq_save();
        if (thread->wait_generation != generation ||
            registration->generation != generation ||
            !registration->coordinator_bound ||
            !pros_wait_registration_consistent(registration)) {
            thread_irq_restore(flags);
            return -1;
        }
        if (registration->state == PROS_WAIT_REGISTRATION_RETIRED &&
            registration->link_count == 0u) {
            int retired = pros_wait_registration_idle(registration);
            thread_irq_restore(flags);
            return retired ? 0 : -1;
        }
        if (registration->thread != thread ||
            registration->state != PROS_WAIT_REGISTRATION_ACTIVE) {
            thread_irq_restore(flags);
            return -1;
        }

        struct pros_wait_registration_link *link = 0;
        for (uint32_t i = 0u;
             i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
            if (registration->links[i].linked) {
                link = &registration->links[i];
                break;
            }
        }
        if (!link || !link->ops ||
            !pros_wait_owner_ops_valid(link->ops, link->kind) ||
            link->generation != generation || !link->owner) {
            thread_irq_restore(flags);
            return -1;
        }
        const struct pros_wait_owner_ops *ops = link->ops;
        void *owner = link->owner;
        uint32_t kind = link->kind;
        uint32_t link_index = PROS_WAIT_WINNER_NONE;
        for (uint32_t i = 0u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
            if (&registration->links[i] == link) {
                link_index = i;
                break;
            }
        }
        thread_irq_restore(flags);

        uint64_t owner_lock_token = 0u;
        if (ops->lock_owner(owner, &owner_lock_token) != 0)
            return -1;

        flags = thread_irq_save();
        int still_current =
            thread->wait_generation == generation &&
            registration->state == PROS_WAIT_REGISTRATION_ACTIVE &&
            registration->thread == thread &&
            registration->generation == generation &&
            link->linked && link->registration == registration &&
            link->generation == generation && link->owner == owner &&
            link->kind == kind && link->ops == ops;
        thread_irq_restore(flags);

        struct pros_wait_owner_release release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        uint32_t terminal_outcome = PROS_WAIT_OUTCOME_NONE;
        uint32_t winner_index = PROS_WAIT_WINNER_NONE;
        uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
        int coordinator_rc = pros_wait_coordinator_read(
            &registration->coordinator, generation, &coordinator_state,
            &terminal_outcome, &winner_index);
        int detach_rc = -1;
        if (still_current && link_index != PROS_WAIT_WINNER_NONE &&
            coordinator_rc == 0 &&
            (coordinator_state == PROS_WAIT_COORDINATOR_DRAINING ||
             coordinator_state == PROS_WAIT_COORDINATOR_RETIRED) &&
            ops->validate_locked(link) == 0 &&
            ops->detach_locked(link) == 0)
            detach_rc = thread_wait_registration_detach_link_deferred(
                thread, kind, owner, &release);

        ops->unlock_owner(owner, owner_lock_token);
        if (detach_rc != 0)
            return -1;
        /*
         * The registration link is detached, but its strong owner reference
         * is still held by release. This is the safe window for owner-specific
         * handoff that must run after unlock (EVENT signal reassignment).
         */
        if (ops->post_detach)
            ops->post_detach(owner, thread, generation, kind, link_index,
                             terminal_outcome, winner_index);
        if (release.state == PROS_WAIT_OWNER_RELEASE_PENDING &&
            thread_wait_owner_release_dispatch(&release) != 0)
            return -1;
    }
}

/*
 * Complete a terminal coordinated wait after every owner link has drained.
 * The immutable coordinator result is copied into the thread completion
 * record before attempting READY publication, so enqueue failure is retryable.
 */
/*
 * Publish all typed links, recheck each condition under its own owner lock,
 * then commit RUNNING -> BLOCKED while interrupts are disabled. A completion
 * claimed during ARMING/recheck is drained synchronously without sleeping.
 */
int thread_wait_registration_arm_and_block_coordinated(
    struct pros_thread *thread)
{
    if (!thread || thread->state != PROS_THREAD_RUNNING ||
        !thread_process_runnable(thread) ||
        thread->wait_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_channel || thread->wait_ops)
        return -1;

    uint64_t flags = thread_irq_save();
    struct pros_wait_registration *registration = &thread->wait_registration;
    uint64_t generation = thread->wait_generation;
    uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
    if (generation == 0u || !registration->coordinator_bound ||
        registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        registration->thread != thread ||
        registration->generation != generation ||
        !pros_wait_registration_consistent(registration) ||
        registration->link_count == 0u ||
        registration->link_count != registration->coordinator.expected_links ||
        registration->references != registration->link_count + 1u ||
        thread->wait_registration_pins != registration->link_count ||
        thread->wait_pin_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_pin_owner ||
        pros_wait_coordinator_read(&registration->coordinator, generation,
            &coordinator_state, 0, 0) != 0 ||
        (coordinator_state != PROS_WAIT_COORDINATOR_ARMING &&
         coordinator_state != PROS_WAIT_COORDINATOR_PENDING)) {
        thread_irq_restore(flags);
        return -1;
    }
    thread_irq_restore(flags);

    if (coordinator_state == PROS_WAIT_COORDINATOR_ARMING &&
        pros_wait_coordinator_arm(&registration->coordinator, generation) != 0)
        return -1;

    for (uint32_t i = 0u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
        flags = thread_irq_save();
        if (thread->wait_generation != generation ||
            registration->generation != generation ||
            !registration->coordinator_bound ||
            !pros_wait_registration_consistent(registration)) {
            thread_irq_restore(flags);
            return -1;
        }
        if (registration->state == PROS_WAIT_REGISTRATION_RETIRED &&
            pros_wait_registration_idle(registration)) {
            thread_irq_restore(flags);
            return thread_wait_registration_complete_coordinated(thread) == 1
                       ? 1 : -1;
        }
        if (registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
            registration->thread != thread) {
            thread_irq_restore(flags);
            return -1;
        }
        struct pros_wait_registration_link *link = &registration->links[i];
        if (!link->linked) {
            thread_irq_restore(flags);
            continue;
        }
        const struct pros_wait_owner_ops *ops = link->ops;
        void *owner = link->owner;
        uint32_t kind = link->kind;
        if (!ops || !pros_wait_owner_ops_valid(ops, kind) ||
            link->generation != generation ||
            link->coordinator_published != 1u) {
            thread_irq_restore(flags);
            return -1;
        }
        thread_irq_restore(flags);

        uint64_t owner_lock_token = 0u;
        if (ops->lock_owner(owner, &owner_lock_token) != 0)
            return -1;

        flags = thread_irq_save();
        int still_current =
            thread->wait_generation == generation &&
            registration->state == PROS_WAIT_REGISTRATION_ACTIVE &&
            registration->thread == thread &&
            registration->generation == generation &&
            link->linked && link->registration == registration &&
            link->generation == generation && link->owner == owner &&
            link->kind == kind && link->ops == ops;
        thread_irq_restore(flags);

        int recheck_rc = -1;
        if (still_current && ops->validate_locked(link) == 0)
            recheck_rc = ops->recheck_locked(link);
        ops->unlock_owner(owner, owner_lock_token);
        if (recheck_rc < 0)
            return -1;
        if (recheck_rc > 0) {
            uint32_t state = PROS_WAIT_COORDINATOR_EMPTY;
            if (pros_wait_coordinator_read(&registration->coordinator,
                    generation, &state, 0, 0) != 0 ||
                state != PROS_WAIT_COORDINATOR_COMPLETED)
                return -1;
            return thread_wait_registration_complete_coordinated(thread);
        }
    }

    flags = thread_irq_save();
    if (thread->state != PROS_THREAD_RUNNING ||
        thread->wait_generation != generation ||
        registration->generation != generation) {
        thread_irq_restore(flags);
        return -1;
    }
    if (registration->state == PROS_WAIT_REGISTRATION_RETIRED &&
        pros_wait_registration_idle(registration)) {
        thread_irq_restore(flags);
        return thread_wait_registration_complete_coordinated(thread) == 1
                   ? 1 : -1;
    }
    if (registration->state != PROS_WAIT_REGISTRATION_ACTIVE ||
        registration->thread != thread) {
        thread_irq_restore(flags);
        return -1;
    }
    if (pros_wait_coordinator_read(&registration->coordinator, generation,
            &coordinator_state, 0, 0) != 0) {
        thread_irq_restore(flags);
        return -1;
    }
    if (coordinator_state == PROS_WAIT_COORDINATOR_PENDING) {
        thread->state = PROS_THREAD_BLOCKED;
        thread_irq_restore(flags);
        return 0;
    }
    thread_irq_restore(flags);
    if (coordinator_state == PROS_WAIT_COORDINATOR_COMPLETED ||
        coordinator_state == PROS_WAIT_COORDINATOR_RETIRED)
        return thread_wait_registration_complete_coordinated(thread) == 1
                   ? 1 : -1;
    return -1;
}

int thread_wait_registration_complete_coordinated(struct pros_thread *thread)
{

    if (!thread ||
        (thread->state != PROS_THREAD_BLOCKED &&
         thread->state != PROS_THREAD_RUNNING) ||
        !thread_process_runnable(thread) ||
        thread->wait_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_channel || thread->wait_ops)
        return -1;

    struct pros_wait_registration *registration = &thread->wait_registration;
    uint64_t generation = thread->wait_generation;
    uint32_t registration_state = registration->state;
    if (generation == 0u || !registration->coordinator_bound ||
        registration->generation != generation)
        return -1;

    if (registration_state == PROS_WAIT_REGISTRATION_ACTIVE) {
        if (thread_wait_registration_drain_coordinated(thread) != 0)
            return -1;
    } else if (registration_state != PROS_WAIT_REGISTRATION_RETIRED ||
               !pros_wait_registration_idle(registration)) {
        return -1;
    }

    uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
    uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
    uint32_t winner_index = PROS_WAIT_WINNER_NONE;
    if (pros_wait_coordinator_read(&registration->coordinator, generation,
            &coordinator_state, &outcome, &winner_index) != 0 ||
        coordinator_state != PROS_WAIT_COORDINATOR_RETIRED ||
        outcome < PROS_WAIT_OUTCOME_SIGNALED ||
        outcome > PROS_WAIT_OUTCOME_REVOKED ||
        (winner_index != PROS_WAIT_WINNER_NONE &&
         (winner_index >= PROS_WAIT_SET_MAX_OBJECTS ||
          outcome != PROS_WAIT_OUTCOME_SIGNALED)))
        return -1;

    int completion_state = pros_wait_completion_read(
        &thread->wait_completion, 0, 0);
    if (completion_state == 0) {
        if (pros_wait_completion_claim(&thread->wait_completion,
                                       outcome, winner_index) != 1)
            return -1;
    } else if (completion_state != 1) {
        return -1;
    } else {
        uint32_t saved_outcome = PROS_WAIT_OUTCOME_NONE;
        uint32_t saved_winner = PROS_WAIT_WINNER_NONE;
        if (pros_wait_completion_read(&thread->wait_completion,
                &saved_outcome, &saved_winner) != 1 ||
            saved_outcome != outcome || saved_winner != winner_index)
            return -1;
    }

    /* A RUNNING thread won during ARMING; return synchronously. */
    if (thread->state == PROS_THREAD_RUNNING)
        return 1;

    if (thread->blocked_syscall != 0 &&
        (thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
         !thread_interrupt_frame_valid(
             thread->interrupt_frame, PROS_INTERRUPT_FRAME_USER) ||
         thread->interrupt_frame->rip < 2u))
        return -1;

    uint64_t blocked_syscall = thread->blocked_syscall;
    uint64_t original_rax = 0u;
    uint64_t original_rip = 0u;
    if (blocked_syscall != 0u) {
        original_rax = thread->interrupt_frame->rax;
        original_rip = thread->interrupt_frame->rip;
        thread->interrupt_frame->rax = blocked_syscall;
        thread->interrupt_frame->rip = original_rip - 2u;
    }

    thread->state = PROS_THREAD_READY;
    if (thread_enqueue(thread) != 0) {
        thread->state = PROS_THREAD_BLOCKED;
        if (blocked_syscall != 0u) {
            thread->interrupt_frame->rax = original_rax;
            thread->interrupt_frame->rip = original_rip;
        }
        return -1;
    }
    if (blocked_syscall != 0u)
        thread->blocked_syscall = 0u;

    return 0;
}

int thread_wait_registration_detach_link(struct pros_thread *thread,
                                          uint32_t wait_kind, void *wait_owner)
{
    struct pros_wait_owner_release release = {0, 0, PROS_THREAD_WAIT_NONE,
                                                PROS_WAIT_OWNER_RELEASE_EMPTY};
    if (thread_wait_registration_detach_link_deferred(
            thread, wait_kind, wait_owner, &release) != 0)
        return -1;
    if (release.state == PROS_WAIT_OWNER_RELEASE_PENDING)
        return thread_wait_owner_release_dispatch(&release);
    return 0;
}

int thread_wait_registration_unpin(struct pros_thread *thread,
                                   uint32_t wait_kind, void *wait_owner)
{
    return thread_wait_registration_detach_link(thread, wait_kind,
                                                 wait_owner);
}

/*
 * The caller must hold the wait owner's condition/queue lock across the
 * condition check, this registration, and publication in its waiter queue.
 * Do not call validate here: owner callbacks may acquire that same lock.
 */
static int thread_block_with_ops_internal(
    uint32_t wait_kind, void *wait_owner,
    const struct pros_thread_wait_ops *wait_ops,
    struct pros_wait_registration_link **published_link)
{
    if (published_link)
        *published_link = 0;
    if (!current_thread || !wait_owner ||
        (wait_kind != PROS_THREAD_WAIT_IPC &&
         wait_kind != PROS_THREAD_WAIT_EVENT) ||
        !thread_wait_ops_complete(wait_ops) ||
        current_thread->state != PROS_THREAD_RUNNING ||
        current_thread->wait_kind != PROS_THREAD_WAIT_NONE ||
        current_thread->wait_channel || current_thread->wait_ops)
        return -1;

    if (thread_wait_registration_pin(current_thread, wait_kind,
                                     wait_owner) != 0)
        return -1;

    struct pros_wait_registration_link *link = 0;
    if (published_link) {
        /*
         * Resolve the generation-bound link while the thread is still
         * RUNNING. Corruption is quarantined: the caller must preserve the
         * owner reference because the damaged registration may still contain
         * an owner pointer that cannot safely be detached.
         */
        link = pros_wait_registration_find_link(
            &current_thread->wait_registration, wait_kind, wait_owner);
        if (!link || !pros_wait_registration_link_valid(
                link, current_thread,
                current_thread->wait_registration.generation,
                wait_kind, wait_owner))
            return -2;
    }
    if (thread_wait_completion_begin(current_thread) != 0) {
        if (thread_wait_registration_unpin(current_thread, wait_kind,
                                            wait_owner) != 0)
            return published_link ? -2 : -1;
        return -1;
    }

    current_thread->wait_kind = wait_kind;
    current_thread->wait_channel = wait_owner;
    current_thread->wait_ops = wait_ops;
    current_thread->state = PROS_THREAD_BLOCKED;
    if (published_link)
        *published_link = link;
    return 0;
}

int thread_block_with_ops(uint32_t wait_kind, void *wait_owner,
                          const struct pros_thread_wait_ops *wait_ops)
{
    return thread_block_with_ops_internal(wait_kind, wait_owner, wait_ops, 0);
}

int thread_block_with_ops_link(
    uint32_t wait_kind, void *wait_owner,
    const struct pros_thread_wait_ops *wait_ops,
    struct pros_wait_registration_link **published_link)
{
    if (!published_link)
        return -1;
    return thread_block_with_ops_internal(wait_kind, wait_owner, wait_ops,
                                          published_link);
}

/*
 * Attach a trusted owner to a thread that has already entered BLOCKED state.
 * Used by controlled kernel setup/tests; production backends should prefer
 * thread_block_with_ops() so state transition and queue publication share
 * the owner's critical section.
 */
int thread_register_wait(struct pros_thread *thread, uint32_t wait_kind,
                         void *wait_owner,
                         const struct pros_thread_wait_ops *wait_ops)
{
    if (!thread || !wait_owner ||
        (wait_kind != PROS_THREAD_WAIT_IPC &&
         wait_kind != PROS_THREAD_WAIT_EVENT) ||
        !thread_wait_ops_complete(wait_ops) ||
        thread->state != PROS_THREAD_BLOCKED ||
        thread->wait_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_channel || thread->wait_ops)
        return -1;

    if (thread_wait_registration_pin(thread, wait_kind, wait_owner) != 0)
        return -1;
    if (thread_wait_completion_begin(thread) != 0) {
        (void)thread_wait_registration_unpin(thread, wait_kind, wait_owner);
        return -1;
    }

    thread->wait_kind = wait_kind;
    thread->wait_channel = wait_owner;
    thread->wait_ops = wait_ops;
    return 0;
}

int thread_register_wait_link(
    struct pros_thread *thread, uint32_t wait_kind, void *wait_owner,
    const struct pros_thread_wait_ops *wait_ops,
    struct pros_wait_registration_link **published_link)
{
    if (published_link)
        *published_link = 0;
    if (!published_link || !thread || !wait_owner ||
        (wait_kind != PROS_THREAD_WAIT_IPC &&
         wait_kind != PROS_THREAD_WAIT_EVENT) ||
        !thread_wait_ops_complete(wait_ops) ||
        thread->state != PROS_THREAD_BLOCKED ||
        thread->wait_kind != PROS_THREAD_WAIT_NONE ||
        thread->wait_channel || thread->wait_ops)
        return -1;

    if (thread_wait_registration_pin(thread, wait_kind, wait_owner) != 0)
        return -1;

    /*
     * Resolve and validate the generation-bound primary link before publishing
     * wait metadata. A corrupt registration remains quarantined with its owner
     * reference retained; no untracked queue entry is ever published.
     */
    struct pros_wait_registration_link *link =
        pros_wait_registration_find_link(&thread->wait_registration,
                                         wait_kind, wait_owner);
    if (!link || !pros_wait_registration_link_valid(
            link, thread, thread->wait_registration.generation,
            wait_kind, wait_owner))
        return -2;

    if (thread_wait_completion_begin(thread) != 0) {
        if (thread_wait_registration_unpin(thread, wait_kind,
                                           wait_owner) != 0)
            return -2;
        return -1;
    }

    thread->wait_kind = wait_kind;
    thread->wait_channel = wait_owner;
    thread->wait_ops = wait_ops;
    *published_link = link;
    return 0;
}

int thread_block(void *wait_channel) {
    return thread_block_with_ops(PROS_THREAD_WAIT_IPC, wait_channel,
                                 &thread_ipc_wait_ops);
}

int thread_register_ipc_wait(struct pros_thread *thread,
                             struct pros_ipc_channel *channel)
{
    return thread_register_wait(thread, PROS_THREAD_WAIT_IPC, channel,
                                &thread_ipc_wait_ops);
}

int thread_ipc_wait_ops_match(const struct pros_thread *thread)
{
    return thread && thread->wait_ops == &thread_ipc_wait_ops;
}

static int thread_wake_commit(struct pros_thread *thread,
                               uint32_t expected_kind, void *expected_owner,
                               int owner_lock_held, uint32_t outcome,
                               uint32_t winner_index)
{
    if (!thread || thread->state != PROS_THREAD_BLOCKED ||
        !thread_process_runnable(thread) ||
        !thread_wait_legacy_handoff_allowed(thread))
        return -1;

    if (owner_lock_held) {
        /*
         * The trusted backend already holds its queue lock and has proved
         * exact membership. Re-entering its validate callback here would
         * recursively acquire that same lock and deadlock.
         */
        if (!expected_owner || thread->wait_kind != expected_kind ||
            thread->wait_channel != expected_owner || !thread->wait_ops ||
            !thread->wait_ops->validate || !thread->wait_ops->retry ||
            !thread->wait_ops->cancel)
            return -1;
    } else if (!thread_wait_registration_valid(thread)) {
        return -1;
    }

    if (thread->blocked_syscall != 0 &&
        (thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
         !thread_interrupt_frame_valid(
             thread->interrupt_frame, PROS_INTERRUPT_FRAME_USER) ||
         thread->interrupt_frame->rip < 2u))
        return -1;

    /*
     * A registered wait claims its terminal reason exactly once. If scheduler
     * publication failed previously, retain and republish the already-won
     * result; later completion sources cannot replace it.
     */
    if (thread->wait_kind != PROS_THREAD_WAIT_NONE) {
        int completion_state = pros_wait_completion_read(
            &thread->wait_completion, 0, 0);
        if (completion_state == 0) {
            if (pros_wait_completion_claim(&thread->wait_completion,
                                           outcome,
                                           winner_index) != 1)
                return -1;
        } else if (completion_state != 1) {
            return -1;
        }
    }

    /*
     * Publish the completed syscall continuation before exposing this thread
     * on the run queue. Save the old words so a failed enqueue leaves the
     * blocked receiver's frame and wake state unchanged.
     */
    uint64_t blocked_syscall = thread->blocked_syscall;
    uint64_t original_rax = 0;
    uint64_t original_rip = 0;
    if (blocked_syscall != 0) {
        original_rax = thread->interrupt_frame->rax;
        original_rip = thread->interrupt_frame->rip;
        thread->interrupt_frame->rax = blocked_syscall;
        thread->interrupt_frame->rip = original_rip - 2u;
    }

    thread->state = PROS_THREAD_READY;
    if (thread_enqueue(thread) != 0) {
        thread->state = PROS_THREAD_BLOCKED;
        if (blocked_syscall != 0) {
            thread->interrupt_frame->rax = original_rax;
            thread->interrupt_frame->rip = original_rip;
        }
        return -1;
    }
    if (blocked_syscall != 0)
        thread->blocked_syscall = 0;
    thread->wait_kind = PROS_THREAD_WAIT_NONE;
    thread->wait_channel = 0;
    thread->wait_ops = 0;
    return 0;
}

/*
 * Trusted wait backend only. The caller holds the lock that serializes its
 * waiter queue and registration. This makes queue detach plus metadata
 * retirement one owner-serialized operation; the blocked thread remains
 * blocked so a separate scheduler wake can safely resume its continuation.
 */
int thread_retire_wait_from_owner(struct pros_thread *thread,
                                  uint32_t wait_kind, void *owner)
{
    if (!thread || !owner || wait_kind == PROS_THREAD_WAIT_NONE ||
        !thread_wait_legacy_handoff_allowed(thread) ||
        thread->state != PROS_THREAD_BLOCKED ||
        thread->wait_kind != wait_kind || thread->wait_channel != owner ||
        !pros_wait_registration_has_link(&thread->wait_registration, thread,
            thread->wait_generation, wait_kind, owner) ||
        !thread_wait_ops_complete(thread->wait_ops))
        return -1;

    /*
     * A cancellation may detach only if it wins the terminal transition.
     * If SIGNAL/REVOKE/TERMINATE already won but run-queue publication failed,
     * the owner link is the only retry path. Detaching it here would strand
     * the BLOCKED thread forever, so fail closed and preserve queue membership.
     */
    int completion_state = pros_wait_completion_read(
        &thread->wait_completion, 0, 0);
    if (completion_state == 0) {
        int claim = pros_wait_completion_claim(
            &thread->wait_completion, PROS_WAIT_OUTCOME_CANCELLED,
            PROS_WAIT_WINNER_NONE);
        if (claim != 1)
            return -1;
    } else if (completion_state != 1) {
        return -1;
    } else {
        uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
        if (pros_wait_completion_read(&thread->wait_completion,
                                      &outcome, 0) != 1 ||
            outcome != PROS_WAIT_OUTCOME_CANCELLED)
            return -1;
    }

    thread->wait_kind = PROS_THREAD_WAIT_NONE;
    thread->wait_channel = 0;
    thread->wait_ops = 0;
    return 0;
}

int thread_wake(struct pros_thread *thread)
{
    return thread_wake_commit(thread, PROS_THREAD_WAIT_NONE, 0, 0,
                              PROS_WAIT_OUTCOME_SIGNALED,
                              PROS_WAIT_WINNER_NONE);
}

int thread_wake_from_wait_owner_result(struct pros_thread *thread,
                                       uint32_t wait_kind, void *owner,
                                       uint32_t outcome,
                                       uint32_t winner_index)
{
    if (wait_kind == PROS_THREAD_WAIT_NONE || !owner ||
        outcome < PROS_WAIT_OUTCOME_SIGNALED ||
        outcome > PROS_WAIT_OUTCOME_REVOKED ||
        (winner_index != PROS_WAIT_WINNER_NONE &&
         (winner_index >= PROS_WAIT_SET_MAX_OBJECTS ||
          outcome != PROS_WAIT_OUTCOME_SIGNALED)))
        return -1;
    return thread_wake_commit(thread, wait_kind, owner, 1, outcome,
                              winner_index);
}

int thread_wake_from_wait_owner_outcome(struct pros_thread *thread,
                                        uint32_t wait_kind, void *owner,
                                        uint32_t outcome)
{
    return thread_wake_from_wait_owner_result(
        thread, wait_kind, owner, outcome, PROS_WAIT_WINNER_NONE);
}

int thread_wake_from_wait_owner(struct pros_thread *thread,
                                uint32_t wait_kind, void *owner)
{
    return thread_wake_from_wait_owner_outcome(
        thread, wait_kind, owner, PROS_WAIT_OUTCOME_SIGNALED);
}

static void thread_kernel_selftest_entry(void) { }


/*
 * Boot regression for real per-thread TEB mappings. This synthetic process
 * deliberately does not execute an ELF image; it exercises only the explicit
 * Windows-thread attachment path and process-owned page lifetime.
 */
static int thread_windows_teb_selftest(void)
{
    static struct pros_process test_process;
    static struct pros_thread test_threads[2];
    const uint64_t teb_va[2] = {
        0x0000008000004000ULL, 0x000000800000A000ULL
    };
    const uint64_t stack_base[2] = {
        0x0000008000008000ULL, 0x0000008000009000ULL
    };
    const uint64_t stack_limit[2] = {
        0x0000008000007000ULL, 0x0000008000008000ULL
    };
    uint64_t teb_physical[2] = {0u, 0u};
    uint64_t teb_second_physical[2] = {0u, 0u};
    uint64_t peb_physical = 0u;
    uint64_t parameters_physical = 0u;
    uint64_t rollback_guard_physical = 0u;
    uint64_t rollback_unmapped_physical = 0u;
    uint64_t flags = 0u;
    const uint64_t peb_va = 0x0000008000002000ULL;
    const uint64_t parameters_va = 0x0000008000030000ULL;
    static const uint16_t image_path[] = {
        '\\', 't', 'e', 's', 't', '.', 'e', 'x', 'e'
    };
    static const uint16_t command_line[] = {
        '\\', 't', 'e', 's', 't', '.', 'e', 'x', 'e', ' ', '-', 't'
    };
    static const uint16_t environment[] = { 'A', '=', '1', 0u, 0u };
    const struct pros_win_process_parameters_input parameters_input = {
        .current_directory = 0,
        .current_directory_bytes = 0u,
        .dll_path = 0,
        .dll_path_bytes = 0u,
        .image_path = image_path,
        .image_path_bytes = sizeof(image_path),
        .command_line = command_line,
        .command_line_bytes = sizeof(command_line),
        .environment = environment,
        .environment_bytes = sizeof(environment)
    };
    int rc = -1;

    if (test_process.object.refcount != 0u ||
        test_threads[0].registry_next || test_threads[1].registry_next)
        return -1;

    object_init(&test_process.object, PROS_OBJECT_PROCESS);
    test_process.pid = UINT64_MAX - 17u;
    test_process.security_level = PROS_SECURITY_LIMITED;
    test_process.state = PROS_PROCESS_NEW;
    if (address_space_create(&test_process.address_space) != 0)
        goto cleanup_object;

    /*
     * Force the second-page map to collide. The attach transaction must
     * remove its first page, leave the caller's guard mapping untouched,
     * and avoid publishing a process-parameters VA on failure.
     */
    rollback_guard_physical = physical_page_alloc_user();
    if (!rollback_guard_physical ||
        address_space_map_user_page_owned(
            &test_process.address_space,
            parameters_va + PROSENJIT_PAGE_SIZE,
            rollback_guard_physical,
            PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0) {
        if (rollback_guard_physical)
            physical_page_free(rollback_guard_physical);
        rollback_guard_physical = 0u;
        goto cleanup_address_space;
    }
    if (process_attach_windows_parameters(&test_process, parameters_va,
                                           &parameters_input) == 0 ||
        test_process.windows_process_parameters_user_va != 0u ||
        address_space_translate_user(&test_process.address_space,
                                     parameters_va, &parameters_physical,
                                     &flags) == 0 ||
        address_space_translate_user(&test_process.address_space,
            parameters_va + PROSENJIT_PAGE_SIZE,
            &rollback_unmapped_physical, &flags) != 0 ||
        rollback_unmapped_physical != rollback_guard_physical ||
        address_space_unmap_user_page(&test_process.address_space,
            parameters_va + PROSENJIT_PAGE_SIZE,
            &rollback_unmapped_physical) != 0 ||
        rollback_unmapped_physical != rollback_guard_physical)
        goto cleanup_address_space;
    physical_page_free(rollback_guard_physical);
    rollback_guard_physical = 0u;
    rollback_unmapped_physical = 0u;

    if (process_attach_windows_parameters(&test_process, parameters_va,
                                           &parameters_input) != 0 ||
        address_space_translate_user(&test_process.address_space,
                                     parameters_va, &parameters_physical,
                                     &flags) != 0 ||
        (flags & (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
                  PROSENJIT_PAGE_NX)) !=
            (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
             PROSENJIT_PAGE_NX) ||
        pros_win_process_parameters_validate(
            (const struct pros_win64_process_parameters *)(uintptr_t)
                parameters_physical) != 0 ||
        ((const struct pros_win64_process_parameters *)(uintptr_t)
             parameters_physical)->image_path_name.buffer !=
                parameters_va + PROS_WIN_PROCESS_PARAMETERS_PREFIX_SIZE ||
        ((const struct pros_win64_process_parameters *)(uintptr_t)
             parameters_physical)->environment == 0u ||
        process_attach_windows_peb(&test_process, peb_va,
                                   0x0000008000010000ULL,
                                   0u, parameters_va,
                                   0x0000008000040000ULL, 4u) != 0 ||
        address_space_translate_user(&test_process.address_space,
                                     peb_va, &peb_physical, &flags) != 0 ||
        (flags & (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
                  PROSENJIT_PAGE_NX)) !=
            (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
             PROSENJIT_PAGE_NX))
        goto cleanup_address_space;

    if (thread_init(&test_threads[0], &test_process, UINT64_MAX - 18u,
                    0x1000u) != 0)
        goto cleanup_address_space;
    if (thread_init(&test_threads[1], &test_process, UINT64_MAX - 19u,
                    0x1000u) != 0)
        goto cleanup_threads;

    if (thread_attach_windows_teb(&test_threads[0], teb_va[0],
                                  stack_base[0], stack_limit[0]) != 0 ||
        thread_attach_windows_teb(&test_threads[1], teb_va[1],
                                  stack_base[1], stack_limit[1]) != 0)
        goto cleanup_threads;

    if (test_threads[0].teb_user_va != teb_va[0] ||
        test_threads[1].teb_user_va != teb_va[1] ||
        test_threads[0].user_gs_base != teb_va[0] ||
        test_threads[1].user_gs_base != teb_va[1] ||
        address_space_validate_user_range(&test_process.address_space,
            teb_va[0], PROS_WIN_TEB_MAPPING_SIZE, 1) != 0 ||
        address_space_validate_user_range(&test_process.address_space,
            teb_va[1], PROS_WIN_TEB_MAPPING_SIZE, 1) != 0 ||
        address_space_translate_user(&test_process.address_space,
            teb_va[0], &teb_physical[0], &flags) != 0 ||
        (flags & (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
                  PROSENJIT_PAGE_NX)) !=
            (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
             PROSENJIT_PAGE_NX) ||
        address_space_translate_user(&test_process.address_space,
            teb_va[1], &teb_physical[1], &flags) != 0 ||
        (flags & (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
                  PROSENJIT_PAGE_NX)) !=
            (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
             PROSENJIT_PAGE_NX) ||
        address_space_translate_user(&test_process.address_space,
            teb_va[0] + PROS_WIN_TEB_PAGE_SIZE,
            &teb_second_physical[0], &flags) != 0 ||
        address_space_translate_user(&test_process.address_space,
            teb_va[1] + PROS_WIN_TEB_PAGE_SIZE,
            &teb_second_physical[1], &flags) != 0 ||
        teb_second_physical[0] != teb_physical[0] + PROS_WIN_TEB_PAGE_SIZE ||
        teb_second_physical[1] != teb_physical[1] + PROS_WIN_TEB_PAGE_SIZE ||
        teb_physical[0] == teb_physical[1])
        goto cleanup_threads;

    struct pros_win64_teb *first =
        (struct pros_win64_teb *)(uintptr_t)teb_physical[0];
    struct pros_win64_teb *second =
        (struct pros_win64_teb *)(uintptr_t)teb_physical[1];
    first->last_error_value = 0x1357u;
    second->last_error_value = 0x2468u;
    first->tls_slots[63] = 0x1122334455667788ULL;
    if (first->tib.self != teb_va[0] ||
        second->tib.self != teb_va[1] ||
        first->client_id.thread_id != test_threads[0].tid ||
        second->client_id.thread_id != test_threads[1].tid ||
        first->last_error_value != 0x1357u ||
        second->last_error_value != 0x2468u ||
        first->process_environment_block != peb_va ||
        second->process_environment_block != peb_va ||
        first->tls_slots[63] != 0x1122334455667788ULL ||
        second->tls_slots[63] != 0u)
        goto cleanup_threads;

    rc = 0;

cleanup_threads:
    if (thread_terminate_process(&test_process) != 0)
        return -2;
    if (thread_reap_process(&test_process) != 0)
        return -3;
    if (test_threads[0].teb_user_va != 0u ||
        test_threads[1].teb_user_va != 0u)
        rc = -4;
cleanup_address_space:
    if (address_space_destroy(&test_process.address_space) != 0)
        return -5;
    for (uint32_t i = 0u; i < 2u; ++i) {
        if ((teb_physical[i] != 0u &&
             physical_page_is_allocated(teb_physical[i])) ||
            (teb_second_physical[i] != 0u &&
             physical_page_is_allocated(teb_second_physical[i])))
            rc = -6;
    }
    if (peb_physical != 0u && physical_page_is_allocated(peb_physical))
        rc = -6;
cleanup_object:
    if (object_release_owner(&test_process.object) != 0)
        return -7;
    return rc;
}

int thread_kernel_selftest(void) {
    if (pros_wait_worker_gate_selftest() != 0 ||
        pros_wait_deferred_queue_selftest() != 0)
        return -96;
    static struct pros_thread probe;
    static struct pros_interrupt_frame foreign_saved_frame;
    static struct pros_wait_completion completion_probe;
    static struct pros_wait_completion completion_matrix[
        PROS_WAIT_OUTCOME_REVOKED];
    static struct pros_thread dispatch_iret_probe;
    static struct pros_thread dispatch_cooperative_probe;
    probe.interrupt_frame = 0;
    probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    probe.continuation_kind =
        PROS_THREAD_CONTINUATION_FIRST_RUN_COOPERATIVE;
    if (!thread_continuation_matches_dispatch(
            &probe, THREAD_DISPATCH_COOPERATIVE) ||
        !thread_continuation_matches_dispatch(
            &probe, THREAD_DISPATCH_INTERRUPT))
        return -95;

    probe.continuation_kind = PROS_THREAD_CONTINUATION_COOPERATIVE;
    if (!thread_continuation_matches_dispatch(
            &probe, THREAD_DISPATCH_COOPERATIVE) ||
        thread_continuation_matches_dispatch(
            &probe, THREAD_DISPATCH_INTERRUPT))
        return -95;

    probe.user_interrupt_frame_storage =
        (struct pros_interrupt_frame){0};
    probe.user_interrupt_frame_storage.cs = 0x1Bu;
    probe.user_interrupt_frame_storage.user_ss = 0x23u;
    probe.user_interrupt_frame_storage.user_rsp = 0x70000000u;
    probe.user_interrupt_frame_storage.rflags = 0x202u;
    probe.interrupt_frame = &probe.user_interrupt_frame_storage;
    probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    probe.continuation_kind = PROS_THREAD_CONTINUATION_INTERRUPT_FRAME;
    if (thread_continuation_matches_dispatch(
            &probe, THREAD_DISPATCH_COOPERATIVE) ||
        !thread_continuation_matches_dispatch(
            &probe, THREAD_DISPATCH_INTERRUPT))
        return -95;

    /* A selector-valid USER frame outside the thread object is not resumable. */
    foreign_saved_frame = (struct pros_interrupt_frame){0};
    foreign_saved_frame.cs = 0x1Bu;
    foreign_saved_frame.user_ss = 0x23u;
    foreign_saved_frame.user_rsp = 0x70000000u;
    foreign_saved_frame.rflags = 0x202u;
    probe.interrupt_frame = &foreign_saved_frame;
    if (thread_continuation_payload_consistent(&probe))
        return -95;
    probe.interrupt_frame = &probe.user_interrupt_frame_storage;

    probe.interrupt_frame = 0;
    probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    probe.continuation_kind = PROS_THREAD_CONTINUATION_FIRST_RUN_IRET;
    if (thread_continuation_payload_consistent(&probe))
        return -95;
    probe.continuation_kind = PROS_THREAD_CONTINUATION_NONE;

    /* A cooperative dispatch must rotate past an IRET-owned head candidate;
     * the interrupt dispatch must then select that exact IRET candidate. */
    if (runq_head || runq_tail ||
        dispatch_iret_probe.next || dispatch_iret_probe.prev ||
        dispatch_cooperative_probe.next || dispatch_cooperative_probe.prev)
        return -96;
    dispatch_iret_probe.user_interrupt_frame_storage =
        (struct pros_interrupt_frame){0};
    dispatch_iret_probe.user_interrupt_frame_storage.cs = 0x1Bu;
    dispatch_iret_probe.user_interrupt_frame_storage.user_ss = 0x23u;
    dispatch_iret_probe.user_interrupt_frame_storage.user_rsp = 0x70000000u;
    dispatch_iret_probe.user_interrupt_frame_storage.rflags = 0x202u;
    dispatch_iret_probe.owner_kind = PROS_THREAD_OWNER_KERNEL;
    dispatch_iret_probe.process = 0;
    dispatch_iret_probe.state = PROS_THREAD_READY;
    dispatch_iret_probe.interrupt_frame =
        &dispatch_iret_probe.user_interrupt_frame_storage;
    dispatch_iret_probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    dispatch_iret_probe.continuation_kind =
        PROS_THREAD_CONTINUATION_INTERRUPT_FRAME;
    dispatch_cooperative_probe.owner_kind = PROS_THREAD_OWNER_KERNEL;
    dispatch_cooperative_probe.process = 0;
    dispatch_cooperative_probe.state = PROS_THREAD_READY;
    dispatch_cooperative_probe.interrupt_frame = 0;
    dispatch_cooperative_probe.interrupt_frame_kind =
        PROS_INTERRUPT_FRAME_NONE;
    dispatch_cooperative_probe.continuation_kind =
        PROS_THREAD_CONTINUATION_COOPERATIVE;
    if (thread_enqueue(&dispatch_iret_probe) != 0 ||
        thread_enqueue(&dispatch_cooperative_probe) != 0 ||
        thread_dequeue_for_dispatch(THREAD_DISPATCH_COOPERATIVE) !=
            &dispatch_cooperative_probe ||
        runq_head != &dispatch_iret_probe ||
        thread_dequeue_for_dispatch(THREAD_DISPATCH_INTERRUPT) !=
            &dispatch_iret_probe ||
        runq_head || runq_tail)
        return -96;
    dispatch_iret_probe.interrupt_frame = 0;
    dispatch_iret_probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    dispatch_iret_probe.continuation_kind = PROS_THREAD_CONTINUATION_NONE;
    dispatch_iret_probe.state = PROS_THREAD_DEAD;
    dispatch_cooperative_probe.continuation_kind =
        PROS_THREAD_CONTINUATION_NONE;
    dispatch_cooperative_probe.state = PROS_THREAD_DEAD;

    pros_wait_registration_init_empty(&probe.wait_registration);
    if (!thread_wait_legacy_handoff_allowed(&probe))
        return -19;
    probe.wait_registration.coordinator_bound = 1u;
    if (thread_wait_legacy_handoff_allowed(&probe))
        return -19;

    /*
     * Exercise the scheduler entry point, not only its predicate: a
     * coordinator-bound blocked thread must remain blocked and off-runqueue
     * until the coordinated detach-all handoff exists.
     */
    probe.owner_kind = PROS_THREAD_OWNER_KERNEL;
    probe.process = 0;
    probe.state = PROS_THREAD_BLOCKED;
    probe.wait_kind = PROS_THREAD_WAIT_NONE;
    probe.wait_channel = 0;
    probe.wait_ops = 0;
    if (thread_wake(&probe) == 0 ||
        probe.state != PROS_THREAD_BLOCKED || thread_is_queued(&probe))
        return -19;

    probe.state = PROS_THREAD_DEAD;
    probe.owner_kind = PROS_THREAD_OWNER_PROCESS;
    pros_wait_registration_init_empty(&probe.wait_registration);
    uint32_t completion_outcome = PROS_WAIT_OUTCOME_NONE;
    uint32_t completion_winner = PROS_WAIT_WINNER_NONE;

    /*
     * Every terminal reason must be able to win exactly once. Exercise every
     * possible winner and prove all later reasons leave its result untouched.
     */
    if (pros_wait_completion_init(&completion_probe, 1u) != 0 ||
        pros_wait_completion_read(&completion_probe, 0, 0) != 0 ||
        pros_wait_completion_claim(&completion_probe,
                                   PROS_WAIT_OUTCOME_NONE, 0u) != -1 ||
        pros_wait_completion_claim(&completion_probe,
                                   PROS_WAIT_OUTCOME_SIGNALED, 3u) != 1 ||
        pros_wait_completion_claim(&completion_probe,
                                   PROS_WAIT_OUTCOME_TIMED_OUT,
                                   PROS_WAIT_WINNER_NONE) != 0 ||
        pros_wait_completion_claim(&completion_probe,
                                   PROS_WAIT_OUTCOME_CANCELLED,
                                   PROS_WAIT_WINNER_NONE) != 0 ||
        pros_wait_completion_read(&completion_probe, &completion_outcome,
                                  &completion_winner) != 1 ||
        completion_outcome != PROS_WAIT_OUTCOME_SIGNALED ||
        completion_winner != 3u ||
        pros_wait_completion_init(&completion_probe, 0u) == 0)
        return -11;

    for (uint32_t winner = PROS_WAIT_OUTCOME_SIGNALED;
         winner <= PROS_WAIT_OUTCOME_REVOKED; ++winner) {
        uint32_t expected_winner =
            winner == PROS_WAIT_OUTCOME_SIGNALED
                ? winner + 10u : PROS_WAIT_WINNER_NONE;
        if (pros_wait_completion_init(&completion_matrix[winner - 1u],
                                      (uint64_t)winner + 1u) != 0)
            return -1;
        /* Non-signal terminal outcomes must reject object winner metadata. */
        if (winner != PROS_WAIT_OUTCOME_SIGNALED &&
            pros_wait_completion_claim(&completion_matrix[winner - 1u],
                                       winner, winner + 10u) != -1)
            return -1;
        if (pros_wait_completion_claim(&completion_matrix[winner - 1u],
                                       winner, expected_winner) != 1)
            return -1;
        for (uint32_t contender = PROS_WAIT_OUTCOME_SIGNALED;
             contender <= PROS_WAIT_OUTCOME_REVOKED; ++contender) {
            if (contender != winner &&
                pros_wait_completion_claim(
                    &completion_matrix[winner - 1u], contender,
                    contender == PROS_WAIT_OUTCOME_SIGNALED
                        ? contender + 20u : PROS_WAIT_WINNER_NONE) != 0)
                return -1;
        }
        completion_outcome = PROS_WAIT_OUTCOME_NONE;
        completion_winner = PROS_WAIT_WINNER_NONE;
        if (pros_wait_completion_read(&completion_matrix[winner - 1u],
                                      &completion_outcome,
                                      &completion_winner) != 1 ||
            completion_outcome != winner ||
            completion_winner != expected_winner)
            return -12;
    }

    /*
     * Wait-set aggregation contract: ANY publishes the winning object index;
     * ALL completes only after every distinct object reports signal. Timeout
     * and cancellation share the same single-winner completion record.
     */
    static struct pros_wait_set wait_any_probe;
    static struct pros_wait_set wait_all_probe;
    static struct pros_wait_set wait_timeout_probe;
    uint32_t wait_set_outcome = PROS_WAIT_OUTCOME_NONE;
    uint32_t wait_set_winner = PROS_WAIT_WINNER_NONE;
    if (pros_wait_set_init(&wait_any_probe, 101u, 3u,
                           PROS_WAIT_SET_ANY) != 0 ||
        pros_wait_set_signal(&wait_any_probe, 2u) != 1 ||
        pros_wait_set_signal(&wait_any_probe, 0u) != 0 ||
        pros_wait_completion_read(&wait_any_probe.completion,
            &wait_set_outcome, &wait_set_winner) != 1 ||
        wait_set_outcome != PROS_WAIT_OUTCOME_SIGNALED ||
        wait_set_winner != 2u ||
        pros_wait_set_signal(&wait_any_probe, 3u) != -1)
        return -13;

    if (pros_wait_set_init(&wait_all_probe, 102u, 3u,
                           PROS_WAIT_SET_ALL) != 0 ||
        pros_wait_set_signal(&wait_all_probe, 1u) != 0 ||
        pros_wait_set_signal(&wait_all_probe, 1u) != 0 ||
        pros_wait_set_signal(&wait_all_probe, 0u) != 0 ||
        pros_wait_completion_read(&wait_all_probe.completion, 0, 0) != 0 ||
        pros_wait_set_signal(&wait_all_probe, 2u) != 1 ||
        pros_wait_completion_read(&wait_all_probe.completion,
            &wait_set_outcome, &wait_set_winner) != 1 ||
        wait_set_outcome != PROS_WAIT_OUTCOME_SIGNALED ||
        wait_set_winner != PROS_WAIT_WINNER_NONE)
        return -14;

    /*
     * Production coordinator arbitration contract. Exercise mode selection
     * before publication, partial ALL readiness, reset retraction, duplicate
     * notifications, and final all-object completion.
     */
    static struct pros_wait_coordinator wait_any_coordinator_probe;
    static struct pros_wait_coordinator wait_all_coordinator_probe;
    uint32_t wait_coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
    if (pros_wait_coordinator_init(&wait_any_coordinator_probe, 111u, 3u) != 0 ||
        pros_wait_coordinator_set_mode(&wait_any_coordinator_probe, 111u,
            PROS_WAIT_SET_ANY, 3u) != 0 ||
        pros_wait_coordinator_publish_link(&wait_any_coordinator_probe, 111u) != 0 ||
        pros_wait_coordinator_publish_link(&wait_any_coordinator_probe, 111u) != 0 ||
        pros_wait_coordinator_publish_link(&wait_any_coordinator_probe, 111u) != 0 ||
        pros_wait_coordinator_arm(&wait_any_coordinator_probe, 111u) != 0 ||
        pros_wait_coordinator_claim_object(&wait_any_coordinator_probe, 111u, 2u) != 1 ||
        pros_wait_coordinator_read(&wait_any_coordinator_probe, 111u,
            &wait_coordinator_state, &wait_set_outcome, &wait_set_winner) != 0 ||
        wait_coordinator_state != PROS_WAIT_COORDINATOR_COMPLETED ||
        wait_set_outcome != PROS_WAIT_OUTCOME_SIGNALED || wait_set_winner != 2u)
        return -19;

    if (pros_wait_coordinator_init(&wait_all_coordinator_probe, 112u, 3u) != 0 ||
        pros_wait_coordinator_set_mode(&wait_all_coordinator_probe, 112u,
            PROS_WAIT_SET_ALL, 3u) != 0 ||
        pros_wait_coordinator_publish_link(&wait_all_coordinator_probe, 112u) != 0 ||
        pros_wait_coordinator_publish_link(&wait_all_coordinator_probe, 112u) != 0 ||
        pros_wait_coordinator_publish_link(&wait_all_coordinator_probe, 112u) != 0 ||
        pros_wait_coordinator_arm(&wait_all_coordinator_probe, 112u) != 0 ||
        pros_wait_coordinator_claim_object(&wait_all_coordinator_probe, 112u, 0u) != 2 ||
        pros_wait_coordinator_claim_object(&wait_all_coordinator_probe, 112u, 0u) != 0 ||
        pros_wait_coordinator_clear_object(&wait_all_coordinator_probe, 112u, 0u) != 0 ||
        pros_wait_coordinator_claim_object(&wait_all_coordinator_probe, 112u, 1u) != 2 ||
        pros_wait_coordinator_read(&wait_all_coordinator_probe, 112u,
            &wait_coordinator_state, 0, 0) != 0 ||
        wait_coordinator_state != PROS_WAIT_COORDINATOR_PENDING ||
        pros_wait_coordinator_claim_object(&wait_all_coordinator_probe, 112u, 0u) != 2 ||
        pros_wait_coordinator_claim_object(&wait_all_coordinator_probe, 112u, 2u) != 1 ||
        pros_wait_coordinator_read(&wait_all_coordinator_probe, 112u,
            &wait_coordinator_state, &wait_set_outcome, &wait_set_winner) != 0 ||
        wait_coordinator_state != PROS_WAIT_COORDINATOR_COMPLETED ||
        wait_set_outcome != PROS_WAIT_OUTCOME_SIGNALED ||
        wait_set_winner != PROS_WAIT_WINNER_NONE)
        return -20;

    /* Timeout must remain the sole terminal winner after partial WaitAll. */
    static struct pros_wait_coordinator wait_all_timeout_probe;
    if (pros_wait_coordinator_init(&wait_all_timeout_probe, 113u, 2u) != 0 ||
        pros_wait_coordinator_set_mode(&wait_all_timeout_probe, 113u,
            PROS_WAIT_SET_ALL, 2u) != 0 ||
        pros_wait_coordinator_publish_link(&wait_all_timeout_probe, 113u) != 0 ||
        pros_wait_coordinator_publish_link(&wait_all_timeout_probe, 113u) != 0 ||
        pros_wait_coordinator_arm(&wait_all_timeout_probe, 113u) != 0 ||
        pros_wait_coordinator_claim_object(&wait_all_timeout_probe, 113u, 0u) != 2 ||
        pros_wait_coordinator_claim(&wait_all_timeout_probe, 113u,
            PROS_WAIT_OUTCOME_TIMED_OUT, PROS_WAIT_WINNER_NONE) != 1 ||
        pros_wait_coordinator_claim_object(&wait_all_timeout_probe, 113u, 1u) != 0 ||
        pros_wait_coordinator_read(&wait_all_timeout_probe, 113u,
            &wait_coordinator_state, &wait_set_outcome, &wait_set_winner) != 0 ||
        wait_coordinator_state != PROS_WAIT_COORDINATOR_COMPLETED ||
        wait_set_outcome != PROS_WAIT_OUTCOME_TIMED_OUT ||
        wait_set_winner != PROS_WAIT_WINNER_NONE)
        return -21;

    /* Shared registration owns one base reference plus every published link. */
    static struct pros_wait_registration registration_probe;
    static uint32_t registration_owner_tokens[PROS_WAIT_REGISTRATION_MAX_LINKS + 1u];
    pros_wait_registration_init_empty(&registration_probe);
    if (pros_wait_registration_begin(&registration_probe, &probe, 201u) != 0 ||
        registration_probe.references != 1u ||
        pros_wait_registration_attach(&registration_probe, 1u,
                                      &registration_owner_tokens[0]) != 0 ||
        pros_wait_registration_attach(&registration_probe, 1u,
                                      &registration_owner_tokens[0]) == 0)
        return -15;
    for (uint32_t i = 1u; i < PROS_WAIT_REGISTRATION_MAX_LINKS; ++i) {
        if (pros_wait_registration_attach(&registration_probe, 1u,
                                          &registration_owner_tokens[i]) != 0)
            return -1;
    }
    struct pros_wait_registration_link *registration_link =
        pros_wait_registration_find_link(&registration_probe, 1u,
                                         &registration_owner_tokens[0]);
    if (registration_probe.link_count != PROS_WAIT_REGISTRATION_MAX_LINKS ||
        registration_probe.references != PROS_WAIT_REGISTRATION_MAX_LINKS + 1u ||
        !registration_link ||
        !pros_wait_registration_link_valid(registration_link, &probe, 201u,
            1u, &registration_owner_tokens[0]) ||
        pros_wait_registration_link_valid(registration_link, &probe, 202u,
            1u, &registration_owner_tokens[0]) ||
        pros_wait_registration_attach(&registration_probe, 1u,
            &registration_owner_tokens[PROS_WAIT_REGISTRATION_MAX_LINKS]) == 0 ||
        pros_wait_registration_detach(&registration_probe, 2u,
                                      &registration_owner_tokens[0]) == 0)
        return -1;
    for (uint32_t i = PROS_WAIT_REGISTRATION_MAX_LINKS; i != 0u; --i) {
        if (pros_wait_registration_detach(&registration_probe, 1u,
                                          &registration_owner_tokens[i - 1u]) != 0)
            return -1;
    }
    if (registration_probe.link_count != 0u || registration_probe.references != 1u ||
        pros_wait_registration_retire(&registration_probe) != 0 ||
        !pros_wait_registration_idle(&registration_probe) ||
        pros_wait_registration_attach(&registration_probe, 1u,
                                     &registration_owner_tokens[0]) == 0 ||
        pros_wait_registration_reset(&registration_probe) != 0 ||
        !pros_wait_registration_idle(&registration_probe))
        return -16;

    /*
     * Registration/coordinator binding is generation-exact. Publication
     * cannot arm early, stale generations cannot mutate the coordinator, and
     * registration retirement is blocked until the coordinator is retired.
     */
    struct pros_wait_coordinator *bound_coordinator = 0;
    uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
    uint32_t coordinator_outcome = PROS_WAIT_OUTCOME_NONE;
    uint32_t coordinator_winner = PROS_WAIT_WINNER_NONE;
    if (pros_wait_registration_begin_coordinated(
            &registration_probe, &probe, 301u, 2u) != 0 ||
        !registration_probe.coordinator_bound ||
        !(bound_coordinator = pros_wait_registration_coordinator(
              &registration_probe, 301u)) ||
        bound_coordinator->generation != registration_probe.generation ||
        pros_wait_registration_coordinator(&registration_probe, 302u) != 0 ||
        pros_wait_coordinator_publish_link(bound_coordinator, 302u) == 0 ||
        pros_wait_coordinator_arm(bound_coordinator, 301u) == 0 ||
        pros_wait_coordinator_publish_link(bound_coordinator, 301u) != 0 ||
        pros_wait_coordinator_publish_link(bound_coordinator, 301u) != 0 ||
        pros_wait_coordinator_arm(bound_coordinator, 301u) != 0 ||
        pros_wait_registration_abort(&registration_probe) == 0 ||
        pros_wait_registration_retire(&registration_probe) == 0 ||
        pros_wait_registration_idle(&registration_probe) ||
        pros_wait_coordinator_claim(bound_coordinator, 301u,
            PROS_WAIT_OUTCOME_SIGNALED, 1u) != 1 ||
        pros_wait_coordinator_claim(bound_coordinator, 301u,
            PROS_WAIT_OUTCOME_REVOKED, PROS_WAIT_WINNER_NONE) != 0 ||
        pros_wait_coordinator_read(bound_coordinator, 301u,
            &coordinator_state, &coordinator_outcome,
            &coordinator_winner) != 0 ||
        coordinator_state != PROS_WAIT_COORDINATOR_COMPLETED ||
        coordinator_outcome != PROS_WAIT_OUTCOME_SIGNALED ||
        coordinator_winner != 1u ||
        pros_wait_coordinator_begin_drain(bound_coordinator, 301u) != 0 ||
        pros_wait_coordinator_detach_link(bound_coordinator, 301u) != 0 ||
        pros_wait_coordinator_detach_link(bound_coordinator, 301u) != 0 ||
        pros_wait_coordinator_retire(bound_coordinator, 301u) != 0 ||
        pros_wait_registration_retire(&registration_probe) != 0 ||
        !pros_wait_registration_idle(&registration_probe))
        return -18;

    /* Reuse must discard the old coordinator before assigning a new generation. */
    if (pros_wait_registration_begin(&registration_probe, &probe, 302u) != 0 ||
        registration_probe.coordinator_bound ||
        !pros_wait_coordinator_is_empty(&registration_probe.coordinator) ||
        pros_wait_registration_coordinator(&registration_probe, 302u) != 0 ||
        pros_wait_registration_retire(&registration_probe) != 0)
        return -18;

    if (pros_wait_set_init(&wait_timeout_probe, 103u, 64u,
                           PROS_WAIT_SET_ALL) != 0 ||
        pros_wait_set_signal(&wait_timeout_probe, 63u) != 0 ||
        pros_wait_set_finish(&wait_timeout_probe,
                             PROS_WAIT_OUTCOME_TIMED_OUT) != 1 ||
        pros_wait_set_signal(&wait_timeout_probe, 0u) != 0 ||
        pros_wait_completion_read(&wait_timeout_probe.completion,
            &wait_set_outcome, &wait_set_winner) != 1 ||
        wait_set_outcome != PROS_WAIT_OUTCOME_TIMED_OUT ||
        wait_set_winner != PROS_WAIT_WINNER_NONE ||
        pros_wait_set_init(&wait_timeout_probe, 104u, 65u,
                           PROS_WAIT_SET_ANY) == 0 ||
        pros_wait_set_init(&wait_timeout_probe, 105u, 1u, 0u) == 0)
        return -17;


    /*
     * A coordinated registration must never accept a legacy untyped link.
     * This guards the public attach_link() compatibility API from silently
     * creating an owner link that has no per-link dispatch operations.
     */
    probe.state = PROS_THREAD_RUNNING;
    if (thread_wait_registration_begin_coordinated_mode(
            &probe, 1u, PROS_WAIT_SET_ALL, 1u) != 0 ||
        probe.wait_registration.coordinator.wait_mode != PROS_WAIT_SET_ALL ||
        probe.wait_registration.coordinator.wait_object_count != 1u)
        return -19;
    if (thread_wait_registration_attach_link(
            &probe, PROS_THREAD_WAIT_EVENT,
            &registration_owner_tokens[0]) == 0)
        return -20;
    if (thread_wait_registration_abort_coordinated(&probe) != 0)
        return -21;
    probe.state = PROS_THREAD_NEW;

    if (probe.registry_next || probe.kernel_stack_base) return -1;
    if (thread_init_kernel(&probe, UINT64_MAX,
                           (uint64_t)(uintptr_t)thread_kernel_selftest_entry) != 0)
        return -2;
    if (probe.process || probe.owner_kind != PROS_THREAD_OWNER_KERNEL ||
        probe.state != PROS_THREAD_NEW ||
        !thread_kernel_stack_valid(&probe))
        return -3;

    /*
     * Long-mode KERNEL and USER IRET frames both contain all 20 qwords,
     * including SS:RSP. Both must fit wholly inside the owned stack.
     */
    {
        uint64_t base = (uint64_t)(uintptr_t)probe.kernel_stack_base;
        uint64_t top = base + probe.kernel_stack_size;
        struct pros_interrupt_frame *kernel_top_frame =
            (struct pros_interrupt_frame *)(uintptr_t)(
                top - sizeof(struct pros_interrupt_frame));
        struct pros_interrupt_frame *user_top_frame =
            (struct pros_interrupt_frame *)(uintptr_t)(
                top - sizeof(struct pros_interrupt_frame));
        struct pros_interrupt_frame *outside_frame =
            (struct pros_interrupt_frame *)(uintptr_t)(base - sizeof(uint64_t));
        struct pros_interrupt_frame *crossing_frame =
            (struct pros_interrupt_frame *)(uintptr_t)(
                top - sizeof(struct pros_interrupt_frame) + sizeof(uint64_t));

        if (!thread_interrupt_frame_owned_by_thread(
                &probe, kernel_top_frame, PROS_INTERRUPT_FRAME_KERNEL) ||
            !thread_interrupt_frame_owned_by_thread(
                &probe, user_top_frame, PROS_INTERRUPT_FRAME_USER) ||
            thread_interrupt_frame_owned_by_thread(
                &probe, outside_frame, PROS_INTERRUPT_FRAME_KERNEL) ||
            thread_interrupt_frame_owned_by_thread(
                &probe, crossing_frame, PROS_INTERRUPT_FRAME_KERNEL) ||
            !thread_saved_interrupt_frame_owned_by_thread(
                &probe, kernel_top_frame, PROS_INTERRUPT_FRAME_KERNEL) ||
            thread_saved_interrupt_frame_owned_by_thread(
                &probe, user_top_frame, PROS_INTERRUPT_FRAME_USER) ||
            !thread_saved_interrupt_frame_owned_by_thread(
                &probe, &probe.user_interrupt_frame_storage,
                PROS_INTERRUPT_FRAME_USER) ||
            thread_saved_interrupt_frame_owned_by_thread(
                &probe, outside_frame, PROS_INTERRUPT_FRAME_KERNEL))
            return -19;
    }

    /*
     * coordinated scheduler retry regression: a terminal coordinator result
     * must reach the normal frame-capture path, drain every owner, and publish
     * READY exactly once. A failed first enqueue must leave the immutable
     * result retryable without corrupting the saved USER syscall frame.
     */
    {
        struct pros_wait_owner_release retry_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        struct pros_wait_registration_link *retry_link = 0;
        uint32_t retry_owner = 0xF1u;
        uint64_t stack_top =
            (uint64_t)(uintptr_t)probe.kernel_stack_base +
            probe.kernel_stack_size;
        struct pros_interrupt_frame *retry_frame =
            (struct pros_interrupt_frame *)(uintptr_t)(
                stack_top - sizeof(struct pros_interrupt_frame));

        probe.owner_kind = PROS_THREAD_OWNER_KERNEL;
        probe.process = 0;
        probe.state = PROS_THREAD_RUNNING;
        probe.wait_kind = PROS_THREAD_WAIT_NONE;
        probe.wait_channel = 0;
        probe.wait_ops = 0;
        probe.wait_registration_pins = 0u;
        probe.wait_pin_kind = PROS_THREAD_WAIT_NONE;
        probe.wait_pin_owner = 0;
        probe.blocked_syscall = 0x55u;
        probe.next = 0;
        probe.prev = 0;
        thread_wait_owner_test_lock_depth = 0u;
        thread_wait_owner_test_max_lock_depth = 0u;
        thread_wait_owner_test_detach_calls = 0u;
        /* This case isolates READY enqueue retry; owner detach must succeed. */
        thread_wait_owner_test_fail_detach = 0u;
        thread_wait_owner_test_release_calls = 0u;
        thread_wait_owner_test_release_state_ok = 1u;
        thread_wait_owner_test_release_registration =
            &probe.wait_registration;
        thread_wait_owner_test_release_expected_state =
            PROS_WAIT_REGISTRATION_RETIRED;
        thread_wait_owner_test_release_expected_links = 0u;
        thread_wait_owner_test_recheck_ready = 0u;

        *retry_frame = (struct pros_interrupt_frame){0};
        retry_frame->rip = 0x1002u;
        retry_frame->cs = 0x1Bu;
        retry_frame->rflags = 0x202u;
        retry_frame->user_rsp = 0x70000000u;
        retry_frame->user_ss = 0x23u;

        if (thread_wait_registration_begin_coordinated(&probe, 1u) != 0 ||
            thread_wait_registration_publish_link_with_ops(
                &probe, PROS_THREAD_WAIT_EVENT, &retry_owner,
                &thread_wait_primary_test_ops, &retry_release) != 0 ||
            thread_wait_registration_arm_and_block_coordinated(&probe) != 0 ||
            probe.state != PROS_THREAD_BLOCKED)
            return -97;

        retry_link = pros_wait_registration_find_link(
            &probe.wait_registration, PROS_THREAD_WAIT_EVENT, &retry_owner);
        if (!retry_link ||
            pros_wait_registration_claim_link(
                retry_link, PROS_WAIT_OUTCOME_SIGNALED) != 1)
            return -98;

        /*
         * Inject a transient enqueue failure at the actual READY publication
         * boundary. This must leave the retired coordinator result and the
         * original USER syscall frame available for a later scheduler retry.
         */
        thread_test_enqueue_watch = &probe;
        thread_test_enqueue_success_count = 0u;
        thread_test_fail_enqueue_once();
        if (thread_scheduler_selftest_capture_wait_frame(
                &probe, retry_frame, PROS_INTERRUPT_FRAME_USER) != 0)
            return -99;
        if (probe.state != PROS_THREAD_BLOCKED ||
            probe.next || probe.prev ||
            thread_test_enqueue_success_count != 0u)
            return -102;
        if (thread_is_queued(&probe))
            return -103;
        if (!pros_wait_registration_idle(&probe.wait_registration))
            return -104;
        if (!thread_wait_owner_test_release_state_ok ||
            thread_wait_owner_test_release_calls != 1u)
            return -105;
        if (pros_wait_completion_read(&probe.wait_completion,
                &completion_outcome, &completion_winner) != 1 ||
            completion_outcome != PROS_WAIT_OUTCOME_SIGNALED ||
            completion_winner != 0u)
            return -106;
        if (probe.user_interrupt_frame_storage.rax != 0u ||
            probe.user_interrupt_frame_storage.rip != 0x1002u ||
            probe.blocked_syscall != 0x55u)
            return -107;

        if (thread_scheduler_selftest_capture_wait_frame(
                &probe, retry_frame, PROS_INTERRUPT_FRAME_USER) != 0)
            return -108;
        if (probe.state != PROS_THREAD_READY ||
            thread_test_enqueue_success_count != 1u)
            return -120;
        if (!thread_is_queued(&probe))
            return -110;
        if (!pros_wait_registration_idle(&probe.wait_registration) ||
            !thread_wait_owner_test_release_state_ok ||
            thread_wait_owner_test_release_calls != 1u)
            return -115;
        if (probe.user_interrupt_frame_storage.rax != 0x55u)
            return -111;
        if (probe.user_interrupt_frame_storage.rip != 0x1000u)
            return -112;
        if (probe.blocked_syscall != 0u)
            return -113;

        /* A further frame capture must not enqueue the READY thread again. */
        if (thread_scheduler_selftest_capture_wait_frame(
                &probe, retry_frame, PROS_INTERRUPT_FRAME_USER) != 0 ||
            !thread_is_queued(&probe) ||
            thread_remove_queued(&probe) != 0 ||
            thread_is_queued(&probe) ||
            probe.state != PROS_THREAD_READY ||
            thread_test_enqueue_success_count != 1u)
            return -101;

        thread_test_enqueue_watch = 0;
        thread_test_enqueue_success_count = 0u;
        thread_wait_owner_test_release_registration = 0;
        /*
         * The coordinated retry test leaves a valid RETIRED generation.
         * Subsequent legacy-wake tests must start with an empty registration;
         * otherwise the legacy handoff guard correctly rejects the wake.
         */
        if (!pros_wait_registration_idle(&probe.wait_registration))
            return -114;
        pros_wait_registration_init_empty(&probe.wait_registration);
        probe.state = PROS_THREAD_NEW;
        probe.interrupt_frame = 0;
        probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
        probe.continuation_kind =
            PROS_THREAD_CONTINUATION_FIRST_RUN_COOPERATIVE;
        probe.blocked_syscall = 0u;
    }

    /*
     * Generic teardown/scheduler validation must not dispatch a complete but
     * foreign callback table merely because its wait_kind looks plausible.
     */
    probe.wait_kind = PROS_THREAD_WAIT_IPC;
    probe.wait_channel = &probe;
    probe.wait_ops = &thread_wait_selftest_ops;
    if (thread_wait_registration_valid(&probe))
        return -4;
    probe.wait_kind = PROS_THREAD_WAIT_EVENT;
    if (thread_wait_registration_valid(&probe))
        return -50;
    probe.wait_kind = PROS_THREAD_WAIT_NONE;
    probe.wait_channel = 0;
    probe.wait_ops = 0;

    /*
     * Regression: two registry records must never validate the same kernel
     * stack allocation. A rejected process reap must leave both records and
     * the original stack allocation untouched.
     */
    static struct pros_thread alias_probe;
    if (alias_probe.registry_next || alias_probe.kernel_stack_base ||
        thread_init_kernel(&alias_probe, UINT64_MAX - 2u,
                           (uint64_t)(uintptr_t)thread_kernel_selftest_entry) != 0)
        return -3;
    void *alias_stack_base = alias_probe.kernel_stack_base;
    uint64_t alias_stack_size = alias_probe.kernel_stack_size;
    uint64_t alias_stack_pages[4];
    for (uint32_t i = 0; i < 4u; ++i)
        alias_stack_pages[i] = alias_probe.kernel_stack_pages[i];
    uint32_t alias_stack_slot = alias_probe.kernel_stack_slot;

    alias_probe.kernel_stack_base = probe.kernel_stack_base;
    alias_probe.kernel_stack_size = probe.kernel_stack_size;
    alias_probe.kernel_stack_slot = probe.kernel_stack_slot;
    for (uint32_t i = 0; i < 4u; ++i)
        alias_probe.kernel_stack_pages[i] = probe.kernel_stack_pages[i];
    probe.process = (struct pros_process *)(uintptr_t)1u;
    alias_probe.process = probe.process;
    probe.state = PROS_THREAD_DEAD;
    probe.continuation_kind = PROS_THREAD_CONTINUATION_NONE;
    alias_probe.state = PROS_THREAD_DEAD;
    alias_probe.continuation_kind = PROS_THREAD_CONTINUATION_NONE;
    struct pros_thread *probe_registry_next = probe.registry_next;
    struct pros_thread *alias_registry_next = alias_probe.registry_next;
    if (thread_kernel_stack_valid(&probe) ||
        thread_kernel_stack_valid(&alias_probe) ||
        thread_process_reapable(probe.process) ||
        thread_reap_process(probe.process) != -1 ||
        probe.registry_next != probe_registry_next ||
        alias_probe.registry_next != alias_registry_next ||
        probe.kernel_stack_base == 0 || alias_probe.kernel_stack_base == 0) {
        probe.process = 0;
        alias_probe.process = 0;
        return -3;
    }

    probe.process = 0;
    alias_probe.process = 0;
    probe.state = PROS_THREAD_NEW;
    alias_probe.kernel_stack_base = alias_stack_base;
    alias_probe.kernel_stack_size = alias_stack_size;
    alias_probe.kernel_stack_slot = alias_stack_slot;
    for (uint32_t i = 0; i < 4u; ++i)
        alias_probe.kernel_stack_pages[i] = alias_stack_pages[i];
    alias_probe.state = PROS_THREAD_DEAD;
    alias_probe.continuation_kind = PROS_THREAD_CONTINUATION_NONE;
    if (!thread_kernel_stack_valid(&probe) ||
        !thread_kernel_stack_valid(&alias_probe) ||
        thread_wait_deferred_retain(&alias_probe) != 0 ||
        alias_probe.waitable_object.refcount != 2u ||
        thread_reap_kernel(&alias_probe) == 0 ||
        !alias_probe.kernel_stack_base || !alias_probe.registry_next)
        return -3;
    thread_wait_deferred_release(&alias_probe);
    if (alias_probe.waitable_object.refcount != 1u ||
        thread_reap_kernel(&alias_probe) != 0 ||
        alias_probe.kernel_stack_base || alias_probe.registry_next)
        return -3;

    /* Reject owner/process mismatches before they can enter the run queue. */
    struct pros_process *saved_process = process_current();
    if (!saved_process) return -4;
    probe.process = saved_process;
    if (thread_process_runnable(&probe)) return -4;
    probe.process = 0;
    probe.owner_kind = UINT32_MAX;
    if (thread_process_runnable(&probe)) return -4;
    probe.owner_kind = PROS_THREAD_OWNER_KERNEL;
    if (thread_init(&probe, 0, UINT64_MAX - 1u,
                    (uint64_t)(uintptr_t)thread_kernel_selftest_entry) == 0)
        return -4;
    if (thread_set_state(&probe, PROS_THREAD_READY) != 0 ||
        !thread_process_runnable(&probe) ||
        thread_enqueue(&probe) != 0 ||
        !thread_is_queued(&probe) ||
        thread_remove_queued(&probe) != 0 ||
        thread_state(&probe) != PROS_THREAD_READY)
        return -4;

    /* Both scheduler rollback paths must preserve a blocked kernel owner. */
    probe.state = PROS_THREAD_BLOCKED;
    if (thread_ineligible_state(&probe) != PROS_THREAD_BLOCKED ||
        thread_can_resume_interrupted(&probe))
        return -51;
    probe.state = PROS_THREAD_RUNNING;
    if (!thread_can_resume_interrupted(&probe))
        return -52;
    if (thread_interrupt_should_park_without_successor(&probe) ||
        thread_interrupt_should_park_after_switch_failure(&probe))
        return -53;
    probe.state = PROS_THREAD_BLOCKED;
    if (!thread_interrupt_should_park_without_successor(&probe) ||
        !thread_interrupt_should_park_after_switch_failure(&probe))
        return -54;
    probe.state = PROS_THREAD_RUNNING;
    probe.owner_kind = UINT32_MAX;
    if (!thread_interrupt_should_park_without_successor(&probe) ||
        !thread_interrupt_should_park_after_switch_failure(&probe))
        return -55;
    probe.state = PROS_THREAD_BLOCKED;
    probe.owner_kind = UINT32_MAX;
    if (thread_ineligible_state(&probe) != PROS_THREAD_DEAD)
        return -56;
    probe.owner_kind = PROS_THREAD_OWNER_KERNEL;

    /* A blocked kernel worker must remain eligible for a later wake. */
    probe.state = PROS_THREAD_BLOCKED;
    if (thread_wake(&probe) != 0 ||
        probe.state != PROS_THREAD_READY ||
        !thread_is_queued(&probe) ||
        thread_remove_queued(&probe) != 0)
        return -57;

    /* Multiple registration links must detach independently in either order. */
    probe.state = PROS_THREAD_BLOCKED;
    thread_wait_owner_test_retain_calls = 0u;
    thread_wait_owner_test_release_calls = 0u;
    thread_wait_owner_test_fail_retain = 0u;
    thread_wait_owner_test_fail_release = 0u;
    thread_wait_owner_test_release_registration = 0;
    thread_wait_owner_test_release_state_ok = 1u;
    if (thread_register_wait(&probe, PROS_THREAD_WAIT_NONE, &probe,
                             &thread_wait_selftest_ops) == 0 ||
        thread_register_wait(&probe, PROS_THREAD_WAIT_EVENT, &probe,
                             &thread_wait_selftest_ops) != 0 ||
        probe.wait_registration_pins != 1u ||
        thread_wait_registration_attach_link(&probe, 3u,
                                             &completion_probe) != 0)
        return -58;

    /* A failed retain must not publish a registration link or pin. */
    thread_wait_owner_test_fail_retain = 1u;
    if (thread_wait_owner_test_attach_with_lock(
            &probe, 4u, &completion_matrix[0],
            &thread_wait_owner_test_ops) == 0 ||
        thread_wait_owner_test_retain_calls != 1u ||
        thread_wait_owner_test_release_calls != 0u ||
        probe.wait_registration_pins != 2u ||
        probe.wait_registration.link_count != 2u)
        return -59;

    if (thread_wait_owner_test_attach_with_lock(
            &probe, 4u, &completion_matrix[0],
            &thread_wait_owner_test_ops) != 0 ||
        thread_wait_owner_test_retain_calls != 2u ||
        probe.wait_registration_pins != 3u ||
        probe.wait_registration.links[2].ops !=
            &thread_wait_owner_test_ops ||
        !pros_wait_owner_ops_valid(probe.wait_registration.links[2].ops,
                                   4u))
        return -60;

    /*
     * Every *_locked owner callback is invoked under its declared owner lock.
     * The previous direct-call fixture bypassed that contract and made the
     * detach assertion fail during the QEMU scheduler self-test.
     */
    uint64_t owner_test_lock_token = 0u;
    if (thread_wait_owner_test_ops.lock_owner(
            &completion_matrix[0], &owner_test_lock_token) != 0)
        return -60;
    int owner_callbacks_rc =
        thread_wait_owner_test_ops.publish_locked(
            &probe.wait_registration.links[2]);
    if (owner_callbacks_rc == 0)
        owner_callbacks_rc = thread_wait_owner_test_ops.validate_locked(
            &probe.wait_registration.links[2]);
    if (owner_callbacks_rc == 0)
        owner_callbacks_rc = thread_wait_owner_test_ops.retry(
            &probe.wait_registration.links[2]);
    if (owner_callbacks_rc == 0)
        owner_callbacks_rc = thread_wait_owner_test_ops.preflight_cancel(
            &probe.wait_registration.links[2]);
    if (owner_callbacks_rc == 0)
        owner_callbacks_rc = thread_wait_owner_test_ops.detach_locked(
            &probe.wait_registration.links[2]);
    if (owner_callbacks_rc == 0)
        owner_callbacks_rc = thread_wait_owner_test_ops.cancel_locked(
            &probe.wait_registration.links[2]);
    thread_wait_owner_test_ops.unlock_owner(
        &completion_matrix[0], owner_test_lock_token);
    if (owner_callbacks_rc != 0 ||
        thread_wait_owner_test_lock_depth != 0u)
        return -60;
    /*
     * Transactional publication: success publishes one owner link; a failed
     * all-or-nothing publish rolls metadata back and returns a deferred
     * release token without invoking release_owner under the owner lock.
     */
    struct pros_wait_owner_release publish_release = {
        0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
    };
    thread_wait_owner_test_publish_calls = 0u;
    if (thread_wait_registration_publish_link_with_ops(
            &probe, 4u, &completion_matrix[1],
            &thread_wait_owner_test_ops, &publish_release) != 0 ||
        publish_release.state != PROS_WAIT_OWNER_RELEASE_EMPTY ||
        thread_wait_owner_test_publish_calls != 1u ||
        !pros_wait_registration_find_link(&probe.wait_registration, 4u,
                                          &completion_matrix[1]))
        return -61;
    if (thread_wait_registration_detach_link_deferred(
            &probe, 4u, &completion_matrix[1], &publish_release) != 0 ||
        publish_release.state != PROS_WAIT_OWNER_RELEASE_PENDING ||
        thread_wait_owner_test_release_calls != 0u ||
        thread_wait_owner_release_dispatch(&publish_release) != 0 ||
        publish_release.state != PROS_WAIT_OWNER_RELEASE_CONSUMED ||
        thread_wait_owner_test_release_calls != 1u)
        return -62;

    thread_wait_owner_test_fail_publish = 1u;
    if (thread_wait_registration_publish_link_with_ops(
            &probe, 4u, &completion_matrix[2],
            &thread_wait_owner_test_ops, &publish_release) == 0 ||
        publish_release.state != PROS_WAIT_OWNER_RELEASE_PENDING ||
        pros_wait_registration_find_link(&probe.wait_registration, 4u,
                                         &completion_matrix[2]) ||
        thread_wait_owner_test_release_calls != 1u ||
        thread_wait_owner_release_dispatch(&publish_release) != 0 ||
        publish_release.state != PROS_WAIT_OWNER_RELEASE_CONSUMED ||
        thread_wait_owner_test_release_calls != 2u ||
        probe.wait_registration_pins != 3u ||
        probe.wait_registration.link_count != 3u)
        return -63;

    /* Isolate the following attach-failure counters from publication tests. */
    thread_wait_owner_test_retain_calls = 0u;
    thread_wait_owner_test_release_calls = 0u;
    thread_wait_owner_test_release_registration = &probe.wait_registration;
    thread_wait_owner_test_release_expected_state =
        PROS_WAIT_REGISTRATION_ACTIVE;
    thread_wait_owner_test_release_expected_links = 3u;
    if (thread_wait_owner_test_attach_with_lock(
            &probe, 4u, &completion_matrix[0],
            &thread_wait_owner_test_ops) == 0 ||
        thread_wait_owner_test_retain_calls != 1u ||
        thread_wait_owner_test_release_calls != 1u ||
        !thread_wait_owner_test_release_state_ok ||
        probe.wait_registration_pins != 3u ||
        thread_wake_from_wait_owner(&probe, PROS_THREAD_WAIT_EVENT,
                                    &probe) != 0 ||
        thread_wait_registration_attach_link(&probe, 5u,
                                             &completion_probe) == 0 ||
        probe.wait_kind != PROS_THREAD_WAIT_NONE ||
        probe.wait_channel || probe.wait_ops ||
        thread_wait_registration_detach_link(&probe, 3u,
                                             &completion_probe) != 0 ||
        probe.wait_registration_pins != 2u ||
        thread_wait_registration_unpin(&probe, PROS_THREAD_WAIT_EVENT,
                                       &probe) != 0 ||
        probe.wait_registration_pins != 1u ||
        pros_wait_registration_idle(&probe.wait_registration))
        return -64;
    thread_wait_owner_test_release_expected_state =
        PROS_WAIT_REGISTRATION_RETIRED;
    thread_wait_owner_test_release_expected_links = 0u;
    struct pros_wait_owner_release deferred_release = {
        0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
    };
    thread_wait_owner_test_release_expected_state =
        PROS_WAIT_REGISTRATION_RETIRED;
    thread_wait_owner_test_release_expected_links = 0u;
    thread_wait_owner_test_fail_release = 1u;
    uint32_t release_calls_before_deferred = thread_wait_owner_test_release_calls;
    if (thread_wait_registration_detach_link_deferred(
            &probe, 4u, &completion_matrix[0], &deferred_release) != 0 ||
        deferred_release.state != PROS_WAIT_OWNER_RELEASE_PENDING ||
        deferred_release.ops != &thread_wait_owner_test_ops ||
        deferred_release.owner != &completion_matrix[0] ||
        thread_wait_owner_test_release_calls != release_calls_before_deferred ||
        probe.wait_registration.links[2].ops != 0 ||
        probe.wait_registration_pins != 0u ||
        !pros_wait_registration_idle(&probe.wait_registration) ||
        probe.state != PROS_THREAD_READY ||
        thread_remove_queued(&probe) != 0 ||
        thread_wait_owner_release_dispatch(&deferred_release) == 0 ||
        deferred_release.state != PROS_WAIT_OWNER_RELEASE_CONSUMED ||
        deferred_release.ops || deferred_release.owner ||
        thread_wait_owner_test_release_calls != release_calls_before_deferred + 1u ||
        thread_wait_owner_release_dispatch(&deferred_release) == 0 ||
        thread_wait_owner_test_release_calls != release_calls_before_deferred + 1u)
        return -65;
    /* The test registration is stack-owned; never retain a stale pointer. */
    thread_wait_owner_test_release_registration = 0;

    /*
     * The scheduler-owned begin/abort API must create a generation-bound
     * ARMING registration without prematurely blocking or publishing an
     * owner tuple, and must permit reuse after a zero-link rollback.
     */
    {
        uint64_t prior_generation = probe.wait_generation;
        uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
        probe.state = PROS_THREAD_RUNNING;
        probe.wait_kind = PROS_THREAD_WAIT_NONE;
        probe.wait_channel = 0;
        probe.wait_ops = 0;
        probe.wait_registration_pins = 0u;
        probe.wait_pin_kind = PROS_THREAD_WAIT_NONE;
        probe.wait_pin_owner = 0;
        if (!pros_wait_registration_idle(&probe.wait_registration) ||
            thread_wait_registration_begin_coordinated(&probe, 0u) == 0 ||
            probe.wait_generation != prior_generation ||
            thread_wait_registration_begin_coordinated(&probe, 2u) != 0 ||
            probe.wait_generation != prior_generation + 1u ||
            probe.state != PROS_THREAD_RUNNING ||
            probe.wait_kind != PROS_THREAD_WAIT_NONE ||
            probe.wait_channel || probe.wait_ops ||
            probe.wait_registration_pins != 0u ||
            probe.wait_pin_kind != PROS_THREAD_WAIT_NONE ||
            probe.wait_pin_owner ||
            probe.wait_registration.link_count != 0u ||
            probe.wait_registration.references != 1u ||
            probe.wait_registration.coordinator.expected_links != 2u ||
            probe.wait_registration.coordinator.published_links != 0u ||
            pros_wait_coordinator_read(&probe.wait_registration.coordinator,
                probe.wait_generation, &coordinator_state, 0, 0) != 0 ||
            coordinator_state != PROS_WAIT_COORDINATOR_ARMING ||
            thread_wait_registration_abort_coordinated(&probe) != 0 ||
            !pros_wait_registration_idle(&probe.wait_registration) ||
            probe.state != PROS_THREAD_RUNNING ||
            probe.wait_generation != prior_generation + 1u ||
            thread_wait_registration_begin_coordinated(&probe, 1u) != 0 ||
            thread_wait_registration_abort_coordinated(&probe) != 0 ||
            !pros_wait_registration_idle(&probe.wait_registration))
            return -66;

        /*
         * Typed owner links must now be attachable/publishable while the
         * thread is still RUNNING and before any legacy primary tuple exists.
         * A partial setup failure moves ARMING to DRAINING; each owner then
         * detaches under its own lock and releases only after metadata removal.
         */
        struct pros_wait_owner_release first_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        struct pros_wait_owner_release second_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        uint32_t first_owner = 0xA1u, second_owner = 0xB2u;
        thread_wait_owner_test_retain_calls = 0u;
        thread_wait_owner_test_release_calls = 0u;
        thread_wait_owner_test_publish_calls = 0u;
        thread_wait_owner_test_release_state_ok = 1u;
        thread_wait_owner_test_release_registration =
            &probe.wait_registration;
        if (thread_wait_registration_begin_coordinated(&probe, 2u) != 0 ||
            thread_wait_registration_publish_link_with_ops(
                &probe, PROS_THREAD_WAIT_EVENT, &first_owner,
                &thread_wait_primary_test_ops, &first_release) != 0 ||
            first_release.state != PROS_WAIT_OWNER_RELEASE_EMPTY ||
            thread_wait_registration_publish_link_with_ops(
                &probe, 4u, &second_owner,
                &thread_wait_owner_test_ops, &second_release) != 0 ||
            second_release.state != PROS_WAIT_OWNER_RELEASE_EMPTY ||
            probe.state != PROS_THREAD_RUNNING ||
            probe.wait_kind != PROS_THREAD_WAIT_NONE ||
            probe.wait_channel || probe.wait_ops ||
            probe.wait_pin_kind != PROS_THREAD_WAIT_NONE ||
            probe.wait_pin_owner ||
            probe.wait_registration_pins != 2u ||
            probe.wait_registration.link_count != 2u ||
            probe.wait_registration.coordinator.published_links != 2u ||
            thread_wait_owner_test_retain_calls != 2u ||
            thread_wait_owner_test_publish_calls != 2u ||
            thread_wait_registration_abort_coordinated(&probe) == 0 ||
            pros_wait_registration_abort_coordinator(
                &probe.wait_registration, probe.wait_generation) != 0 ||
            thread_wait_owner_test_attach_with_lock(
                &probe, 5u, &first_owner,
                &thread_wait_owner_test_ops) == 0)
            return -67;

        struct pros_wait_registration_link *first_link =
            pros_wait_registration_find_link(&probe.wait_registration,
                PROS_THREAD_WAIT_EVENT, &first_owner);
        struct pros_wait_registration_link *second_link =
            pros_wait_registration_find_link(&probe.wait_registration,
                4u, &second_owner);
        if (!first_link || !second_link ||
            thread_wait_owner_test_detach_with_lock(first_link) != 0 ||
            thread_wait_registration_detach_link_deferred(
                &probe, PROS_THREAD_WAIT_EVENT, &first_owner,
                &first_release) != 0 ||
            first_release.state != PROS_WAIT_OWNER_RELEASE_PENDING ||
            thread_wait_owner_test_release_calls != 0u)
            return -68;
        thread_wait_owner_test_release_expected_state =
            PROS_WAIT_REGISTRATION_ACTIVE;
        thread_wait_owner_test_release_expected_links = 1u;
        if (thread_wait_owner_release_dispatch(&first_release) != 0 ||
            first_release.state != PROS_WAIT_OWNER_RELEASE_CONSUMED ||
            thread_wait_owner_test_release_calls != 1u ||
            !thread_wait_owner_test_release_state_ok)
            return -69;

        second_link = pros_wait_registration_find_link(
            &probe.wait_registration, 4u, &second_owner);
        if (!second_link ||
            thread_wait_owner_test_detach_with_lock(second_link) != 0 ||
            thread_wait_registration_detach_link_deferred(
                &probe, 4u, &second_owner, &second_release) != 0 ||
            second_release.state != PROS_WAIT_OWNER_RELEASE_PENDING ||
            probe.wait_registration_pins != 0u ||
            !pros_wait_registration_idle(&probe.wait_registration))
            return -70;
        thread_wait_owner_test_release_expected_state =
            PROS_WAIT_REGISTRATION_RETIRED;
        thread_wait_owner_test_release_expected_links = 0u;
        if (thread_wait_owner_release_dispatch(&second_release) != 0 ||
            second_release.state != PROS_WAIT_OWNER_RELEASE_CONSUMED ||
            thread_wait_owner_test_release_calls != 2u ||
            !thread_wait_owner_test_release_state_ok)
            return -71;
        thread_wait_owner_test_release_registration = 0;
        probe.state = PROS_THREAD_BLOCKED;
    }

    /*
     * Partial coordinated publication failure: the first owner remains
     * published when the second owner's all-or-nothing publication fails.
     * Abort must enter DRAINING, detach the failed link, and still permit the
     * earlier published link to drain and retire the generation exactly once.
     */
    {
        struct pros_wait_owner_release failed_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        struct pros_wait_owner_release surviving_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        struct pros_wait_owner_release duplicate_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        struct pros_wait_owner_release retain_failure_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
        uint32_t coordinator_outcome = PROS_WAIT_OUTCOME_NONE;
        uint32_t coordinator_winner = PROS_WAIT_WINNER_NONE;
        struct pros_wait_registration_link *surviving_link;

        probe.state = PROS_THREAD_RUNNING;
        thread_wait_owner_test_retain_calls = 0u;
        thread_wait_owner_test_release_calls = 0u;
        thread_wait_owner_test_publish_calls = 0u;
        thread_wait_owner_test_fail_publish = 0u;
        thread_wait_owner_test_release_state_ok = 1u;
        thread_wait_owner_test_release_registration =
            &probe.wait_registration;
        if (thread_wait_registration_begin_coordinated(&probe, 2u) != 0)
            return -80;

        /*
         * A failed retain acquired no strong reference: it must not create
         * metadata, publish a queue node, or request a deferred release.
         */
        thread_wait_owner_test_fail_retain = 1u;
        if (thread_wait_registration_publish_link_with_ops(
                &probe, 4u, &completion_matrix[4],
                &thread_wait_owner_test_ops,
                &retain_failure_release) == 0 ||
            retain_failure_release.state != PROS_WAIT_OWNER_RELEASE_EMPTY ||
            thread_wait_owner_test_retain_calls != 1u ||
            thread_wait_owner_test_release_calls != 0u ||
            thread_wait_owner_test_publish_calls != 0u ||
            probe.wait_registration.link_count != 0u ||
            probe.wait_registration_pins != 0u ||
            probe.wait_registration.coordinator.published_links != 0u ||
            probe.wait_registration.coordinator.state !=
                PROS_WAIT_COORDINATOR_ARMING)
            return -87;

        thread_wait_owner_test_retain_calls = 0u;
        if (thread_wait_registration_publish_link_with_ops(
                &probe, 4u, &completion_matrix[4],
                &thread_wait_owner_test_ops, &surviving_release) != 0 ||
            surviving_release.state != PROS_WAIT_OWNER_RELEASE_EMPTY)
            return -80;

        /*
         * Duplicate (kind, owner) publication must fail before a second
         * queue node is exposed. Its speculative strong reference is returned
         * as deferred work and released only after the owner lock is dropped.
         */
        thread_wait_owner_test_release_expected_state =
            PROS_WAIT_REGISTRATION_ACTIVE;
        thread_wait_owner_test_release_expected_links = 1u;
        if (thread_wait_registration_publish_link_with_ops(
                &probe, 4u, &completion_matrix[4],
                &thread_wait_owner_test_ops, &duplicate_release) == 0 ||
            duplicate_release.state != PROS_WAIT_OWNER_RELEASE_PENDING ||
            thread_wait_owner_test_retain_calls != 2u ||
            thread_wait_owner_test_release_calls != 0u ||
            thread_wait_owner_test_publish_calls != 1u ||
            probe.wait_registration.link_count != 1u ||
            probe.wait_registration.coordinator.published_links != 1u ||
            !thread_wait_owner_test_release_state_ok)
            return -85;
        if (thread_wait_owner_release_dispatch(&duplicate_release) != 0 ||
            duplicate_release.state != PROS_WAIT_OWNER_RELEASE_CONSUMED ||
            thread_wait_owner_test_release_calls != 1u ||
            !thread_wait_owner_test_release_state_ok)
            return -86;

        thread_wait_owner_test_fail_publish = 1u;
        if (thread_wait_registration_publish_link_with_ops(
                &probe, 4u, &completion_matrix[5],
                &thread_wait_owner_test_ops, &failed_release) == 0 ||
            failed_release.state != PROS_WAIT_OWNER_RELEASE_PENDING ||
            thread_wait_owner_test_retain_calls != 3u ||
            thread_wait_owner_test_release_calls != 1u ||
            thread_wait_owner_test_publish_calls != 2u ||
            probe.wait_registration.link_count != 1u ||
            probe.wait_registration_pins != 1u ||
            probe.wait_registration.coordinator.published_links != 1u ||
            probe.wait_registration.coordinator.drained_links != 0u ||
            pros_wait_coordinator_read(&probe.wait_registration.coordinator,
                probe.wait_generation, &coordinator_state,
                &coordinator_outcome, &coordinator_winner) != 0 ||
            coordinator_state != PROS_WAIT_COORDINATOR_DRAINING ||
            coordinator_outcome != PROS_WAIT_OUTCOME_NONE ||
            coordinator_winner != PROS_WAIT_WINNER_NONE ||
            pros_wait_registration_find_link(&probe.wait_registration, 4u,
                                              &completion_matrix[5]))
            return -81;

        thread_wait_owner_test_release_expected_state =
            PROS_WAIT_REGISTRATION_ACTIVE;
        thread_wait_owner_test_release_expected_links = 1u;
        if (thread_wait_owner_release_dispatch(&failed_release) != 0 ||
            failed_release.state != PROS_WAIT_OWNER_RELEASE_CONSUMED ||
            thread_wait_owner_test_release_calls != 2u ||
            !thread_wait_owner_test_release_state_ok)
            return -82;

        surviving_link = pros_wait_registration_find_link(
            &probe.wait_registration, 4u, &completion_matrix[4]);
        if (!surviving_link ||
            surviving_link->coordinator_published != 1u ||
            surviving_link->coordinator_drained != 0u ||
            thread_wait_owner_test_detach_with_lock(surviving_link) != 0 ||
            thread_wait_registration_detach_link_deferred(
                &probe, 4u, &completion_matrix[4],
                &surviving_release) != 0 ||
            surviving_release.state != PROS_WAIT_OWNER_RELEASE_PENDING ||
            probe.wait_registration_pins != 0u ||
            !pros_wait_registration_idle(&probe.wait_registration) ||
            pros_wait_coordinator_read(&probe.wait_registration.coordinator,
                probe.wait_generation, &coordinator_state, 0, 0) != 0 ||
            coordinator_state != PROS_WAIT_COORDINATOR_RETIRED)
            return -83;

        thread_wait_owner_test_release_expected_state =
            PROS_WAIT_REGISTRATION_RETIRED;
        thread_wait_owner_test_release_expected_links = 0u;
        if (thread_wait_owner_release_dispatch(&surviving_release) != 0 ||
            surviving_release.state != PROS_WAIT_OWNER_RELEASE_CONSUMED ||
            thread_wait_owner_test_release_calls != 3u ||
            !thread_wait_owner_test_release_state_ok)
            return -84;

        thread_wait_owner_test_release_registration = 0;
        probe.state = PROS_THREAD_BLOCKED;
    }

    /*
     * Coordinator-bound per-link lifecycle: publish a typed primary owner
     * and an additional owner, claim one winner, drain both links, and
     * release each owner only after registration metadata is detached.
     */
    {
        const uint64_t coordinated_generation = 0xA551u;
        struct pros_wait_registration_link *primary_link;
        struct pros_wait_registration_link *additional_link;
        struct pros_wait_owner_release primary_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        struct pros_wait_owner_release additional_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        uint32_t state, outcome, winner;

        /*
         * A coordinator owns the complete wait transaction. Publish both
         * typed owners while the thread is still RUNNING; do not seed a
         * legacy primary wait tuple or primary pin into this registration.
         */
        probe.state = PROS_THREAD_RUNNING;
        probe.wait_kind = PROS_THREAD_WAIT_NONE;
        probe.wait_channel = 0;
        probe.wait_ops = 0;
        probe.wait_registration_pins = 0u;
        probe.wait_pin_kind = PROS_THREAD_WAIT_NONE;
        probe.wait_pin_owner = 0;
        thread_wait_owner_test_release_calls = 0u;
        thread_wait_owner_test_claim_calls = 0u;
        thread_wait_owner_test_publish_calls = 0u;
        thread_wait_owner_test_release_state_ok = 1u;
        thread_wait_owner_test_fail_release = 0u;
        thread_wait_owner_test_release_registration =
            &probe.wait_registration;
        if (pros_wait_registration_reset(&probe.wait_registration) != 0)
            return -72;
        /*
         * The thread-owned begin helper advances wait_generation and uses
         * that same generation for completion, registration and coordinator.
         */
        probe.wait_generation = coordinated_generation - 1u;
        if (thread_wait_registration_begin_coordinated(&probe, 2u) != 0 ||
            probe.wait_generation != coordinated_generation ||
            thread_wait_registration_publish_link_with_ops(
                &probe, PROS_THREAD_WAIT_EVENT, &probe,
                &thread_wait_primary_test_ops, &primary_release) != 0 ||
            primary_release.state != PROS_WAIT_OWNER_RELEASE_EMPTY)
            return -72;

        primary_link = pros_wait_registration_find_link(
            &probe.wait_registration, PROS_THREAD_WAIT_EVENT, &probe);
        if (!primary_link ||
            primary_link->ops != &thread_wait_primary_test_ops)
            return -73;

        if (thread_wait_registration_publish_link_with_ops(
                &probe, 4u, &completion_matrix[3],
                &thread_wait_owner_test_ops, &additional_release) != 0 ||
            additional_release.state != PROS_WAIT_OWNER_RELEASE_EMPTY)
            return -74;
        additional_link = pros_wait_registration_find_link(
            &probe.wait_registration, 4u, &completion_matrix[3]);
        if (!additional_link ||
            pros_wait_coordinator_arm(&probe.wait_registration.coordinator,
                                      coordinated_generation) != 0 ||
            primary_link->ops->claim_locked(
                primary_link, PROS_WAIT_OUTCOME_SIGNALED) != 1 ||
            additional_link->ops->claim_locked(
                additional_link, PROS_WAIT_OUTCOME_SIGNALED) != 0 ||
            thread_wait_owner_test_claim_calls != 2u ||
            pros_wait_coordinator_read(&probe.wait_registration.coordinator,
                coordinated_generation, &state, &outcome, &winner) != 0 ||
            state != PROS_WAIT_COORDINATOR_COMPLETED ||
            outcome != PROS_WAIT_OUTCOME_SIGNALED || winner != 0u ||
            pros_wait_coordinator_begin_drain(
                &probe.wait_registration.coordinator,
                coordinated_generation) != 0)
            return -75;

        probe.wait_kind = PROS_THREAD_WAIT_NONE;
        probe.wait_channel = 0;
        probe.wait_ops = 0;
        if (thread_wait_owner_test_detach_with_lock(primary_link) != 0 ||
            thread_wait_registration_detach_link_deferred(
                &probe, PROS_THREAD_WAIT_EVENT, &probe,
                &primary_release) != 0 ||
            primary_release.state != PROS_WAIT_OWNER_RELEASE_PENDING ||
            probe.wait_registration.link_count != 1u ||
            probe.wait_registration_pins != 1u)
            return -76;
        thread_wait_owner_test_release_expected_state =
            PROS_WAIT_REGISTRATION_ACTIVE;
        thread_wait_owner_test_release_expected_links = 1u;
        if (thread_wait_owner_release_dispatch(&primary_release) != 0 ||
            primary_release.state != PROS_WAIT_OWNER_RELEASE_CONSUMED ||
            thread_wait_owner_test_release_calls != 1u ||
            !thread_wait_owner_test_release_state_ok)
            return -77;

        additional_link = pros_wait_registration_find_link(
            &probe.wait_registration, 4u, &completion_matrix[3]);
        if (!additional_link ||
            thread_wait_owner_test_detach_with_lock(additional_link) != 0 ||
            thread_wait_registration_detach_link_deferred(
                &probe, 4u, &completion_matrix[3],
                &additional_release) != 0 ||
            additional_release.state != PROS_WAIT_OWNER_RELEASE_PENDING ||
            probe.wait_registration_pins != 0u ||
            probe.wait_pin_kind != PROS_THREAD_WAIT_NONE ||
            probe.wait_pin_owner != 0 ||
            !pros_wait_registration_idle(&probe.wait_registration))
            return -78;
        thread_wait_owner_test_release_expected_state =
            PROS_WAIT_REGISTRATION_RETIRED;
        thread_wait_owner_test_release_expected_links = 0u;
        if (thread_wait_owner_release_dispatch(&additional_release) != 0 ||
            additional_release.state != PROS_WAIT_OWNER_RELEASE_CONSUMED ||
            thread_wait_owner_test_release_calls != 2u ||
            !thread_wait_owner_test_release_state_ok)
            return -79;
        thread_wait_owner_test_release_registration = 0;
        probe.wait_kind = PROS_THREAD_WAIT_NONE;
        probe.wait_channel = 0;
        probe.wait_ops = 0;
        probe.state = PROS_THREAD_BLOCKED;
    }

    /*
     * Cancellation claims its own terminal result and retires owner metadata
     * without making the blocked thread runnable. A subsequent wait receives
     * a strictly newer completion generation.
     */
    uint64_t prior_wait_generation = probe.wait_generation;
    probe.state = PROS_THREAD_BLOCKED;
    if (thread_register_wait(&probe, PROS_THREAD_WAIT_EVENT, &probe,
                             &thread_wait_selftest_ops) != 0 ||
        probe.wait_generation <= prior_wait_generation ||
        thread_retire_wait_from_owner(&probe, PROS_THREAD_WAIT_EVENT,
                                      &probe) != 0 ||
        thread_wait_registration_unpin(&probe, PROS_THREAD_WAIT_EVENT,
                                       &probe) != 0 ||
        probe.wait_registration_pins != 0u ||
        probe.state != PROS_THREAD_BLOCKED ||
        probe.wait_kind != PROS_THREAD_WAIT_NONE ||
        probe.wait_channel || probe.wait_ops ||
        pros_wait_completion_read(&probe.wait_completion,
                                  &completion_outcome,
                                  &completion_winner) != 1 ||
        completion_outcome != PROS_WAIT_OUTCOME_CANCELLED)
        return -6;

    /*
     * A blocked user syscall must be repaired before queue publication, and
     * an enqueue rejection must restore the original continuation exactly.
     */
    probe.owner_kind = PROS_THREAD_OWNER_PROCESS;
    probe.process = saved_process;
    probe.state = PROS_THREAD_BLOCKED;
    probe.interrupt_frame = &probe.user_interrupt_frame_storage;
    probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    probe.continuation_kind = PROS_THREAD_CONTINUATION_INTERRUPT_FRAME;
    /* Exercise a fresh typed generation with the synthetic test backend.
     * Generic lifecycle validation deliberately rejects this foreign table. */
    if (thread_register_wait(&probe, PROS_THREAD_WAIT_EVENT, &probe,
                             &thread_wait_selftest_ops) != 0)
        return -6;
    probe.blocked_syscall = 0x55u;
    probe.user_interrupt_frame_storage = (struct pros_interrupt_frame){0};
    probe.user_interrupt_frame_storage.rip = 0x1002u;
    probe.user_interrupt_frame_storage.cs = 0x1Bu;
    probe.user_interrupt_frame_storage.rflags = 0x202u;
    probe.user_interrupt_frame_storage.user_rsp = 0x70000000u;
    probe.user_interrupt_frame_storage.user_ss = 0x23u;
    probe.user_interrupt_frame_storage.rax = 0xDEADBEEFu;
    probe.next = &probe; /* Force thread_enqueue() to reject this attempt. */
    if (thread_wake_from_wait_owner_result(
            &probe, PROS_THREAD_WAIT_EVENT, &probe,
            PROS_WAIT_OUTCOME_SIGNALED, PROS_WAIT_SET_MAX_OBJECTS) != -1 ||
        thread_wake_from_wait_owner_result(
            &probe, PROS_THREAD_WAIT_EVENT, &probe,
            PROS_WAIT_OUTCOME_SIGNALED, 63u) == 0 ||
        probe.state != PROS_THREAD_BLOCKED ||
        probe.blocked_syscall != 0x55u ||
        probe.user_interrupt_frame_storage.rax != 0xDEADBEEFu ||
        probe.user_interrupt_frame_storage.rip != 0x1002u ||
        probe.wait_channel != &probe ||
        probe.wait_kind != PROS_THREAD_WAIT_EVENT ||
        probe.wait_ops != &thread_wait_selftest_ops ||
        pros_wait_completion_read(&probe.wait_completion,
                                  &completion_outcome,
                                  &completion_winner) != 1 ||
        completion_outcome != PROS_WAIT_OUTCOME_SIGNALED ||
        completion_winner != 63u)
        return -6;
    probe.next = 0;
    /* A later revoke must preserve both the first outcome and its object index. */
    if (thread_wake_from_wait_owner_result(
            &probe, PROS_THREAD_WAIT_EVENT, &probe,
            PROS_WAIT_OUTCOME_REVOKED, 5u) != -1 ||
        thread_wake_from_wait_owner_result(
            &probe, PROS_THREAD_WAIT_EVENT, &probe,
            PROS_WAIT_OUTCOME_REVOKED, PROS_WAIT_WINNER_NONE) != 0 ||
        probe.state != PROS_THREAD_READY ||
        pros_wait_completion_read(&probe.wait_completion,
                                  &completion_outcome,
                                  &completion_winner) != 1 ||
        completion_outcome != PROS_WAIT_OUTCOME_SIGNALED ||
        completion_winner != 63u ||
        probe.blocked_syscall != 0 ||
        probe.user_interrupt_frame_storage.rax != 0x55u ||
        probe.user_interrupt_frame_storage.rip != 0x1000u ||
        probe.wait_channel != 0 ||
        probe.wait_kind != PROS_THREAD_WAIT_NONE ||
        probe.wait_ops != 0 ||
        thread_wait_registration_unpin(&probe, PROS_THREAD_WAIT_EVENT,
                                       &probe) != 0 ||
        probe.wait_registration_pins != 0u ||
        !thread_is_queued(&probe) ||
        thread_remove_queued(&probe) != 0)
        return -6;

    probe.owner_kind = PROS_THREAD_OWNER_KERNEL;
    probe.process = 0;
    probe.state = PROS_THREAD_BLOCKED;
    probe.interrupt_frame = 0;
    probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    probe.continuation_kind = PROS_THREAD_CONTINUATION_FIRST_RUN_COOPERATIVE;
    probe.wait_kind = PROS_THREAD_WAIT_NONE;
    probe.wait_channel = 0;
    probe.wait_ops = 0;
    probe.blocked_syscall = 0;

    /*
     * A process must not discard a thread's saved CPL0 continuation: that
     * thread may still own VFS operation pins or other kernel resources.
     */
    struct pros_process *termination_probe_process =
        (struct pros_process *)(uintptr_t)1u;
    probe.owner_kind = PROS_THREAD_OWNER_PROCESS;
    probe.process = termination_probe_process;
    probe.state = PROS_THREAD_READY;
    struct pros_interrupt_frame *termination_frame =
        (struct pros_interrupt_frame *)(uintptr_t)(
            (uint64_t)(uintptr_t)probe.kernel_stack_base +
            probe.kernel_stack_size -
            sizeof(struct pros_interrupt_frame));
    *termination_frame = (struct pros_interrupt_frame){0};
    termination_frame->cs = 0x08u;
    probe.interrupt_frame = termination_frame;
    probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_KERNEL;
    probe.continuation_kind = PROS_THREAD_CONTINUATION_INTERRUPT_FRAME;
    if (thread_process_termination_preflight(termination_probe_process) == 0)
        return -6;

    /* A valid saved USER continuation remains eligible for termination. */
    probe.user_interrupt_frame_storage =
        (struct pros_interrupt_frame){0};
    probe.user_interrupt_frame_storage.cs = 0x1Bu;
    probe.user_interrupt_frame_storage.user_ss = 0x23u;
    probe.user_interrupt_frame_storage.user_rsp = 0x70000000u;
    probe.user_interrupt_frame_storage.rflags = 0x202u;
    probe.interrupt_frame = &probe.user_interrupt_frame_storage;
    probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    probe.continuation_kind = PROS_THREAD_CONTINUATION_INTERRUPT_FRAME;

    /* Only PENDING or an already-won CANCELLED result may enter teardown. */
    probe.wait_kind = PROS_THREAD_WAIT_EVENT;
    probe.wait_channel = &probe;
    probe.wait_ops = &thread_wait_selftest_ops;
    probe.wait_generation = 40u;
    if (pros_wait_completion_init(&probe.wait_completion,
                                  ++probe.wait_generation) != 0 ||
        !thread_wait_termination_completion_valid(&probe) ||
        pros_wait_completion_claim(&probe.wait_completion,
                                   PROS_WAIT_OUTCOME_SIGNALED,
                                   PROS_WAIT_WINNER_NONE) != 1 ||
        thread_wait_termination_completion_valid(&probe))
        return -6;
    if (pros_wait_completion_init(&probe.wait_completion,
                                  ++probe.wait_generation) != 0 ||
        pros_wait_completion_claim(&probe.wait_completion,
                                   PROS_WAIT_OUTCOME_CANCELLED,
                                   PROS_WAIT_WINNER_NONE) != 1 ||
        !thread_wait_termination_completion_valid(&probe))
        return -6;
    if (pros_wait_completion_init(&probe.wait_completion,
                                  ++probe.wait_generation) != 0)
        return -6;
    __atomic_store_n(&probe.wait_completion.state,
                     PROS_WAIT_COMPLETION_CLAIMING, __ATOMIC_RELEASE);
    if (thread_wait_termination_completion_valid(&probe))
        return -6;
    if (pros_wait_completion_init(&probe.wait_completion,
                                  ++probe.wait_generation) != 0)
        return -6;

    /*
     * A synthetic callback table must not pass generic teardown validation
     * merely by claiming EVENT. Production EVENT queue tests exercise the
     * trusted backend's positive teardown path.
     */
    probe.wait_kind = PROS_THREAD_WAIT_EVENT;
    probe.wait_channel = &probe;
    probe.wait_ops = &thread_wait_selftest_ops;
    if (thread_process_termination_preflight(termination_probe_process) == 0)
        return -6;
    probe.wait_kind = PROS_THREAD_WAIT_NONE;
    probe.wait_channel = 0;
    probe.wait_ops = 0;
    if (thread_process_termination_preflight(termination_probe_process) != 0)
        return -6;

    /*
     * A current CPL3 syscall can terminate its own process while its transient
     * IRET frame remains on the active RSP0 stack. The frame-less continuation
     * is safe to abandon only for the RUNNING current thread; the same shape
     * on a non-current thread must continue to fail closed.
     */
    {
        struct pros_thread *saved_current = current_thread;
        uint32_t saved_state = probe.state;
        uint32_t saved_continuation = probe.continuation_kind;
        uint32_t saved_frame_kind = probe.interrupt_frame_kind;
        struct pros_interrupt_frame *saved_frame = probe.interrupt_frame;

        probe.state = PROS_THREAD_RUNNING;
        probe.interrupt_frame = 0;
        probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
        probe.continuation_kind =
            PROS_THREAD_CONTINUATION_INTERRUPT_FRAME;

        current_thread = saved_current;
        if (thread_process_termination_preflight(
                termination_probe_process) == 0) {
            current_thread = saved_current;
            return -6;
        }
        current_thread = &probe;
        if (thread_process_termination_preflight(
                termination_probe_process) != 0) {
            current_thread = saved_current;
            return -6;
        }
        current_thread = saved_current;

        probe.state = saved_state;
        probe.continuation_kind = saved_continuation;
        probe.interrupt_frame_kind = saved_frame_kind;
        probe.interrupt_frame = saved_frame;
    }

    /*
     * A valid active coordinator is accepted by the read-only termination
     * preflight. The termination commit owns cancellation and draining;
     * preflight must not detach owner links or release their references.
     */
    {
        struct pros_wait_owner_release coordinated_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        uint32_t coordinated_owner = 0xF3u;
        probe.state = PROS_THREAD_RUNNING;
        /*
         * Earlier wait-owner regressions deliberately inject lock/release
         * failures. Start this independent teardown-preflight fixture from a
         * clean mock-owner state so its validity check is deterministic.
         */
        thread_wait_owner_test_lock_depth = 0u;
        thread_wait_owner_test_max_lock_depth = 0u;
        thread_wait_owner_test_fail_publish = 0u;
        thread_wait_owner_test_fail_retain = 0u;
        thread_wait_owner_test_fail_release = 0u;
        thread_wait_owner_test_fail_detach = 0u;
        thread_wait_owner_test_recheck_ready = 0u;
        thread_wait_owner_test_release_calls = 0u;
        thread_wait_owner_test_detach_calls = 0u;
        thread_wait_owner_test_release_state_ok = 1u;
        thread_wait_owner_test_release_registration =
            &probe.wait_registration;
        thread_wait_owner_test_release_expected_state =
            PROS_WAIT_REGISTRATION_RETIRED;
        thread_wait_owner_test_release_expected_links = 0u;
        if (thread_wait_registration_begin_coordinated(&probe, 1u) != 0)
            return -1001;
        if (thread_wait_registration_publish_link_with_ops(
                &probe, PROS_THREAD_WAIT_EVENT, &coordinated_owner,
                &thread_wait_primary_test_ops, &coordinated_release) != 0)
            return -1002;
        if (!thread_wait_registration_valid(&probe))
            return -10031;

        /*
         * thread_init_kernel() already published this fixture at the registry
         * head. Do not prepend it again: doing so would make registry_next
         * point to itself and trap the authoritative preflight walk in a loop.
         */
        if (thread_registry != &probe ||
            thread_process_termination_preflight(
                termination_probe_process) != 0)
            return -10032;
        if (probe.wait_registration.link_count != 1u ||
            thread_wait_owner_test_release_calls != 0u ||
            thread_wait_owner_test_detach_calls != 0u)
            return -1004;
        if (thread_wait_registration_abort_and_drain_coordinated(&probe) != 0)
            return -1005;
        if (!pros_wait_registration_idle(&probe.wait_registration))
            return -1006;
        if (thread_wait_owner_test_release_calls != 1u)
            return -1007;
        if (!thread_wait_owner_test_release_state_ok)
            return -1008;
        thread_wait_owner_test_release_registration = 0;
    }

    probe.interrupt_frame = 0;
    probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    probe.continuation_kind = PROS_THREAD_CONTINUATION_FIRST_RUN_COOPERATIVE;
    probe.process = 0;
    probe.owner_kind = PROS_THREAD_OWNER_KERNEL;
    probe.state = PROS_THREAD_BLOCKED;

    /*
     * Kernel workers must execute with the kernel page tables, not retain the
     * outgoing user process context. Restore the original process afterwards.
     */
    process_set_current(0);
    if (process_current() != 0) return -6;
    process_set_current(saved_process);
    if (process_current() != saved_process) return -6;

    probe.state = PROS_THREAD_DEAD;
    probe.continuation_kind = PROS_THREAD_CONTINUATION_NONE;
    if (cpu_get_kernel_stack() ==
        (uint64_t)(uintptr_t)probe.kernel_stack_base + probe.kernel_stack_size)
        return -7;
    /*
     * A deferred token's strong thread-object reference must prevent kernel
     * descriptor reclamation until the token releases that reference.
     */
    if (object_retain(&probe.waitable_object) != 0 ||
        probe.waitable_object.refcount != 2u ||
        thread_reap_kernel(&probe) == 0 ||
        !probe.kernel_stack_base || thread_registry != &probe ||
        object_release(&probe.waitable_object) != 0 ||
        probe.waitable_object.refcount != 1u)
        return -81;
    if (thread_reap_kernel(&probe) != 0 ||
        probe.registry_next || probe.kernel_stack_base ||
        probe.kernel_stack_size)
        return -8;
    /*
     * Generic coordinated drain must detach each owner under only that
     * owner's lock, then release its retained reference after unlocking.
     */
    {
        struct pros_wait_owner_release first_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        struct pros_wait_owner_release second_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        uint32_t first_owner = 0xC1u, second_owner = 0xC2u;
        probe.state = PROS_THREAD_RUNNING;
        probe.wait_kind = PROS_THREAD_WAIT_NONE;
        probe.wait_channel = 0;
        probe.wait_ops = 0;
        probe.wait_registration_pins = 0u;
        probe.wait_pin_kind = PROS_THREAD_WAIT_NONE;
        probe.wait_pin_owner = 0;
        thread_wait_owner_test_lock_depth = 0u;
        thread_wait_owner_test_max_lock_depth = 0u;
        thread_wait_owner_test_detach_calls = 0u;
        thread_wait_owner_test_post_detach_calls = 0u;
        thread_wait_owner_test_post_detach_last_index = PROS_WAIT_WINNER_NONE;
        thread_wait_owner_test_post_detach_last_outcome = PROS_WAIT_OUTCOME_NONE;
        thread_wait_owner_test_post_detach_last_winner = PROS_WAIT_WINNER_NONE;
        thread_wait_owner_test_post_detach_state_ok = 1u;
        thread_wait_owner_test_fail_detach = 0u;
        thread_wait_owner_test_recheck_ready = 0u;
        thread_wait_owner_test_release_calls = 0u;
        thread_wait_owner_test_release_state_ok = 1u;
        thread_wait_owner_test_release_registration = 0;
        if (thread_wait_registration_begin_coordinated(&probe, 2u) != 0 ||
            thread_wait_registration_publish_link_with_ops(
                &probe, PROS_THREAD_WAIT_EVENT, &first_owner,
                &thread_wait_primary_test_ops, &first_release) != 0 ||
            thread_wait_registration_publish_link_with_ops(
                &probe, 4u, &second_owner,
                &thread_wait_owner_test_ops, &second_release) != 0 ||
            pros_wait_coordinator_arm(&probe.wait_registration.coordinator,
                                      probe.wait_generation) != 0 ||
            pros_wait_coordinator_claim(&probe.wait_registration.coordinator,
                probe.wait_generation, PROS_WAIT_OUTCOME_SIGNALED, 0u) != 1)
            return -88;

        /* A transient detach failure must preserve the registration and refs. */
        thread_wait_owner_test_fail_detach = 1u;
        uint32_t drain_state = PROS_WAIT_COORDINATOR_EMPTY;
        if (thread_wait_registration_drain_coordinated(&probe) == 0 ||
            thread_wait_owner_test_lock_depth != 0u ||
            thread_wait_owner_test_release_calls != 0u ||
            thread_wait_owner_test_detach_calls != 1u ||
            pros_wait_coordinator_read(&probe.wait_registration.coordinator,
                probe.wait_generation, &drain_state, 0, 0) != 0 ||
            drain_state != PROS_WAIT_COORDINATOR_DRAINING ||
            probe.wait_registration.link_count != 2u ||
            thread_wait_registration_drain_coordinated(&probe) != 0 ||
            thread_wait_owner_test_lock_depth != 0u ||
            thread_wait_owner_test_max_lock_depth != 1u ||
            thread_wait_owner_test_detach_calls != 3u ||
            thread_wait_owner_test_release_calls != 2u ||
            !thread_wait_owner_test_release_state_ok ||
            thread_wait_owner_test_post_detach_calls != 2u ||
            !thread_wait_owner_test_post_detach_state_ok ||
            thread_wait_owner_test_post_detach_last_index != 1u ||
            thread_wait_owner_test_post_detach_last_outcome !=
                PROS_WAIT_OUTCOME_SIGNALED ||
            thread_wait_owner_test_post_detach_last_winner != 0u ||
            !pros_wait_registration_idle(&probe.wait_registration) ||
            probe.state != PROS_THREAD_RUNNING || thread_is_queued(&probe))
            return -88;

        /*
         * A partially published ARMING transaction must abort and drain
         * through each owner lock. A failed detach remains retryable.
         */
        struct pros_wait_owner_release abort_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        first_owner = 0xE1u;
        probe.state = PROS_THREAD_RUNNING;
        probe.wait_kind = PROS_THREAD_WAIT_NONE;
        probe.wait_channel = 0;
        probe.wait_ops = 0;
        probe.wait_registration_pins = 0u;
        probe.wait_pin_kind = PROS_THREAD_WAIT_NONE;
        probe.wait_pin_owner = 0;
        probe.next = 0;
        probe.prev = 0;
        thread_wait_owner_test_lock_depth = 0u;
        thread_wait_owner_test_max_lock_depth = 0u;
        thread_wait_owner_test_detach_calls = 0u;
        thread_wait_owner_test_fail_detach = 1u;
        thread_wait_owner_test_release_calls = 0u;
        thread_wait_owner_test_release_state_ok = 1u;
        if (thread_wait_registration_begin_coordinated(&probe, 2u) != 0)
            return -141;
        if (thread_wait_registration_publish_link_with_ops(
                &probe, PROS_THREAD_WAIT_EVENT, &first_owner,
                &thread_wait_primary_test_ops, &abort_release) != 0)
            return -142;
        if (thread_wait_registration_abort_and_drain_coordinated(&probe) == 0)
            return -143;
        if (thread_wait_owner_test_lock_depth != 0u ||
            thread_wait_owner_test_release_calls != 0u ||
            probe.wait_registration.link_count != 1u ||
            !probe.wait_registration.coordinator_bound)
            return -144;
        if (thread_wait_registration_abort_and_drain_coordinated(&probe) != 0)
            return -145;
        if (thread_wait_owner_test_lock_depth != 0u ||
            thread_wait_owner_test_max_lock_depth != 1u ||
            thread_wait_owner_test_detach_calls != 2u ||
            thread_wait_owner_test_release_calls != 1u ||
            !pros_wait_registration_idle(&probe.wait_registration) ||
            probe.state != PROS_THREAD_RUNNING || thread_is_queued(&probe))
            return -146;

        }

    /*
     * Exercise both outcomes of the arm/recheck/block boundary: a pending
     * wait sleeps, while an owner signal found during recheck completes inline.
     */
    {
        struct pros_wait_owner_release first_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        struct pros_wait_owner_release second_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        uint32_t first_owner = 0xD1u, second_owner = 0xD2u;
        struct pros_wait_registration_link *second_link;
        probe.state = PROS_THREAD_RUNNING;
        probe.wait_kind = PROS_THREAD_WAIT_NONE;
        probe.wait_channel = 0;
        probe.wait_ops = 0;
        probe.wait_registration_pins = 0u;
        probe.wait_pin_kind = PROS_THREAD_WAIT_NONE;
        probe.wait_pin_owner = 0;
        probe.next = 0;
        probe.prev = 0;
        thread_wait_owner_test_recheck_ready = 0u;
        if (thread_wait_registration_begin_coordinated(&probe, 2u) != 0 ||
            thread_wait_registration_publish_link_with_ops(
                &probe, PROS_THREAD_WAIT_EVENT, &first_owner,
                &thread_wait_primary_test_ops, &first_release) != 0 ||
            thread_wait_registration_publish_link_with_ops(
                &probe, 4u, &second_owner,
                &thread_wait_owner_test_ops, &second_release) != 0 ||
            thread_wait_registration_arm_and_block_coordinated(&probe) != 0 ||
            probe.state != PROS_THREAD_BLOCKED)
            return -91;

        second_link = pros_wait_registration_find_link(
            &probe.wait_registration, 4u, &second_owner);
        if (!second_link ||
            pros_wait_registration_claim_link(
                second_link, PROS_WAIT_OUTCOME_SIGNALED) != 1)
            return -92;

        /*
         * Exercise enqueue failure only after a valid terminal result exists.
         * The first completion attempt must retain that immutable result and
         * leave the thread BLOCKED so a later retry can publish READY.
         */
        probe.next = &probe;
        if (thread_wait_registration_complete_coordinated(&probe) == 0 ||
            probe.state != PROS_THREAD_BLOCKED ||
            pros_wait_completion_read(&probe.wait_completion,
                &completion_outcome, &completion_winner) != 1 ||
            completion_outcome != PROS_WAIT_OUTCOME_SIGNALED ||
            completion_winner != 1u)
            return -89;

        probe.next = 0;
        probe.prev = 0;
        if (thread_wait_registration_complete_coordinated(&probe) != 0 ||
            probe.state != PROS_THREAD_READY || !thread_is_queued(&probe) ||
            thread_remove_queued(&probe) != 0 ||
            probe.state != PROS_THREAD_READY)
            return -90;
        probe.state = PROS_THREAD_BLOCKED;

        struct pros_wait_owner_release early_first_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        struct pros_wait_owner_release early_second_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        struct pros_wait_registration_link *early_link = 0;
        uint32_t early_state = PROS_WAIT_COORDINATOR_EMPTY;
        first_owner = 0xD3u;
        second_owner = 0xD4u;
        probe.state = PROS_THREAD_RUNNING;
        probe.wait_kind = PROS_THREAD_WAIT_NONE;
        probe.wait_channel = 0;
        probe.wait_ops = 0;
        probe.wait_registration_pins = 0u;
        probe.wait_pin_kind = PROS_THREAD_WAIT_NONE;
        probe.wait_pin_owner = 0;
        probe.next = 0;
        probe.prev = 0;
        thread_wait_owner_test_recheck_ready = 1u;
        if (thread_wait_registration_begin_coordinated(&probe, 2u) != 0 ||
            thread_wait_registration_publish_link_with_ops(
                &probe, PROS_THREAD_WAIT_EVENT, &first_owner,
                &thread_wait_primary_test_ops, &early_first_release) != 0)
            return -93;

        /*
         * A signal racing with ARMING is advisory only. The coordinator must
         * remain ARMING until every planned owner link has been published;
         * the post-publication condition recheck then claims the real result.
         */
        early_link = pros_wait_registration_find_link(
            &probe.wait_registration, PROS_THREAD_WAIT_EVENT, &first_owner);
        if (!early_link ||
            pros_wait_registration_claim_link(
                early_link, PROS_WAIT_OUTCOME_SIGNALED) != 0 ||
            pros_wait_coordinator_read(&probe.wait_registration.coordinator,
                probe.wait_generation, &early_state, 0, 0) != 0 ||
            early_state != PROS_WAIT_COORDINATOR_ARMING ||
            thread_wait_registration_publish_link_with_ops(
                &probe, 4u, &second_owner,
                &thread_wait_owner_test_ops, &early_second_release) != 0 ||
            thread_wait_registration_arm_and_block_coordinated(&probe) != 1 ||
            probe.state != PROS_THREAD_RUNNING ||
            thread_is_queued(&probe) ||
            !pros_wait_registration_idle(&probe.wait_registration) ||
            !thread_wait_registration_valid(&probe) ||
            !thread_wait_termination_completion_valid(&probe) ||
            pros_wait_completion_read(&probe.wait_completion,
                &completion_outcome, &completion_winner) != 1 ||
            completion_outcome != PROS_WAIT_OUTCOME_SIGNALED ||
            completion_winner != 0u)
            return -93;
        thread_wait_owner_test_recheck_ready = 0u;

        /* A completed wait may already be READY when process teardown starts. */
        probe.state = PROS_THREAD_READY;
        if (thread_enqueue(&probe) != 0)
            return -147;
        if (!thread_wait_registration_valid(&probe))
            return -148;
        if (!thread_wait_termination_completion_valid(&probe))
            return -149;
        if (thread_remove_queued(&probe) != 0)
            return -150;
        probe.state = PROS_THREAD_BLOCKED;
    }

    /*
     * Invalid-frame cleanup must cancel a coordinated multi-owner wait before
     * publishing DEAD. A failed first owner detach keeps the thread BLOCKED
     * and all remaining links pinned; retry drains both owners exactly once.
     */
    {
        static struct pros_thread invalid_cleanup_probe;
        struct pros_wait_owner_release first_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        struct pros_wait_owner_release second_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        uint32_t first_owner = 0xF4u;
        uint32_t second_owner = 0xF5u;
        uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
        uint32_t coordinator_outcome = PROS_WAIT_OUTCOME_NONE;
        uint32_t coordinator_winner = PROS_WAIT_WINNER_NONE;

        if (invalid_cleanup_probe.registry_next ||
            invalid_cleanup_probe.kernel_stack_base ||
            thread_init_kernel(&invalid_cleanup_probe, UINT64_MAX - 4u,
                (uint64_t)(uintptr_t)thread_kernel_selftest_entry) != 0)
            return -121;

        invalid_cleanup_probe.state = PROS_THREAD_RUNNING;
        invalid_cleanup_probe.wait_kind = PROS_THREAD_WAIT_NONE;
        invalid_cleanup_probe.wait_channel = 0;
        invalid_cleanup_probe.wait_ops = 0;
        invalid_cleanup_probe.wait_registration_pins = 0u;
        invalid_cleanup_probe.wait_pin_kind = PROS_THREAD_WAIT_NONE;
        invalid_cleanup_probe.wait_pin_owner = 0;
        invalid_cleanup_probe.blocked_syscall = 0x77u;
        invalid_cleanup_probe.interrupt_frame =
            &invalid_cleanup_probe.user_interrupt_frame_storage;
        invalid_cleanup_probe.interrupt_frame_kind =
            PROS_INTERRUPT_FRAME_USER;
        invalid_cleanup_probe.continuation_kind =
            PROS_THREAD_CONTINUATION_INTERRUPT_FRAME;
        invalid_cleanup_probe.user_interrupt_frame_storage =
            (struct pros_interrupt_frame){0};
        invalid_cleanup_probe.user_interrupt_frame_storage.rip = 0x2000u;
        invalid_cleanup_probe.user_interrupt_frame_storage.cs = 0x08u;
        invalid_cleanup_probe.user_interrupt_frame_storage.rflags = 0x202u;
        invalid_cleanup_probe.user_interrupt_frame_storage.user_rsp =
            0x70000000u;
        invalid_cleanup_probe.user_interrupt_frame_storage.user_ss = 0x23u;

        thread_wait_owner_test_lock_depth = 0u;
        thread_wait_owner_test_max_lock_depth = 0u;
        thread_wait_owner_test_detach_calls = 0u;
        thread_wait_owner_test_fail_detach = 1u;
        thread_wait_owner_test_release_calls = 0u;
        thread_wait_owner_test_release_state_ok = 1u;
        /* Multi-owner links release one at a time; inspect the final
         * registration after the complete drain rather than in each callback. */
        thread_wait_owner_test_release_registration = 0;
        thread_wait_owner_test_release_expected_state =
            PROS_WAIT_REGISTRATION_RETIRED;
        thread_wait_owner_test_release_expected_links = 0u;
        thread_wait_owner_test_recheck_ready = 0u;

        if (thread_wait_registration_begin_coordinated(
                &invalid_cleanup_probe, 2u) != 0 ||
            thread_wait_registration_publish_link_with_ops(
                &invalid_cleanup_probe, PROS_THREAD_WAIT_EVENT,
                &first_owner, &thread_wait_primary_test_ops,
                &first_release) != 0 ||
            thread_wait_registration_publish_link_with_ops(
                &invalid_cleanup_probe, PROS_THREAD_WAIT_EVENT,
                &second_owner, &thread_wait_primary_test_ops,
                &second_release) != 0 ||
            thread_wait_registration_arm_and_block_coordinated(
                &invalid_cleanup_probe) != 0 ||
            invalid_cleanup_probe.state != PROS_THREAD_BLOCKED ||
            thread_interrupt_frame_valid(
                &invalid_cleanup_probe.user_interrupt_frame_storage,
                PROS_INTERRUPT_FRAME_USER))
            return -122;

        if (thread_invalid_frame_cleanup(&invalid_cleanup_probe) == 0 ||
            invalid_cleanup_probe.state != PROS_THREAD_BLOCKED ||
            invalid_cleanup_probe.wait_registration.link_count != 2u ||
            invalid_cleanup_probe.wait_registration_pins != 2u ||
            thread_wait_owner_test_release_calls != 0u ||
            invalid_cleanup_probe.interrupt_frame !=
                &invalid_cleanup_probe.user_interrupt_frame_storage ||
            pros_wait_coordinator_read(
                &invalid_cleanup_probe.wait_registration.coordinator,
                invalid_cleanup_probe.wait_generation,
                &coordinator_state, &coordinator_outcome,
                &coordinator_winner) != 0 ||
            coordinator_state != PROS_WAIT_COORDINATOR_DRAINING ||
            coordinator_outcome != PROS_WAIT_OUTCOME_CANCELLED ||
            coordinator_winner != PROS_WAIT_WINNER_NONE)
            return -123;

        if (thread_invalid_frame_cleanup(&invalid_cleanup_probe) != 0 ||
            invalid_cleanup_probe.state != PROS_THREAD_DEAD ||
            invalid_cleanup_probe.wait_kind != PROS_THREAD_WAIT_NONE ||
            invalid_cleanup_probe.wait_channel ||
            invalid_cleanup_probe.wait_ops ||
            invalid_cleanup_probe.wait_registration_pins != 0u ||
            invalid_cleanup_probe.blocked_syscall != 0u ||
            invalid_cleanup_probe.interrupt_frame ||
            invalid_cleanup_probe.interrupt_frame_kind !=
                PROS_INTERRUPT_FRAME_NONE ||
            invalid_cleanup_probe.continuation_kind !=
                PROS_THREAD_CONTINUATION_NONE ||
            !pros_wait_registration_idle(
                &invalid_cleanup_probe.wait_registration) ||
            thread_wait_owner_test_detach_calls != 3u ||
            thread_wait_owner_test_release_calls != 2u ||
            thread_wait_owner_test_lock_depth != 0u ||
            thread_wait_owner_test_max_lock_depth != 1u ||
            !thread_wait_owner_test_release_state_ok ||
            thread_is_queued(&invalid_cleanup_probe) ||
            thread_reap_kernel(&invalid_cleanup_probe) != 0)
            return -124;

        thread_wait_owner_test_release_registration = 0;

        /*
         * A malformed continuation can arrive before the first owner link
         * is published. The empty ARMING transaction must still retire
         * cleanly without inventing an owner reference or queue entry; the
         * invalid-frame cleanup helper owns this rollback end to end.
         */
        static struct pros_thread empty_arm_cleanup_probe;
        if (empty_arm_cleanup_probe.registry_next ||
            empty_arm_cleanup_probe.kernel_stack_base ||
            thread_init_kernel(&empty_arm_cleanup_probe, UINT64_MAX - 5u,
                (uint64_t)(uintptr_t)thread_kernel_selftest_entry) != 0)
            return -125;
        empty_arm_cleanup_probe.state = PROS_THREAD_RUNNING;
        empty_arm_cleanup_probe.interrupt_frame =
            &empty_arm_cleanup_probe.user_interrupt_frame_storage;
        empty_arm_cleanup_probe.interrupt_frame_kind =
            PROS_INTERRUPT_FRAME_USER;
        empty_arm_cleanup_probe.continuation_kind =
            PROS_THREAD_CONTINUATION_INTERRUPT_FRAME;
        empty_arm_cleanup_probe.user_interrupt_frame_storage =
            (struct pros_interrupt_frame){0};
        empty_arm_cleanup_probe.user_interrupt_frame_storage.cs = 0x08u;
        empty_arm_cleanup_probe.user_interrupt_frame_storage.user_ss = 0x23u;
        empty_arm_cleanup_probe.user_interrupt_frame_storage.user_rsp =
            0x70000000u;
        if (thread_wait_registration_begin_coordinated(
                &empty_arm_cleanup_probe, 1u) != 0 ||
            thread_invalid_frame_cleanup(&empty_arm_cleanup_probe) != 0 ||
            !pros_wait_registration_idle(
                &empty_arm_cleanup_probe.wait_registration) ||
            empty_arm_cleanup_probe.state != PROS_THREAD_DEAD ||
            empty_arm_cleanup_probe.interrupt_frame ||
            thread_reap_kernel(&empty_arm_cleanup_probe) != 0)
            return -126;
    }

    /*
     * Process teardown must cancel a coordinator-bound multi-owner wait as
     * one transaction before publishing DEAD. This regression uses two
     * independent owner locks and proves both links/references are drained.
     */
    {
        static struct pros_thread termination_probe;
        struct pros_process termination_process = {0};
        uint32_t first_owner = 0xE1u;
        uint32_t second_owner = 0xE2u;
        struct pros_wait_owner_release first_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };
        struct pros_wait_owner_release second_release = {
            0, 0, PROS_THREAD_WAIT_NONE, PROS_WAIT_OWNER_RELEASE_EMPTY
        };

        if (termination_probe.registry_next ||
            termination_probe.kernel_stack_base ||
            thread_init_kernel(&termination_probe, UINT64_MAX - 6u,
                (uint64_t)(uintptr_t)thread_kernel_selftest_entry) != 0)
            return -127;

        termination_probe.state = PROS_THREAD_RUNNING;
        thread_wait_owner_test_lock_depth = 0u;
        thread_wait_owner_test_max_lock_depth = 0u;
        thread_wait_owner_test_detach_calls = 0u;
        thread_wait_owner_test_fail_detach = 0u;
        thread_wait_owner_test_release_calls = 0u;
        thread_wait_owner_test_release_state_ok = 1u;
        thread_wait_owner_test_release_registration =
            &termination_probe.wait_registration;
        /* Accept the expected ACTIVE->RETIRED state progression as each
         * independent owner reference is released during the drain. */
        thread_wait_owner_test_release_expected_state = UINT32_MAX;
        thread_wait_owner_test_release_expected_links = 0u;

        if (thread_wait_registration_begin_coordinated(
                &termination_probe, 2u) != 0 ||
            thread_wait_registration_publish_link_with_ops(
                &termination_probe, PROS_THREAD_WAIT_EVENT, &first_owner,
                &thread_wait_primary_test_ops, &first_release) != 0 ||
            thread_wait_registration_publish_link_with_ops(
                &termination_probe, 4u, &second_owner,
                &thread_wait_owner_test_ops, &second_release) != 0 ||
            thread_wait_registration_arm_and_block_coordinated(
                &termination_probe) != 0 ||
            termination_probe.state != PROS_THREAD_BLOCKED)
            return -128;

        /* The synthetic kernel thread becomes a member of this process only
         * after its valid wait is armed; the process object is local to test. */
        termination_probe.process = &termination_process;
        uint32_t termination_state = PROS_WAIT_COORDINATOR_EMPTY;
        uint32_t termination_outcome = PROS_WAIT_OUTCOME_NONE;
        /* Force the first owner detach to fail so retryability is exercised. */
        thread_wait_owner_test_fail_detach = 1u;
        if (thread_process_termination_preflight(&termination_process) != 0 ||
            thread_terminate_process(&termination_process) == 0 ||
            termination_probe.state != PROS_THREAD_BLOCKED ||
            termination_probe.wait_registration.link_count != 2u ||
            termination_probe.wait_registration_pins != 2u ||
            thread_wait_owner_test_release_calls != 0u ||
            pros_wait_coordinator_read(
                &termination_probe.wait_registration.coordinator,
                termination_probe.wait_generation, &termination_state,
                &termination_outcome, 0) != 0 ||
            termination_state != PROS_WAIT_COORDINATOR_DRAINING ||
            termination_outcome != PROS_WAIT_OUTCOME_CANCELLED)
            return -129;

        /* The same process teardown must retry the preserved DRAINING links. */
        if (thread_terminate_process(&termination_process) != 0)
            return -131;
        if (termination_probe.state != PROS_THREAD_DEAD)
            return -132;
        if (termination_probe.wait_registration_pins != 0u)
            return -133;
        if (!pros_wait_registration_idle(
                &termination_probe.wait_registration))
            return -134;
        if (thread_wait_owner_test_detach_calls != 3u)
            return -135;
        if (thread_wait_owner_test_release_calls != 2u)
            return -136;
        if (thread_wait_owner_test_lock_depth != 0u)
            return -137;
        if (thread_wait_owner_test_max_lock_depth != 1u)
            return -138;
        if (!thread_wait_owner_test_release_state_ok)
            return -139;

        termination_probe.process = 0;
        thread_wait_owner_test_release_registration = 0;
        if (thread_reap_kernel(&termination_probe) != 0)
            return -130;
    }

    return thread_windows_teb_selftest();
}

uint64_t thread_runnable_count(void) {
    uint64_t count = 0;
    for (struct pros_thread *thread = thread_registry; thread; thread = thread->registry_next)
        if (thread_process_runnable(thread) &&
            (thread->state == PROS_THREAD_READY || thread->state == PROS_THREAD_RUNNING))
            ++count;
    return count;
}

uint64_t thread_blocked_count(void) {
    uint64_t count = 0;
    for (struct pros_thread *thread = thread_registry; thread; thread = thread->registry_next)
        if (thread->state == PROS_THREAD_BLOCKED)
            ++count;
    return count;
}

uint64_t thread_dead_count(void) {
    uint64_t count = 0;
    for (struct pros_thread *thread = thread_registry; thread; thread = thread->registry_next)
        if (thread->state == PROS_THREAD_DEAD)
            ++count;
    return count;
}

int thread_has_runnable(void) {
    uint64_t irq_flags = thread_irq_save();
    int runnable = 0;

    for (struct pros_thread *thread = runq_head;
         thread; thread = thread->next) {
        if (thread_process_runnable(thread)) {
            runnable = 1;
            break;
        }
    }
    thread_irq_restore(irq_flags);
    return runnable;
}

int thread_schedule_preempt(void) {
    struct pros_thread *prev = current_thread;
    if (thread_schedule() != 0) return -1;
    if (prev && prev != current_thread)
        thread_context_switch(prev, current_thread);
    return 0;
}
