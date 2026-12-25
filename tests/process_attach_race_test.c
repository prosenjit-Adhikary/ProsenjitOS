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
    _Atomic int lookup_result;
    _Atomic int claim_result;
    _Atomic uint32_t allow_lookup_release;
};
static void *reap_lookup_worker(void *opaque) {
    struct reap_race *race = (struct reap_race *)opaque;
    struct pros_process *found = process_lookup_retain(race->child->pid);
    atomic_store_explicit(&race->lookup_result, found == race->child ? 1 : 0,
                          memory_order_release);
    while (found && atomic_load_explicit(&race->allow_lookup_release,
                                         memory_order_acquire) == 0u)
        sched_yield();
    if (found && object_release(&found->object) != 0) return (void *)1;
    return 0;
}
static void *reap_claim_worker(void *opaque) {
    struct reap_race *race = (struct reap_race *)opaque;
    int rc = process_test_reap_claim(race->parent, race->child);
    atomic_store_explicit(&race->claim_result, rc, memory_order_release);
    return rc == 0 ? 0 : (void *)1;
}
static int wait_for_reap_tickets(uint32_t expected) {
    for (uint32_t i = 0u; i < 100000000u; ++i) {
        if (process_test_registry_lock_waiters() >= expected) return 0;
        sched_yield();
    }
    fprintf(stderr, "timed out waiting for %u reap-race registry tickets\\n", expected);
    return -1;
}
static int process_reap_lookup_races(void) {
    struct pros_process parent, child;
    struct reap_race race;
    pthread_t first, second;
    void *first_result = 0, *second_result = 0;
    uint64_t flags;
    init_registered_process(&parent, 0xA010u);
    init_registered_process(&child, 0xA011u);
    child.parent = &parent;
    atomic_store_explicit(&child.state, PROS_PROCESS_ZOMBIE, memory_order_release);
    if (process_register(&child) != 0) return -1;
    struct pros_process *waiter_ref = process_lookup_retain(child.pid);
    if (waiter_ref != &child ||
        atomic_load_explicit(&child.object.refcount, memory_order_acquire) != 2u)
        return -2;
    memset(&race, 0, sizeof(race));
    race.parent = &parent; race.child = &child;
    atomic_init(&race.lookup_result, -1); atomic_init(&race.claim_result, -99); atomic_init(&race.allow_lookup_release, 0u);

    /* Earlier lookup ticket retains the child, so the later claim must fail. */
    flags = process_test_registry_lock();
    if (pthread_create(&first, 0, reap_lookup_worker, &race) != 0) {
        process_test_registry_unlock(flags); return -3;
    }
    if (wait_for_reap_tickets(2u) != 0 ||
        pthread_create(&second, 0, reap_claim_worker, &race) != 0) {
        process_test_registry_unlock(flags);
        atomic_store_explicit(&race.allow_lookup_release, 1u, memory_order_release);
        (void)pthread_join(first, &first_result); return -4;
    }
    if (wait_for_reap_tickets(3u) != 0) {
        process_test_registry_unlock(flags);
        atomic_store_explicit(&race.allow_lookup_release, 1u, memory_order_release);
        (void)pthread_join(first, &first_result);
        (void)pthread_join(second, &second_result); return -5;
    }
    process_test_registry_unlock(flags);
    uint32_t lookup_wait = 0u;
    while (atomic_load_explicit(&race.lookup_result, memory_order_acquire) != 1 &&
           lookup_wait++ < 100000000u) sched_yield();
    if (lookup_wait >= 100000000u || pthread_join(second, &second_result) != 0) {
        atomic_store_explicit(&race.allow_lookup_release, 1u, memory_order_release);
        (void)pthread_join(first, &first_result);
        return -51;
    }
    atomic_store_explicit(&race.allow_lookup_release, 1u, memory_order_release);
    if (pthread_join(first, &first_result) != 0 || first_result != 0 ||
        second_result == 0 ||
        atomic_load_explicit(&race.lookup_result, memory_order_acquire) != 1 ||
        atomic_load_explicit(&race.claim_result, memory_order_acquire) == 0 ||
        atomic_load_explicit(&child.object.refcount, memory_order_acquire) != 2u)
        return -6;

    /* Earlier claim ticket closes lookup admission until the claim is released. */
    atomic_store_explicit(&race.lookup_result, -1, memory_order_release);
    atomic_store_explicit(&race.claim_result, -99, memory_order_release);
    atomic_store_explicit(&race.allow_lookup_release, 0u, memory_order_release);
    flags = process_test_registry_lock();
    if (pthread_create(&first, 0, reap_claim_worker, &race) != 0) {
        process_test_registry_unlock(flags); return -7;
    }
    if (wait_for_reap_tickets(2u) != 0 ||
        pthread_create(&second, 0, reap_lookup_worker, &race) != 0) {
        process_test_registry_unlock(flags); (void)pthread_join(first, &first_result); return -8;
    }
    if (wait_for_reap_tickets(3u) != 0) {
        process_test_registry_unlock(flags); (void)pthread_join(first, &first_result);
        (void)pthread_join(second, &second_result); return -9;
    }
    process_test_registry_unlock(flags);
    if (pthread_join(first, &first_result) != 0 ||
        pthread_join(second, &second_result) != 0 || first_result != 0 ||
        second_result != 0 ||
        atomic_load_explicit(&race.claim_result, memory_order_acquire) != 0 ||
        atomic_load_explicit(&race.lookup_result, memory_order_acquire) != 0 ||
        atomic_load_explicit(&child.object.refcount, memory_order_acquire) != 2u)
        return -10;

    process_test_reap_unclaim(&child);
    struct pros_process *after_unclaim = process_lookup_retain(child.pid);
    if (after_unclaim != &child ||
        object_release(&after_unclaim->object) != 0 ||
        object_release(&waiter_ref->object) != 0)
        return -11;
    atomic_store_explicit(&child.state, PROS_PROCESS_DEAD, memory_order_release);
    if (process_unregister(&child) != 0 ||
        process_lookup_retain(child.pid) != 0 ||
        atomic_load_explicit(&child.object.refcount, memory_order_acquire) != 0u)
        return -12;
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

    rc = process_reap_lookup_races();
    if (rc != 0) {
        fprintf(stderr, "process lookup/reap ticket-order race failed: %d\\n", rc);
        return 1;
    }
    puts("process attach/unregister and lookup/reap barrier races passed (production registry lock, both ticket orders)");
    return 0;
}
