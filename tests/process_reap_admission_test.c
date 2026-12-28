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
static _Atomic int fail_next_thread_reap;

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
    return atomic_exchange_explicit(&fail_next_thread_reap, 0,
                                    memory_order_acq_rel) ? -1 : 0;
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


struct remote_exit_context {
    struct pros_process *process;
};

static void *remote_cpu_release_worker(void *opaque)
{
    struct remote_exit_context *context = opaque;
    struct pros_process *process = context->process;

    for (uint32_t spins = 0u; spins < 10000000u; ++spins) {
        if (__atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) ==
            PROS_PROCESS_REAP_ACTIVE)
            break;
        sched_yield();
        if (spins == 9999999u)
            return (void *)(uintptr_t)1u;
    }

    if (process_test_set_remote_current(0u, 0) != 0)
        return (void *)(uintptr_t)2u;
    /* Keep one remote CPU pin alive briefly: exit must not publish ZOMBIE. */
    for (uint32_t spins = 0u; spins < 2000u; ++spins)
        sched_yield();
    if (process_state(process) == PROS_PROCESS_ZOMBIE ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) !=
            PROS_PROCESS_REAP_ACTIVE)
        return (void *)(uintptr_t)3u;
    if (process_test_set_remote_current(1u, 0) != 0)
        return (void *)(uintptr_t)4u;
    return 0;
}

int main(void)
{
    struct pros_process child_external;
    struct pros_process child_gate;
    struct pros_process child_race;
    struct pros_process child_remote;
    struct pros_process child_timeout;
    struct pros_process duplicate_storage;
    struct pros_process *retained;
    pthread_t claim_thread;
    pthread_t lookup_thread;
    pthread_t remote_release_thread;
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
     * Two remote AP slots own the child address space while the BSP runs the
     * parent. process_exit must close admission, terminate its threads, and
     * wait for both remote CPU references rather than rejecting multi-CPU use.
     */
    if (setup_child(&child_remote, 2004u) != 0)
        return 1;
    process_set_current(&child_remote);
    if (process_test_set_remote_current(0u, &child_remote) != 0 ||
        process_test_set_remote_current(1u, &child_remote) != 0 ||
        __atomic_load_n(&child_remote.object.refcount, __ATOMIC_ACQUIRE) != 4u)
        return 1;
    process_set_current(&parent_process);
    if (process_current() != &parent_process ||
        __atomic_load_n(&child_remote.object.refcount, __ATOMIC_ACQUIRE) != 3u)
        return 1;

    struct remote_exit_context remote_context = { .process = &child_remote };
    void *remote_worker_result = 0;
    if (pthread_create(&remote_release_thread, 0,
                       remote_cpu_release_worker, &remote_context) != 0)
        return 1;
    int remote_exit_rc = process_exit(&child_remote, 99);
    int remote_join_rc = pthread_join(remote_release_thread, &remote_worker_result);
    if (remote_exit_rc != 0 || remote_join_rc != 0 ||
        remote_worker_result != 0 ||
        process_state(&child_remote) != PROS_PROCESS_ZOMBIE ||
        __atomic_load_n(&child_remote.reaping, __ATOMIC_ACQUIRE) !=
            PROS_PROCESS_REAP_IDLE ||
        __atomic_load_n(&child_remote.object.refcount, __ATOMIC_ACQUIRE) != 1u) {
        fprintf(stderr, "multi-CPU process exit did not wait for AP quiescence\n");
        return 1;
    }
    observed = -1;
    if (process_wait(&parent_process, 2004u, &observed) != 0 ||
        observed != 99 || child_remote.address_space.root != 0) {
        fprintf(stderr, "process reap after remote CPU release failed\n");
        return 1;
    }

    /*
     * A bounded timeout must leave the process non-runnable and explicitly
     * retryable. Once the last remote CPU drops its reference, a later exit
     * request resumes teardown without losing or double-releasing ownership.
     */
    if (setup_child(&child_timeout, 2005u) != 0 ||
        process_test_set_remote_current(2u, &child_timeout) != 0)
        return 1;
    if (process_exit(&child_timeout, 100) == 0 ||
        process_state(&child_timeout) != PROS_PROCESS_READY ||
        __atomic_load_n(&child_timeout.reaping, __ATOMIC_ACQUIRE) !=
            PROS_PROCESS_REAP_RETRYABLE ||
        __atomic_load_n(&child_timeout.object.refcount, __ATOMIC_ACQUIRE) != 2u) {
        fprintf(stderr, "timed-out process exit did not remain retryably quarantined\n");
        return 1;
    }
    if (process_test_set_remote_current(2u, 0) != 0 ||
        process_exit(&child_timeout, 100) != 0 ||
        process_state(&child_timeout) != PROS_PROCESS_ZOMBIE ||
        __atomic_load_n(&child_timeout.reaping, __ATOMIC_ACQUIRE) !=
            PROS_PROCESS_REAP_IDLE ||
        process_wait(&parent_process, 2005u, &observed) != 0 ||
        observed != 100 || child_timeout.address_space.root != 0) {
        fprintf(stderr, "retry after remote CPU quiescence timeout failed\n");
        return 1;
    }

    if (process_current() != &parent_process ||
        __atomic_load_n(&parent_process.object.refcount, __ATOMIC_ACQUIRE) != 2u)
        return 1;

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
    observed = -1;
    retained = process_lookup_retain(2001u);
    if (!retained || process_wait(&parent_process, 2001u, &observed) != -3 ||
        observed != -1) {
        fprintf(stderr, "external retained lookup did not block reap\\n");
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
    /*
     * A failed thread-stack reap preflight must happen before handle/address
     * space destruction. The ZOMBIE remains intact and a later wait retries.
     */
    uintptr_t child_gate_root = (uintptr_t)child_gate.address_space.root;
    atomic_store_explicit(&fail_next_thread_reap, 1, memory_order_release);
    observed = -1;
    if (process_wait(&parent_process, 2002u, &observed) != -3 ||
        observed != -1 ||
        process_state(&child_gate) != PROS_PROCESS_ZOMBIE ||
        __atomic_load_n(&child_gate.reaping, __ATOMIC_ACQUIRE) != 0u ||
        (uintptr_t)child_gate.address_space.root != child_gate_root ||
        __atomic_load_n(&child_gate.object.refcount, __ATOMIC_ACQUIRE) != 1u) {
        fprintf(stderr, "failed thread reap changed zombie resources or ownership\n");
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

    /* Retire the BSP current-process pin before final registry unlink. */
    process_set_current(0);
    if (process_current() != 0 ||
        __atomic_load_n(&parent_process.object.refcount, __ATOMIC_ACQUIRE) != 1u)
        return 1;

    /* No child remains; release all process resources before final unlink. */
    if (handle_table_close_all(&parent_process.handles) != 0 ||
        address_space_destroy(&parent_process.address_space) != 0 ||
        process_set_state(&parent_process, PROS_PROCESS_DEAD) != 0 ||
        process_unregister(&parent_process) != 0)
        return 1;

    if (atomic_load_explicit(&terminate_calls, memory_order_acquire) != 6u ||
        atomic_load_explicit(&reap_calls, memory_order_acquire) != 7u ||
        atomic_load_explicit(&destroy_calls, memory_order_acquire) != 6u) {
        fprintf(stderr, "resource teardown accounting mismatch\n");
        return 1;
    }

    printf("process registry/reap admission tests passed\n");
    return 0;
}
