#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "process.h"
#include "address_space.h"
#include "cpu_local.h"
#include "kernel_cpu.h"
#include "security_monitor.h"
#include "thread.h"
#include "ticket_lock.h"

/*
 * This fixture links the production process.c/object.c admission and
 * unregister functions. It models only the thread registry's publication
 * list; the same process -> thread ticket-lock order used by thread_init()
 * and process_unregister() is exercised by both sides of the race.
 */

static struct pros_cpu_local test_cpu;
static struct pros_thread published_thread;

struct attach_race {
    struct pros_process *process;
    _Atomic uint32_t attach_locked;
    _Atomic uint32_t allow_publish;
    _Atomic uint32_t unregister_started;
    _Atomic int state_result;
    _Atomic int unregister_result;
    _Atomic int attach_result;
};

struct pros_cpu_local *kernel_cpu_current_local(void) {
    return &test_cpu;
}

int paging_switch_kernel(void) {
    return 0;
}

int address_space_cpu_leave(struct pros_address_space *space,
                            uint32_t logical_cpu_id) {
    (void)space;
    (void)logical_cpu_id;
    return 0;
}

/*
 * process_unregister() calls this after all registered threads have been
 * removed. The test is about admission ordering; final thread stack teardown
 * is outside the host fixture's scope.
 */
int __wrap_thread_reap_process(struct pros_process *process) {
    (void)process;
    return 0;
}

int pros_security_monitor_clear(uint64_t pid) {
    (void)pid;
    return 0;
}

static int wait_until_u32(_Atomic uint32_t *value, uint32_t expected,
                          const char *what) {
    for (uint32_t i = 0u; i < 100000000u; ++i) {
        if (atomic_load_explicit(value, memory_order_acquire) == expected)
            return 0;
        sched_yield();
    }
    fprintf(stderr, "timed out waiting for %s\n", what);
    return -1;
}

static int wait_for_registry_contender(void) {
    /*
     * The process attach owner holds ticket 0. The exit worker must obtain
     * ticket 1 before the main thread releases the attach barrier. Reading
     * this test-only counter proves actual lock contention, not just overlap
     * between two pthread start flags.
     */
    for (uint32_t i = 0u; i < 100000000u; ++i) {
        if (process_test_registry_lock_waiters() >= 2u)
            return 0;
        sched_yield();
    }
    fprintf(stderr, "exit worker never queued on production process registry lock\n");
    return -1;
}

static void init_registered_process(struct pros_process *process,
                                     uint64_t pid) {
    memset(process, 0, sizeof(*process));
    object_init(&process->object, PROS_OBJECT_PROCESS);
    process->pid = pid;
    atomic_store_explicit(&process->state, PROS_PROCESS_READY,
                          memory_order_release);
    atomic_store_explicit(&process->reaping, 0u, memory_order_release);
}

static void *attach_worker(void *opaque) {
    struct attach_race *race = (struct attach_race *)opaque;
    uint64_t process_flags = 0u;
    int rc = process_thread_attach_lock(race->process, &process_flags);
    atomic_store_explicit(&race->attach_result, rc, memory_order_release);
    if (rc != 0)
        return (void *)1;

    atomic_store_explicit(&race->attach_locked, 1u, memory_order_release);
    while (atomic_load_explicit(&race->allow_publish,
                                memory_order_acquire) == 0u)
        sched_yield();

    /*
     * This hook uses thread.c's production thread_registry_lock and the same
     * insertion helper called by thread_initialize(). The process gate remains
     * held across the thread-registry publication transaction.
     */
    rc = thread_test_publish_process_attachment(
        race->process, &published_thread, 0xA100u);
    atomic_store_explicit(&race->attach_result, rc, memory_order_release);
    process_thread_attach_unlock(process_flags);
    return rc == 0 ? 0 : (void *)1;
}

static void *exit_and_unregister_worker(void *opaque) {
    struct attach_race *race = (struct attach_race *)opaque;
    while (atomic_load_explicit(&race->attach_locked,
                                memory_order_acquire) == 0u)
        sched_yield();

    atomic_store_explicit(&race->unregister_started, 1u, memory_order_release);

    /*
     * This state transition is the production registry-serialized state
     * change. It must queue behind the in-flight attach transaction.
     */
    int state_rc = process_set_state(race->process, PROS_PROCESS_DEAD);
    atomic_store_explicit(&race->state_result, state_rc, memory_order_release);
    if (state_rc != 0)
        return (void *)1;

    int unregister_rc = process_unregister(race->process);
    atomic_store_explicit(&race->unregister_result, unregister_rc,
                          memory_order_release);
    return 0;
}

static int attach_wins_race(void) {
    struct pros_process process;
    struct attach_race race;
    pthread_t attach_thread, exit_thread;
    void *attach_result = 0, *exit_result = 0;

    init_registered_process(&process, 0xA001u);
    if (process_register(&process) != 0)
        return -1;

    memset(&race, 0, sizeof(race));
    race.process = &process;
    atomic_init(&race.attach_locked, 0u);
    atomic_init(&race.allow_publish, 0u);
    atomic_init(&race.unregister_started, 0u);
    atomic_init(&race.state_result, -99);
    atomic_init(&race.unregister_result, -99);
    atomic_init(&race.attach_result, -99);
    memset(&published_thread, 0, sizeof(published_thread));

    if (pthread_create(&attach_thread, 0, attach_worker, &race) != 0)
        return -2;
    if (wait_until_u32(&race.attach_locked, 1u,
                       "attach transaction to own process registry") != 0)
        return -3;
    if (pthread_create(&exit_thread, 0, exit_and_unregister_worker,
                       &race) != 0)
        return -4;
    if (wait_until_u32(&race.unregister_started, 1u,
                       "exit worker to start") != 0)
        return -5;
    if (wait_for_registry_contender() != 0)
        return -6;

    /* Now release the attach only after the competing operation owns a ticket. */
    atomic_store_explicit(&race.allow_publish, 1u, memory_order_release);
    if (pthread_join(attach_thread, &attach_result) != 0 ||
        pthread_join(exit_thread, &exit_result) != 0 ||
        attach_result != 0 || exit_result != 0)
        return -7;

    if (atomic_load_explicit(&race.attach_result, memory_order_acquire) != 0 ||
        atomic_load_explicit(&race.state_result, memory_order_acquire) != 0 ||
        atomic_load_explicit(&race.unregister_result, memory_order_acquire) == 0 ||
        !thread_process_has_live(&process) ||
        atomic_load_explicit(&process.state, memory_order_acquire) !=
            PROS_PROCESS_DEAD ||
        atomic_load_explicit(&process.object.refcount, memory_order_acquire) != 1u)
        return -8;

    /* The production thread registry entry blocks final unregister. */
    if (process_unregister(&process) == 0 ||
        thread_test_remove_process_attachment(&published_thread) != 0 ||
        thread_process_has_live(&process) ||
        process_unregister(&process) != 0 ||
        atomic_load_explicit(&process.object.refcount, memory_order_acquire) != 0u)
        return -9;
    return 0;
}

static void *unregister_only_worker(void *opaque) {
    struct attach_race *race = (struct attach_race *)opaque;
    atomic_store_explicit(&race->unregister_started, 1u, memory_order_release);
    int rc = process_unregister(race->process);
    atomic_store_explicit(&race->unregister_result, rc, memory_order_release);
    return rc == 0 ? 0 : (void *)1;
}

static void *stale_attach_worker(void *opaque) {
    struct attach_race *race = (struct attach_race *)opaque;
    uint64_t process_flags = 0u;
    int rc = process_thread_attach_lock(race->process, &process_flags);
    atomic_store_explicit(&race->attach_result, rc, memory_order_release);
    if (rc == 0) {
        /* An attach after final unlink is forbidden. */
        process_thread_attach_unlock(process_flags);
        return (void *)1;
    }
    return 0;
}

static int wait_for_registry_tickets(uint32_t expected) {
    for (uint32_t i = 0u; i < 100000000u; ++i) {
        if (process_test_registry_lock_waiters() >= expected)
            return 0;
        sched_yield();
    }
    fprintf(stderr, "timed out waiting for %u process-registry tickets\n",
            expected);
    return -1;
}

static int unregister_wins_race(void) {
    struct pros_process process;
    struct attach_race race;
    pthread_t unregister_thread, attach_thread;
    void *unregister_result = 0, *attach_result = 0;
    uint64_t registry_flags;

    init_registered_process(&process, 0xA002u);
    if (process_register(&process) != 0 ||
        process_set_state(&process, PROS_PROCESS_DEAD) != 0)
        return -1;

    memset(&race, 0, sizeof(race));
    race.process = &process;
    atomic_init(&race.attach_locked, 0u);
    atomic_init(&race.allow_publish, 0u);
    atomic_init(&race.unregister_started, 0u);
    atomic_init(&race.state_result, -99);
    atomic_init(&race.unregister_result, -99);
    atomic_init(&race.attach_result, -99);

    /*
     * Hold the real production process registry ticket lock, then queue
     * unregister first and stale attach second. The queue order is observed
     * through the production ticket counters before the gate is released.
     * Unregister therefore unlinks the exact process before attach admission
     * rechecks membership; the stale stack address must not be published.
     */
    registry_flags = process_test_registry_lock();
    if (pthread_create(&unregister_thread, 0, unregister_only_worker,
                       &race) != 0) {
        process_test_registry_unlock(registry_flags);
        return -2;
    }
    if (wait_until_u32(&race.unregister_started, 1u,
                       "unregister-wins worker to start") != 0 ||
        wait_for_registry_tickets(2u) != 0) {
        process_test_registry_unlock(registry_flags);
        (void)pthread_join(unregister_thread, &unregister_result);
        return -3;
    }
    if (pthread_create(&attach_thread, 0, stale_attach_worker, &race) != 0) {
        process_test_registry_unlock(registry_flags);
        (void)pthread_join(unregister_thread, &unregister_result);
        return -4;
    }
    if (wait_for_registry_tickets(3u) != 0) {
        process_test_registry_unlock(registry_flags);
        (void)pthread_join(unregister_thread, &unregister_result);
        (void)pthread_join(attach_thread, &attach_result);
        return -5;
    }

    process_test_registry_unlock(registry_flags);
    if (pthread_join(unregister_thread, &unregister_result) != 0 ||
        pthread_join(attach_thread, &attach_result) != 0 ||
        unregister_result != 0 || attach_result != 0)
        return -6;

    if (atomic_load_explicit(&race.unregister_result, memory_order_acquire) != 0 ||
        atomic_load_explicit(&race.attach_result, memory_order_acquire) == 0 ||
        atomic_load_explicit(&process.object.refcount, memory_order_acquire) != 0u ||
        process_lookup_retain(process.pid) != 0)
        return -7;
    return 0;
}


struct reap_race {
    struct pros_process *parent;
    struct pros_process *child;
    _Atomic uint32_t lookup_done;
    _Atomic uint32_t claim_done;
    _Atomic uint32_t release_lookup;
    struct pros_process *lookup_result;
    _Atomic int claim_result;
};

static void *reap_lookup_worker(void *opaque) {
    struct reap_race *race = (struct reap_race *)opaque;
    struct pros_process *found = process_lookup_retain(race->child->pid);
    race->lookup_result = found;
    atomic_store_explicit(&race->lookup_done, 1u, memory_order_release);
    if (found) {
        while (atomic_load_explicit(&race->release_lookup,
                                    memory_order_acquire) == 0u)
            sched_yield();
        (void)object_release(&found->object);
    }
    return 0;
}

static void *reap_claim_worker(void *opaque) {
    struct reap_race *race = (struct reap_race *)opaque;
    int rc = process_test_reap_claim(race->parent, race->child);
    atomic_store_explicit(&race->claim_result, rc, memory_order_release);
    atomic_store_explicit(&race->claim_done, 1u, memory_order_release);
    return 0;
}

/*
 * Queue lookup and claim behind the real registry lock in a selected order.
 * Ticket counters prove both pthreads are waiting before the gate opens;
 * no timing sleep is used to infer which operation won.
 */
static int reap_claim_order_race(struct pros_process *parent,
                                 struct pros_process *child,
                                 int claim_first) {
    struct reap_race race;
    pthread_t lookup_thread, claim_thread;
    void *lookup_thread_result = 0, *claim_thread_result = 0;
    int lookup_created = 0, claim_created = 0;
    int valid = 1;
    uint64_t registry_flags;

    memset(&race, 0, sizeof(race));
    race.parent = parent;
    race.child = child;
    atomic_init(&race.lookup_done, 0u);
    atomic_init(&race.claim_done, 0u);
    atomic_init(&race.release_lookup, 0u);
    atomic_init(&race.claim_result, -99);

    registry_flags = process_test_registry_lock();
    if (claim_first) {
        if (pthread_create(&claim_thread, 0, reap_claim_worker, &race) != 0)
            goto create_failed;
        claim_created = 1;
        if (wait_for_registry_tickets(2u) != 0)
            goto barrier_failed;
        if (pthread_create(&lookup_thread, 0, reap_lookup_worker, &race) != 0)
            goto create_failed;
        lookup_created = 1;
    } else {
        if (pthread_create(&lookup_thread, 0, reap_lookup_worker, &race) != 0)
            goto create_failed;
        lookup_created = 1;
        if (wait_for_registry_tickets(2u) != 0)
            goto barrier_failed;
        if (pthread_create(&claim_thread, 0, reap_claim_worker, &race) != 0)
            goto create_failed;
        claim_created = 1;
    }
    if (wait_for_registry_tickets(3u) != 0)
        goto barrier_failed;

    process_test_registry_unlock(registry_flags);
    if (wait_until_u32(&race.lookup_done, 1u,
                       "retained lookup race worker") != 0 ||
        wait_until_u32(&race.claim_done, 1u,
                       "reap claim race worker") != 0) {
        valid = 0;
    } else if (claim_first) {
        valid = atomic_load_explicit(&race.claim_result,
                                     memory_order_acquire) == 0 &&
                race.lookup_result == 0 &&
                __atomic_load_n(&child->reaping, __ATOMIC_ACQUIRE) != 0u;
    } else {
        valid = atomic_load_explicit(&race.claim_result,
                                     memory_order_acquire) != 0 &&
                race.lookup_result == child &&
                __atomic_load_n(&child->reaping, __ATOMIC_ACQUIRE) == 0u &&
                __atomic_load_n(&child->object.refcount,
                                __ATOMIC_ACQUIRE) == 3u;
    }

    /* Always release a retained lookup before joining its worker. */
    atomic_store_explicit(&race.release_lookup, 1u, memory_order_release);
    if ((claim_created &&
         (pthread_join(claim_thread, &claim_thread_result) != 0 ||
          claim_thread_result != 0)) ||
        (lookup_created &&
         (pthread_join(lookup_thread, &lookup_thread_result) != 0 ||
          lookup_thread_result != 0)))
        valid = 0;
    return valid ? 0 : -4;

create_failed:
    process_test_registry_unlock(registry_flags);
    atomic_store_explicit(&race.release_lookup, 1u, memory_order_release);
    if (claim_created)
        (void)pthread_join(claim_thread, &claim_thread_result);
    if (lookup_created)
        (void)pthread_join(lookup_thread, &lookup_thread_result);
    return -2;

barrier_failed:
    process_test_registry_unlock(registry_flags);
    atomic_store_explicit(&race.release_lookup, 1u, memory_order_release);
    if (claim_created)
        (void)pthread_join(claim_thread, &claim_thread_result);
    if (lookup_created)
        (void)pthread_join(lookup_thread, &lookup_thread_result);
    return -3;
}

static int lookup_vs_reap_claim_races(void) {
    struct pros_process parent, child;
    struct pros_process *lookup;
    const uint64_t child_pid = 0xA011u;

    init_registered_process(&parent, 0xA010u);
    init_registered_process(&child, child_pid);
    child.parent = &parent;
    atomic_store_explicit(&child.state, PROS_PROCESS_ZOMBIE,
                          memory_order_release);
    if (process_register(&parent) != 0 || process_register(&child) != 0 ||
        object_retain(&child.object) != 0)
        return -1; /* Registry + wait-owner references are the claim baseline. */

    /* A retained lookup queued first must make the later claim fail. */
    if (reap_claim_order_race(&parent, &child, 0) != 0 ||
        __atomic_load_n(&child.object.refcount, __ATOMIC_ACQUIRE) != 2u)
        return -2;

    /* A claim queued first must close lookup admission before the next ticket. */
    if (reap_claim_order_race(&parent, &child, 1) != 0)
        return -3;

    /* Model retryable teardown failure: production wait unclaims on error. */
    process_test_reap_unclaim(&child);
    lookup = process_lookup_retain(child_pid);
    if (lookup != &child || object_release(&lookup->object) != 0)
        return -4;

    /* Final unlink is only allowed after the temporary wait reference drops. */
    if (object_release(&child.object) != 0)
        return -5;
    atomic_store_explicit(&child.state, PROS_PROCESS_DEAD,
                          memory_order_release);
    if (process_unregister(&child) != 0 ||
        process_lookup_retain(child_pid) != 0 ||
        __atomic_load_n(&child.object.refcount, __ATOMIC_ACQUIRE) != 0u)
        return -6;

    atomic_store_explicit(&parent.state, PROS_PROCESS_DEAD,
                          memory_order_release);
    if (process_unregister(&parent) != 0)
        return -7;
    return 0;
}

int main(void) {
    test_cpu.is_bsp = 1u;
    test_cpu.logical_id = 0u;
    test_cpu.current_process = 0u;
    test_cpu.current_thread = 0u;

    int rc = attach_wins_race();
    if (rc != 0) {
        fprintf(stderr, "attach-wins barrier race failed: %d\n", rc);
        return 1;
    }
    rc = unregister_wins_race();
    if (rc != 0) {
        fprintf(stderr, "unregister-wins race failed: %d\n", rc);
        return 1;
    }

    rc = lookup_vs_reap_claim_races();
    if (rc != 0) {
        fprintf(stderr, "lookup-vs-reap-claim race failed: %d\n", rc);
        return 1;
    }

    puts("process attach/unregister and lookup/reap-claim barrier races passed (production registry lock, both orderings)");
    return 0;
}
