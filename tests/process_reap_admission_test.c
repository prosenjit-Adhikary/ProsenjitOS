#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include "process.h"

static struct pros_process parent_process;
static _Atomic uint32_t terminate_blocked;
static _Atomic uint32_t terminate_entered;
static _Atomic uint32_t terminate_release;
static _Atomic uint32_t terminate_calls;
static _Atomic uint32_t reap_calls;
static _Atomic uint32_t destroy_calls;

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
    if (atomic_load_explicit(&terminate_blocked, memory_order_acquire)) {
        atomic_store_explicit(&terminate_entered, 1u, memory_order_release);
        while (!atomic_load_explicit(&terminate_release, memory_order_acquire))
            sched_yield();
    }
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

static int reap_child(struct pros_process *child, uint64_t pid,
                      int32_t exit_code)
{
    int32_t observed = -1;
    if (process_exit(child, exit_code) != 0)
        return -1;
    if (process_wait(&parent_process, pid, &observed) != 0 ||
        observed != exit_code ||
        process_lookup_retain(pid) != 0)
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

static void *exit_worker(void *unused)
{
    (void)unused;
    atomic_store_explicit(&claim_result,
                          process_exit(race_child, 77),
                          memory_order_release);
    return 0;
}

int main(void)
{
    struct pros_process child_external;
    struct pros_process child_gate;
    struct pros_process child_race;
    struct pros_process *retained;
    pthread_t claim_thread;
    pthread_t lookup_thread;
    pthread_t exit_thread;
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

    /* An independent lookup reference must prevent an exclusive reap claim. */
    if (setup_child(&child_external, 2001u) != 0 ||
        process_exit(&child_external, 42) != 0)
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
     * Hold an attachment pin while exit owns the gate. The commit phase must
     * reject the attach even though the process object remains referenced.
     */
    if (setup_child(&child_gate, 2002u) != 0 ||
        process_thread_attach_begin(&child_gate) != 0)
        return 1;
    race_child = &child_gate;
    atomic_store(&terminate_blocked, 1u);
    atomic_store(&terminate_entered, 0u);
    atomic_store(&terminate_release, 0u);
    if (pthread_create(&exit_thread, 0, exit_worker, 0) != 0)
        return 1;
    for (uint64_t budget = 0u;
         budget < 10000000u &&
         !atomic_load_explicit(&terminate_entered, memory_order_acquire);
         ++budget)
        sched_yield();
    if (!atomic_load_explicit(&terminate_entered, memory_order_acquire)) {
        atomic_store(&terminate_release, 1u);
        (void)pthread_join(exit_thread, 0);
        fprintf(stderr, "exit did not reach the reaping gate\n");
        return 1;
    }
    uint64_t attach_flags = 0u;
    if (process_thread_attach_lock(&child_gate, &attach_flags) == 0) {
        process_thread_attach_unlock(attach_flags);
        atomic_store(&terminate_release, 1u);
        (void)pthread_join(exit_thread, 0);
        fprintf(stderr, "thread attach passed while reap owned the gate\n");
        return 1;
    }
    atomic_store_explicit(&terminate_release, 1u, memory_order_release);
    if (pthread_join(exit_thread, 0) != 0 ||
        atomic_load_explicit(&claim_result, memory_order_acquire) != 0) {
        fprintf(stderr, "process exit gate worker failed\n");
        return 1;
    }
    atomic_store(&terminate_blocked, 0u);
    (void)object_release(&child_gate.object);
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
    if (pthread_create(&claim_thread, 0, claim_worker, 0) != 0 ||
        wait_for_waiters(1u) != 0 ||
        pthread_create(&lookup_thread, 0, lookup_worker, 0) != 0 ||
        wait_for_waiters(2u) != 0) {
        process_test_registry_unlock(registry_flags);
        fprintf(stderr, "registry race worker admission failed\n");
        return 1;
    }
    process_test_registry_unlock(registry_flags);

    if (pthread_join(claim_thread, 0) != 0 ||
        pthread_join(lookup_thread, 0) != 0 ||
        atomic_load_explicit(&claim_result, memory_order_acquire) != 0 ||
        atomic_load_explicit(&lookup_result, memory_order_acquire) != 1) {
        fprintf(stderr, "lookup observed a process after reap claim\n");
        return 1;
    }
    process_test_reap_unclaim(&child_race);
    (void)object_release(&retained->object);
    observed = -1;
    if (process_wait(&parent_process, 2003u, &observed) != 0 ||
        observed != 88)
        return 1;

    /* No child remains; release all process resources before final unlink. */
    if (handle_table_close_all(&parent_process.handles) != 0 ||
        address_space_destroy(&parent_process.address_space) != 0 ||
        process_set_state(&parent_process, PROS_PROCESS_DEAD) != 0 ||
        process_unregister(&parent_process) != 0)
        return 1;

    if (atomic_load_explicit(&terminate_calls, memory_order_acquire) != 3u ||
        atomic_load_explicit(&reap_calls, memory_order_acquire) != 4u ||
        atomic_load_explicit(&destroy_calls, memory_order_acquire) != 4u) {
        fprintf(stderr, "resource teardown accounting mismatch\n");
        return 1;
    }

    printf("process registry/reap admission tests passed\n");
    return 0;
}
