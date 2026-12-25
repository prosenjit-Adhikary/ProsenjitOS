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
static struct pros_ticket_lock test_thread_registry_lock =
    PROS_TICKET_LOCK_INITIALIZER;
static struct pros_process *published_thread_process;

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

int thread_process_has_live(const struct pros_process *process) {
    uint64_t flags = pros_ticket_lock_acquire(&test_thread_registry_lock);
    int live = published_thread_process == process;
    pros_ticket_lock_release(&test_thread_registry_lock, flags);
    return live;
}

int thread_process_is_current(const struct pros_process *process) {
    (void)process;
    return 0;
}

int thread_reap_process(struct pros_process *process) {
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

    /* Mirror thread_init(): acquire thread registry after process registry. */
    uint64_t thread_flags =
        pros_ticket_lock_acquire(&test_thread_registry_lock);
    published_thread_process = race->process;
    pros_ticket_lock_release(&test_thread_registry_lock, thread_flags);

    /* Publish is visible before process exit/unregister can pass the gate. */
    process_thread_attach_unlock(process_flags);
    return 0;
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
    published_thread_process = 0;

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
        published_thread_process != &process ||
        atomic_load_explicit(&process.state, memory_order_acquire) !=
            PROS_PROCESS_DEAD ||
        atomic_load_explicit(&process.object.refcount, memory_order_acquire) != 1u)
        return -8;

    /* The published thread blocks final unregister until its registry removal. */
    uint64_t flags = pros_ticket_lock_acquire(&test_thread_registry_lock);
    published_thread_process = 0;
    pros_ticket_lock_release(&test_thread_registry_lock, flags);
    if (process_unregister(&process) != 0 ||
        atomic_load_explicit(&process.object.refcount, memory_order_acquire) != 0u)
        return -9;
    return 0;
}

static int unregister_wins_race(void) {
    struct pros_process process;
    uint64_t attach_flags = 0u;

    init_registered_process(&process, 0xA002u);
    if (process_register(&process) != 0 ||
        process_set_state(&process, PROS_PROCESS_DEAD) != 0 ||
        process_unregister(&process) != 0)
        return -1;

    /* A stale storage address cannot re-enter after registry unlink/release. */
    if (process_thread_attach_lock(&process, &attach_flags) == 0) {
        process_thread_attach_unlock(attach_flags);
        return -2;
    }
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

    puts("process attach/unregister barrier race passed (production registry lock, both orderings)");
    return 0;
}
