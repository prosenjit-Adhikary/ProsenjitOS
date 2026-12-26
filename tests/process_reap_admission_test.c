#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include "process.h"
#include <string.h>

static struct pros_process parent_process;
static _Atomic uint32_t terminate_calls;
static _Atomic uint32_t reap_calls;
static _Atomic uint32_t destroy_calls;

static _Atomic int create_hook_entered;
static _Atomic int create_hook_release;
static _Atomic int concurrent_create_first_result;
static _Atomic int concurrent_create_second_result;
static struct pros_process concurrent_storage;

static void pause_after_process_create_reservation(void *storage)
{
    int expected = 0;
    if (storage != &concurrent_storage)
        return;
    if (atomic_compare_exchange_strong_explicit(
            &create_hook_entered, &expected, 1,
            memory_order_acq_rel, memory_order_acquire)) {
        while (!atomic_load_explicit(&create_hook_release, memory_order_acquire))
            sched_yield();
    }
}

static void *concurrent_create_first_worker(void *unused)
{
    (void)unused;
    atomic_store_explicit(&concurrent_create_first_result,
        process_create(&parent_process, &concurrent_storage, 2004u,
                       PROS_SECURITY_LIMITED), memory_order_release);
    return 0;
}

static void *concurrent_create_second_worker(void *unused)
{
    (void)unused;
    atomic_store_explicit(&concurrent_create_second_result,
        process_create(&parent_process, &concurrent_storage, 2004u,
                       PROS_SECURITY_LIMITED), memory_order_release);
    return 0;
}


static _Atomic int claim_result;
static _Atomic int lookup_result;
static struct pros_process *race_parent;
static struct pros_process *race_child;
static uint64_t race_pid;

int paging_switch_kernel(void)
{
    return 0;
}

int address_space_create(struct pros_address_space *space)
{
    if (!space)
        return -1;
    space->root = (uint64_t *)(uintptr_t)0x1000u;
    space->owned_pages = 0;
    space->pending_unmaps = 0;
    space->active_cpu_mask = 0u;
    return 0;
}

int address_space_destroy(struct pros_address_space *space)
{
    if (!space || !space->root)
        return -1;
    space->root = 0;
    atomic_fetch_add_explicit(&destroy_calls, 1u, memory_order_relaxed);
    return 0;
}

int thread_process_has_live(const struct pros_process *process)
{
    (void)process;
    return 0;
}

int thread_process_is_current(const struct pros_process *process)
{
    (void)process;
    return 0;
}

int thread_process_reapable(const struct pros_process *process)
{
    (void)process;
    return 1;
}

int thread_terminate_process(struct pros_process *process)
{
    (void)process;
    atomic_fetch_add_explicit(&terminate_calls, 1u, memory_order_relaxed);
    return 0;
}

int thread_reap_process(struct pros_process *process)
{
    (void)process;
    atomic_fetch_add_explicit(&reap_calls, 1u, memory_order_relaxed);
    return 0;
}

int pros_security_monitor_clear(uint64_t pid)
{
    (void)pid;
    return 0;
}

static int wait_for_waiters(uint32_t count)
{
    for (uint64_t budget = 0u; budget < 10000000u; ++budget) {
        if (process_test_registry_lock_waiters() >= count)
            return 0;
        sched_yield();
    }
    return -1;
}

static int setup_parent(void)
{
    if (process_manager_init() != 0 ||
        process_init(&parent_process, 2000u, PROS_SECURITY_SUPER) != 0 ||
        process_set_state(&parent_process, PROS_PROCESS_READY) != 0 ||
        process_register(&parent_process) != 0)
        return -1;
    return 0;
}

static int setup_child(struct pros_process *child, uint64_t pid)
{
    if (process_create(&parent_process, child, pid,
                       PROS_SECURITY_LIMITED) != 0)
        return -1;
    return 0;
}

static void *claim_worker(void *unused)
{
    (void)unused;
    atomic_store_explicit(&claim_result,
                          process_test_reap_claim(race_parent, race_child),
                          memory_order_release);
    return 0;
}

static void *lookup_worker(void *unused)
{
    (void)unused;
    struct pros_process *result = process_lookup_retain(race_pid);
    if (result) {
        (void)object_release(&result->object);
        atomic_store_explicit(&lookup_result, 0, memory_order_release);
    } else {
        atomic_store_explicit(&lookup_result, 1, memory_order_release);
    }
    return 0;
}

int main(void)
{
    struct pros_process child_external;
    struct pros_process child_gate;
    struct pros_process child_race;
    struct pros_process duplicate_storage;
    struct pros_process *retained;
    pthread_t claim_thread;
    pthread_t lookup_thread;
    int32_t observed = -1;

    if (setup_parent() != 0) {
        fprintf(stderr, "process registry setup failed\n");
        return 1;
    }

    /* The CPU-current slot and explicit current lookup each own a reference. */
    process_set_current(&parent_process);
    retained = process_current_retain();
    if (!retained || retained != &parent_process ||
        __atomic_load_n(&parent_process.object.refcount, __ATOMIC_ACQUIRE) != 3u) {
        fprintf(stderr, "current-process pin accounting failed\n");
        return 1;
    }
    (void)object_release(&retained->object);
    process_set_current(0);
    if (__atomic_load_n(&parent_process.object.refcount, __ATOMIC_ACQUIRE) != 1u) {
        fprintf(stderr, "current-process pin was not retired\n");
        return 1;
    }

    /*
     * Duplicate creation must be rejected before process_init() touches
     * caller storage. A live registry node must retain its parent, PID,
     * address space and ownership reference after the rejected attempt.
     */
    if (setup_child(&child_external, 2001u) != 0)
        return 1;
    uintptr_t child_root = (uintptr_t)child_external.address_space.root;
    if (process_create(&parent_process, &child_external, 2001u,
                       PROS_SECURITY_LIMITED) == 0 ||
        child_external.pid != 2001u ||
        child_external.parent != &parent_process ||
        child_external.parent_pid != parent_process.pid ||
        (uintptr_t)child_external.address_space.root != child_root ||
        __atomic_load_n(&child_external.object.type, __ATOMIC_ACQUIRE) !=
            PROS_OBJECT_PROCESS ||
        __atomic_load_n(&child_external.object.refcount, __ATOMIC_ACQUIRE) != 1u ||
        process_lookup(2001u) != &child_external) {
        fprintf(stderr, "duplicate live-storage create damaged registry node\\n");
        return 1;
    }

    memset(&duplicate_storage, 0, sizeof(duplicate_storage));
    duplicate_storage.pid = 0xBAD0u;
    duplicate_storage.object.type = PROS_OBJECT_NONE;
    duplicate_storage.object.refcount = 0x55u;
    duplicate_storage.address_space.root = (uint64_t *)(uintptr_t)0x3000u;
    if (process_create(&parent_process, &duplicate_storage, 2001u,
                       PROS_SECURITY_LIMITED) == 0 ||
        duplicate_storage.pid != 0xBAD0u ||
        duplicate_storage.object.type != PROS_OBJECT_NONE ||
        duplicate_storage.object.refcount != 0x55u ||
        duplicate_storage.address_space.root != (uint64_t *)(uintptr_t)0x3000u) {
        fprintf(stderr, "duplicate PID create modified caller storage\\n");
        return 1;
    }

    if (process_exit(&child_external, 42) != 0)
        return 1;
    retained = process_lookup_retain(2001u);
    if (!retained || process_wait(&parent_process, 2001u, &observed) != -3 ||
        observed != -1) {
        fprintf(stderr, "external retained lookup did not block reap\n");
        return 1;
    }
    (void)object_release(&retained->object);
    if (process_wait(&parent_process, 2001u, &observed) != 0 ||
        observed != 42 || process_lookup_retain(2001u) != 0) {
        fprintf(stderr, "retry after external pin release failed\n");
        return 1;
    }

    /*
     * An in-flight process-thread attachment holds an object pin. Exit must
     * refuse to seal/reap while that pin exists; the attachment may then
     * commit, release its temporary pin, and exit can safely proceed.
     */
    if (setup_child(&child_gate, 2002u) != 0 ||
        process_thread_attach_begin(&child_gate) != 0)
        return 1;
    if (process_exit(&child_gate, 77) == 0) {
        fprintf(stderr, "process exit raced an in-flight thread attachment\\n");
        return 1;
    }
    uint64_t attach_flags = 0u;
    if (process_thread_attach_lock(&child_gate, &attach_flags) != 0) {
        fprintf(stderr, "thread attach commit failed without competing reap\\n");
        return 1;
    }
    process_thread_attach_unlock(attach_flags);
    (void)object_release(&child_gate.object);
    if (process_exit(&child_gate, 77) != 0) {
        fprintf(stderr, "process exit failed after attachment released its pin\\n");
        return 1;
    }
    observed = -1;
    if (process_wait(&parent_process, 2002u, &observed) != 0 ||
        observed != 77)
        return 1;

    /*
     * Ticket order is deterministic: the claim waiter is queued first and
     * must publish reaping before the later retained lookup can enter.
     */
    if (setup_child(&child_race, 2003u) != 0 ||
        process_exit(&child_race, 88) != 0)
        return 1;
    retained = process_lookup_retain(2003u);
    if (!retained)
        return 1;
    race_parent = &parent_process;
    race_child = &child_race;
    race_pid = 2003u;
    atomic_store(&claim_result, -99);
    atomic_store(&lookup_result, -99);

    uint64_t registry_flags = process_test_registry_lock();
    /* The held owner ticket is included in next-owner, so wait for 2/3. */
    if (pthread_create(&claim_thread, 0, claim_worker, 0) != 0 ||
        wait_for_waiters(2u) != 0 ||
        pthread_create(&lookup_thread, 0, lookup_worker, 0) != 0 ||
        wait_for_waiters(3u) != 0) {
        process_test_registry_unlock(registry_flags);
        fprintf(stderr, "registry race worker admission failed\n");
        return 1;
    }
    process_test_registry_unlock(registry_flags);

    int claim_join_rc = pthread_join(claim_thread, 0);
    int lookup_join_rc = pthread_join(lookup_thread, 0);
    int observed_claim = atomic_load_explicit(&claim_result, memory_order_acquire);
    int observed_lookup = atomic_load_explicit(&lookup_result, memory_order_acquire);
    if (claim_join_rc != 0 || lookup_join_rc != 0 ||
        observed_claim != 0 || observed_lookup != 1) {
        fprintf(stderr,
                "registry race results: claim_join=%d lookup_join=%d claim=%d lookup=%d refs=%u state=%u reaping=%u parent_state=%u\\n",
                claim_join_rc, lookup_join_rc, observed_claim, observed_lookup,
                __atomic_load_n(&child_race.object.refcount, __ATOMIC_ACQUIRE),
                __atomic_load_n(&child_race.state, __ATOMIC_ACQUIRE),
                __atomic_load_n(&child_race.reaping, __ATOMIC_ACQUIRE),
                __atomic_load_n(&parent_process.state, __ATOMIC_ACQUIRE));
        return 1;
    }
    process_test_reap_unclaim(&child_race);
    (void)object_release(&retained->object);
    observed = -1;
    if (process_wait(&parent_process, 2003u, &observed) != 0 ||
        observed != 88)
        return 1;

    /*
     * Hold the winning constructor immediately after it reserves storage/PID.
     * A second creator targeting the same storage must fail before memset or
     * address-space construction can touch the in-flight object.
     */
    atomic_store(&create_hook_entered, 0);
    atomic_store(&create_hook_release, 0);
    atomic_store(&concurrent_create_first_result, -99);
    atomic_store(&concurrent_create_second_result, -99);
    process_test_set_create_hook(pause_after_process_create_reservation);
    pthread_t create_first_thread;
    pthread_t create_second_thread;
    if (pthread_create(&create_first_thread, 0,
                       concurrent_create_first_worker, 0) != 0)
        return 1;
    for (uint64_t budget = 0u; budget < 10000000u; ++budget) {
        if (atomic_load_explicit(&create_hook_entered, memory_order_acquire))
            break;
        sched_yield();
    }
    if (!atomic_load_explicit(&create_hook_entered, memory_order_acquire)) {
        atomic_store_explicit(&create_hook_release, 1, memory_order_release);
        (void)pthread_join(create_first_thread, 0);
        process_test_set_create_hook(0);
        fprintf(stderr, "process create reservation hook was not reached\\n");
        return 1;
    }
    if (pthread_create(&create_second_thread, 0,
                       concurrent_create_second_worker, 0) != 0) {
        atomic_store_explicit(&create_hook_release, 1, memory_order_release);
        (void)pthread_join(create_first_thread, 0);
        process_test_set_create_hook(0);
        return 1;
    }
    int second_create_join = pthread_join(create_second_thread, 0);
    int second_create_result =
        atomic_load_explicit(&concurrent_create_second_result, memory_order_acquire);
    atomic_store_explicit(&create_hook_release, 1, memory_order_release);
    int first_create_join = pthread_join(create_first_thread, 0);
    int first_create_result =
        atomic_load_explicit(&concurrent_create_first_result, memory_order_acquire);
    process_test_set_create_hook(0);
    if (second_create_join != 0 || first_create_join != 0 ||
        second_create_result == 0 || first_create_result != 0 ||
        process_lookup(2004u) != &concurrent_storage) {
        fprintf(stderr,
                "concurrent process create reservation failed: joins=%d/%d results=%d/%d\\n",
                first_create_join, second_create_join,
                first_create_result, second_create_result);
        return 1;
    }
    if (process_exit(&concurrent_storage, 99) != 0 ||
        process_wait(&parent_process, 2004u, &observed) != 0 ||
        observed != 99) {
        fprintf(stderr, "reserved process construction cleanup failed\\n");
        return 1;
    }

    /* No child remains; release all process resources before final unlink. */
    if (handle_table_close_all(&parent_process.handles) != 0 ||
        address_space_destroy(&parent_process.address_space) != 0 ||
        process_set_state(&parent_process, PROS_PROCESS_DEAD) != 0 ||
        process_unregister(&parent_process) != 0)
        return 1;

    if (atomic_load_explicit(&terminate_calls, memory_order_acquire) != 4u ||
        atomic_load_explicit(&reap_calls, memory_order_acquire) != 5u ||
        atomic_load_explicit(&destroy_calls, memory_order_acquire) != 5u) {
        fprintf(stderr, "resource teardown accounting mismatch\n");
        return 1;
    }

    printf("process registry/reap admission tests passed\n");
    return 0;
}
