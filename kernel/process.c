#include "process.h"
#include <string.h>
#include "../../include/abi/syscall.h"
#include "paging.h"
#include "thread.h"
#include "security_monitor.h"
#include "ticket_lock.h"
#include "scheduler_cpu_admission.h"
#include "rootfs.h"
#include "vfs.h"
#include "elf_loader.h"
#include "heap.h"
#include "application_manifest.h"
#include "timer.h"
#include "../include/abi/process.h"
#ifndef PROSENJIT_HOST_TEST
#include "kernel_cpu.h"
#include "cpu_local.h"
#include "smp_ipi.h"
#endif

extern int paging_switch_kernel(void);

#ifndef PROS_PROCESS_EXIT_QUIESCE_SPINS
#define PROS_PROCESS_EXIT_QUIESCE_SPINS 100000000u
#endif
#define PROS_PROCESS_EXIT_REKICK_INTERVAL 0x4000u

#ifdef PROSENJIT_HOST_TEST
/* Host fixtures model the BSP slot; tests can add remote CPU-current pins. */
static struct pros_process *host_current_process;
#endif
#if defined(PROS_PROCESS_TEST_HOOKS)
/* Additional CPU-current slots model AP residency in host teardown tests. */
static struct pros_process *process_test_remote_current[PROS_CPU_TOPOLOGY_MAX_CPUS];
#endif
static struct pros_process *process_current_local(void)
{
#ifdef PROSENJIT_HOST_TEST
    return host_current_process;
#else
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu)
        return 0;
    return (struct pros_process *)(uintptr_t)
        __atomic_load_n(&cpu->current_process, __ATOMIC_ACQUIRE);
#endif
}
static int process_current_count_locked(const struct pros_process *process,
                                        uint32_t *count_out)
{
    uint32_t count = 0u;
    if (!process || !count_out)
        return -1;
#ifdef PROSENJIT_HOST_TEST
    count = process_current_local() == process ? 1u : 0u;
#if defined(PROS_PROCESS_TEST_HOOKS)
    for (uint32_t i = 0u; i < PROS_CPU_TOPOLOGY_MAX_CPUS; ++i) {
        if (process_test_remote_current[i] == process)
            ++count;
    }
#endif
#else
    {
        struct pros_cpu_local_registry *registry = kernel_cpu_local_registry();
        if (!registry || registry->count == 0u ||
            registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS)
            return -1;
        for (uint32_t i = 0u; i < registry->count; ++i) {
            uint64_t raw = __atomic_load_n(
                &registry->cpus[i].current_process, __ATOMIC_ACQUIRE);
            if (raw == (uint64_t)(uintptr_t)process)
                ++count;
        }
    }
#endif
    *count_out = count;
    return 0;
}
static int process_is_live(const struct pros_process *process);
static int process_is_active(const struct pros_process *process);
static int process_release_resources(struct pros_process *process);
static int process_has_children(const struct pros_process *process);
static struct pros_process *process_list;
static void process_spawn_slot_release_reaped(
    struct pros_process *process);
/*
 * Synchronous creators own their reservation nodes on the stack. Nodes are
 * linked/unlinked only under process_registry_lock and remain alive until
 * process_init() and publication/rollback finish.
 */
struct pros_process_create_reservation {
    uint64_t pid;
    struct pros_process *storage;
    struct pros_process_create_reservation *next;
};
static struct pros_process_create_reservation *process_create_reservations;
static uint64_t next_pid = 1;
static struct pros_ticket_lock process_registry_lock =
    PROS_TICKET_LOCK_INITIALIZER;

#define PROS_PROCESS_SPAWN_SLOT_COUNT 8u
#define PROS_PROCESS_EXIT_QUEUE_CAPACITY 16u
#define PROS_PROCESS_CLEANUP_TOKEN_BASE 0x50524F5300000000ULL

struct pros_process_spawn_slot {
    struct pros_process process;
    struct pros_thread thread;
    uint64_t owner_pid;
    uint64_t pid;
    uint64_t cleanup_token;
    uint8_t used;
    uint8_t registered;
    uint8_t initialized;
    uint8_t thread_initialized;
    uint8_t cleanup_pending;
    uint8_t cleanup_busy;
};

struct pros_process_exit_job {
    struct pros_process *process;
    int32_t exit_code;
};

static struct pros_process_spawn_slot process_spawn_slots[
    PROS_PROCESS_SPAWN_SLOT_COUNT];
static uint64_t process_next_cleanup_token = 1u;
static struct pros_process_exit_job process_exit_queue[
    PROS_PROCESS_EXIT_QUEUE_CAPACITY];
static uint32_t process_exit_queue_head;
static uint32_t process_exit_queue_tail;
static uint32_t process_exit_queue_count;
/* Reserved overflow slot: the sole worker cannot lose a retry if producers refill the ring. */
static struct pros_process_exit_job process_exit_retry_job;
static struct pros_ticket_lock process_exit_queue_lock =
    PROS_TICKET_LOCK_INITIALIZER;
#if defined(PROS_PROCESS_TEST_HOOKS)
static _Atomic uint32_t process_test_unregister_failures;
void process_test_fail_next_unregister(void)
{
    atomic_store_explicit(&process_test_unregister_failures, 1u,
                          memory_order_release);
}
#endif
#ifndef PROSENJIT_HOST_TEST
static struct pros_thread process_exit_worker_thread;
#endif
static uint8_t process_exit_worker_initialized;

static void process_create_reservation_remove_locked(
    struct pros_process_create_reservation *reservation)
{
    struct pros_process_create_reservation **link = &process_create_reservations;
    while (*link && *link != reservation)
        link = &(*link)->next;
    if (*link == reservation) {
        *link = reservation->next;
        reservation->next = 0;
    }
}

#ifndef PROSENJIT_HOST_TEST
static uint64_t process_irq_save_disable(void)
{
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

static void process_irq_restore(uint64_t flags)
{
    if (flags & (1ULL << 9))
        __asm__ volatile ("sti" : : : "memory");
}
#endif

static int process_registry_cpu_allowed(void)
{
#ifdef PROSENJIT_HOST_TEST
    return 1;
#else
    return pros_scheduler_cpu_admitted(kernel_cpu_current_local());
#endif
}

/* All process-list and current-process ownership transitions use this gate. */
static int process_is_registered_locked(const struct pros_process *process)
{
    for (struct pros_process *it = process_list; it; it = it->next)
        if (it == process)
            return 1;
    return 0;
}

static struct pros_process *process_lookup_locked(uint64_t pid)
{
    for (struct pros_process *it = process_list; it; it = it->next) {
        if (it->pid == pid &&
            __atomic_load_n(&it->spawn_staged, __ATOMIC_ACQUIRE) == 0u &&
            __atomic_load_n(&it->state, __ATOMIC_ACQUIRE) != PROS_PROCESS_DEAD &&
            __atomic_load_n(&it->reaping, __ATOMIC_ACQUIRE) == 0u)
            return it;
    }
    return 0;
}

static int process_register_locked(struct pros_process *process,
                                   int allow_create_reservation)
{
    int owns_reservation = 0;
    if (!process)
        return -1;

    /*
     * Check storage identity before dereferencing the candidate. Another
     * creator may currently be inside process_init() and writing this exact
     * caller-owned object outside the registry lock.
     */
    for (struct pros_process_create_reservation *r =
             process_create_reservations; r; r = r->next) {
        if (r->storage == process) {
            if (!allow_create_reservation || r->pid != process->pid)
                return -1;
            owns_reservation = 1;
        } else if (r->pid == process->pid) {
            return -1;
        }
    }
    if (allow_create_reservation && !owns_reservation)
        return -1;

    if (!process_is_live(process) || process->pid == 0 ||
        process_is_registered_locked(process))
        return -1;

    /* A PID reserved by a staged spawn slot belongs only to that slot's
     * embedded process object; unrelated registration must not steal it. */
    for (uint32_t i = 0u; i < PROS_PROCESS_SPAWN_SLOT_COUNT; ++i) {
        if (process_spawn_slots[i].used &&
            process_spawn_slots[i].pid == process->pid &&
            &process_spawn_slots[i].process != process)
            return -1;
    }

    /* A PID remains reserved until its old registry node is actually unlinked. */
    for (struct pros_process *it = process_list; it; it = it->next)
        if (it->pid == process->pid)
            return -1;

    process->next = process_list;
    process_list = process;
    if (process->pid >= next_pid) {
        if (process->pid == UINT64_MAX)
            next_pid = UINT64_MAX;
        else
            next_pid = process->pid + 1u;
    }
    return 0;
}

/*
 * Thread publication lock order is process registry -> thread registry.
 * Keeping this lock across the final CPU-local current-thread commit closes
 * the CR3/current_process-to-current_thread teardown race.
 */
int process_thread_publish_begin(const struct pros_process *process,
                                 uint64_t *flags_out)
{
    uint64_t flags;
    if (!flags_out)
        return -1;
    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (process &&
        (!process_is_registered_locked(process) || !process_is_active(process))) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    *flags_out = flags;
    return 0;
}

void process_thread_publish_end(uint64_t flags)
{
    pros_ticket_lock_release(&process_registry_lock, flags);
}

static void process_reap_unclaim(struct pros_process *child)
{
    if (!child)
        return;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (process_is_registered_locked(child))
        __atomic_store_n(&child->reaping, 0u, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, flags);
}

/*
 * The registry owns the initial object reference. A wait caller temporarily
 * owns a second reference; only that exact pair may claim an exclusive reap.
 * Retained lookups and current-process pins are serialized by this same gate.
 */
static int process_reap_claim(struct pros_process *parent,
                              struct pros_process *child)
{
    int rc = -1;
    if (!parent || !child || !process_registry_cpu_allowed())
        return -1;

    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (process_is_registered_locked(parent) &&
        process_is_registered_locked(child) && child->parent == parent &&
        __atomic_load_n(&parent->state, __ATOMIC_ACQUIRE) != PROS_PROCESS_DEAD &&
        __atomic_load_n(&parent->state, __ATOMIC_ACQUIRE) != PROS_PROCESS_ZOMBIE &&
        __atomic_load_n(&parent->reaping, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&child->state, __ATOMIC_ACQUIRE) == PROS_PROCESS_ZOMBIE &&
        __atomic_load_n(&child->reaping, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&child->object.refcount, __ATOMIC_ACQUIRE) == 2u) {
        __atomic_store_n(&child->reaping, 1u, __ATOMIC_RELEASE);
        rc = 0;
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
    return rc;
}

static int process_unregister_internal(struct pros_process *process,
                                       int reap_owner)
{
#if defined(PROS_PROCESS_TEST_HOOKS)
    if (reap_owner &&
        atomic_exchange_explicit(&process_test_unregister_failures, 0u,
                                 memory_order_acq_rel) != 0u)
        return -1;
#endif
    struct pros_process **link;
    uint32_t expected_refs = reap_owner ? 2u : 1u;
    if (!process || !process_registry_cpu_allowed())
        return -1;

    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(process) ||
        __atomic_load_n(&process->state, __ATOMIC_ACQUIRE) != PROS_PROCESS_DEAD ||
        process->address_space.root != 0 || process->root_mount ||
        process->root_vnode || process->cwd_vnode ||
        __atomic_load_n(&process->object.refcount, __ATOMIC_ACQUIRE) != expected_refs ||
        (reap_owner
             ? __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 1u
             : __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 0u) ||
        process_has_children(process) ||
        thread_process_has_live(process) || thread_process_is_current(process)) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    if (!reap_owner)
        __atomic_store_n(&process->reaping, 1u, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, flags);

    /*
     * Thread teardown may release stacks and must not run under the process
     * registry lock. The reaping bit prevents a concurrent thread attach.
     */
    if (!reap_owner && thread_reap_process(process) != 0) {
        process_reap_unclaim(process);
        return -1;
    }

    flags = pros_ticket_lock_acquire(&process_registry_lock);
    link = &process_list;
    while (*link && *link != process)
        link = &(*link)->next;
    if (!*link ||
        __atomic_load_n(&process->state, __ATOMIC_ACQUIRE) != PROS_PROCESS_DEAD ||
        process->address_space.root != 0 || process->root_mount ||
        process->root_vnode || process->cwd_vnode ||
        __atomic_load_n(&process->object.refcount, __ATOMIC_ACQUIRE) != expected_refs ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 1u ||
        process_has_children(process) ||
        thread_process_has_live(process) || thread_process_is_current(process)) {
        if (*link)
            __atomic_store_n(&process->reaping, 0u, __ATOMIC_RELEASE);
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    *link = process->next;
    process->next = 0;
    pros_ticket_lock_release(&process_registry_lock, flags);

    /* Never invoke object finalization while owning the registry lock. */
    (void)pros_security_monitor_clear(process->pid);
    return object_release(&process->object);
}

int process_manager_init(void)
{
    if (!process_registry_cpu_allowed()) return -1;
#ifndef PROSENJIT_HOST_TEST
    uint64_t irq_flags = process_irq_save_disable();
    if (paging_switch_kernel() != 0) {
        process_irq_restore(irq_flags);
        return -1;
    }
#else
    uint64_t irq_flags = 0u;
#endif
    uint64_t lock_flags = pros_ticket_lock_acquire(&process_registry_lock);
    struct pros_process *old_current = process_current_local();
    process_list = 0;
    next_pid = 1u;
    for (uint32_t i = 0u; i < PROS_PROCESS_SPAWN_SLOT_COUNT; ++i)
        process_spawn_slots[i] = (struct pros_process_spawn_slot){0};
    process_next_cleanup_token = 1u;
    process_exit_queue_head = 0u;
    process_exit_queue_tail = 0u;
    process_exit_queue_count = 0u;
    process_exit_retry_job = (struct pros_process_exit_job){0};
    process_exit_worker_initialized = 0u;
#ifdef PROSENJIT_HOST_TEST
    host_current_process = 0;
#else
    kernel_cpu_set_current_process(0);
#endif
    pros_ticket_lock_release(&process_registry_lock, lock_flags);
    /* Drop only the CPU-current pin; caller-owned object storage remains valid. */
    if (old_current)
        (void)object_release(&old_current->object);
#ifndef PROSENJIT_HOST_TEST
    process_irq_restore(irq_flags);
#else
    (void)irq_flags;
#endif
    return 0;
}

struct pros_process *process_lookup(uint64_t pid)
{
    struct pros_process *process;
    if (!process_registry_cpu_allowed())
        return 0;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    process = process_lookup_locked(pid);
    pros_ticket_lock_release(&process_registry_lock, flags);
    return process;
}

struct pros_process *process_lookup_retain(uint64_t pid)
{
    struct pros_process *process;
    if (!process_registry_cpu_allowed())
        return 0;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    process = process_lookup_locked(pid);
    if (process && object_retain(&process->object) != 0)
        process = 0;
    pros_ticket_lock_release(&process_registry_lock, flags);
    return process;
}

int process_authorization_retain(struct pros_process *process)
{
    struct pros_process *retained;
    if (!process)
        return -1;
    retained = process_lookup_retain(process->pid);
    if (retained != process) {
        if (retained)
            (void)object_release(&retained->object);
        return -1;
    }
    if (retained->state == PROS_PROCESS_DEAD ||
        retained->state == PROS_PROCESS_ZOMBIE ||
        retained->reaping != 0u) {
        (void)object_release(&retained->object);
        return -1;
    }
    return 0;
}

int process_register(struct pros_process *process)
{
    int rc;
    if (!process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    rc = process_register_locked(process, 0);
    pros_ticket_lock_release(&process_registry_lock, flags);
    return rc;
}

int process_unregister(struct pros_process *process)
{
    if (!process_registry_cpu_allowed()) return -1;
    return process_unregister_internal(process, 0);
}


uint8_t process_exec_state(const struct pros_process *process)
{
    if (!process)
        return PROS_EXEC_POISONED;
    return __atomic_load_n(&process->exec_state, __ATOMIC_ACQUIRE);
}

int process_exec_load_begin(struct pros_process *process)
{
    int rc = -1;
    if (!process || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    uint32_t state = __atomic_load_n(&process->state, __ATOMIC_ACQUIRE);
    if (process_is_registered_locked(process) && process_is_active(process) &&
        atomic_load_explicit(&process->quarantined, memory_order_acquire) == 0u &&
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) == 0u &&
        (state == PROS_PROCESS_READY || state == PROS_PROCESS_NEW) &&
        process_exec_state(process) == PROS_EXEC_EMPTY &&
        thread_process_has_live(process) == 0) {
        __atomic_store_n(&process->exec_state, PROS_EXEC_LOADING,
                         __ATOMIC_RELEASE);
        rc = 0;
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
    return rc;
}

int process_exec_load_finish(struct pros_process *process, int success)
{
    int rc = -1;
    if (!process || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (process_is_registered_locked(process) &&
        process_exec_state(process) == PROS_EXEC_LOADING) {
        __atomic_store_n(&process->exec_state,
                         success ? PROS_EXEC_AUTHORIZED : PROS_EXEC_EMPTY,
                         __ATOMIC_RELEASE);
        rc = 0;
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
    return rc;
}

int process_exec_load_poison(struct pros_process *process)
{
    int rc = -1;
    if (!process || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (process_is_registered_locked(process) &&
        process_exec_state(process) == PROS_EXEC_LOADING) {
        __atomic_store_n(&process->exec_state, PROS_EXEC_POISONED,
                         __ATOMIC_RELEASE);
        rc = 0;
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
    return rc;
}

int process_exec_unload_begin(struct pros_process *process)
{
    int rc = -1;
    if (!process || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    uint8_t state = process_exec_state(process);
    int registered = process_is_registered_locked(process);
    if ((!registered || process_is_active(process)) &&
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) == 0u &&
        thread_process_has_live(process) == 0 &&
        (state == PROS_EXEC_EMPTY || state == PROS_EXEC_AUTHORIZED ||
         state == PROS_EXEC_SPENT)) {
        __atomic_store_n(&process->exec_state, PROS_EXEC_UNLOADING,
                         __ATOMIC_RELEASE);
        rc = 0;
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
    return rc;
}

int process_exec_unload_finish(struct pros_process *process, int success)
{
    int rc = -1;
    if (!process || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (process_exec_state(process) == PROS_EXEC_UNLOADING) {
        __atomic_store_n(&process->exec_state,
                         success ? PROS_EXEC_EMPTY : PROS_EXEC_POISONED,
                         __ATOMIC_RELEASE);
        rc = 0;
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
    return rc;
}

int process_exec_poison(struct pros_process *process)
{
    int rc = -1;
    if (!process || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    uint8_t state = process_exec_state(process);
    if (process_is_registered_locked(process) && process_is_active(process) &&
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) == 0u &&
        state != PROS_EXEC_EMPTY) {
        __atomic_store_n(&process->exec_state, PROS_EXEC_POISONED,
                         __ATOMIC_RELEASE);
        rc = 0;
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
    return rc;
}

int process_exec_user_claim(struct pros_process *process)
{
    int rc = -1;
    if (!process || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    uint32_t state = __atomic_load_n(&process->state, __ATOMIC_ACQUIRE);
    if (process_is_registered_locked(process) && process_is_active(process) &&
        (state == PROS_PROCESS_READY || state == PROS_PROCESS_NEW) &&
        atomic_load_explicit(&process->quarantined, memory_order_acquire) == 0u &&
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) == 0u &&
        process_exec_state(process) == PROS_EXEC_AUTHORIZED &&
        thread_process_has_live(process) == 0) {
        __atomic_store_n(&process->exec_state, PROS_EXEC_PUBLISHING,
                         __ATOMIC_RELEASE);
        rc = 0;
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
    return rc;
}

int process_exec_user_finish(struct pros_process *process)
{
    int rc = -1;
    if (!process || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (process_is_registered_locked(process) &&
        process_exec_state(process) == PROS_EXEC_PUBLISHING) {
        __atomic_store_n(&process->exec_state, PROS_EXEC_SPENT,
                         __ATOMIC_RELEASE);
        rc = 0;
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
    return rc;
}

int process_thread_attach_begin(struct pros_process *process)
{
    int rc = -1;
    if (!process || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (process_is_registered_locked(process) && process_is_active(process) &&
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&process->quarantined, __ATOMIC_ACQUIRE) == 0u &&
        process_exec_state(process) != PROS_EXEC_LOADING &&
        process_exec_state(process) != PROS_EXEC_PUBLISHING &&
        process_exec_state(process) != PROS_EXEC_UNLOADING &&
        process_exec_state(process) != PROS_EXEC_POISONED &&
        object_retain(&process->object) == 0)
        rc = 0;
    pros_ticket_lock_release(&process_registry_lock, flags);
    return rc;
}

int process_thread_attach_lock(struct pros_process *process,
                               uint64_t *irq_flags_out)
{
    if (!process || !irq_flags_out || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(process) || !process_is_active(process) ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&process->quarantined, __ATOMIC_ACQUIRE) != 0u ||
        process_exec_state(process) == PROS_EXEC_LOADING ||
        process_exec_state(process) == PROS_EXEC_PUBLISHING ||
        process_exec_state(process) == PROS_EXEC_UNLOADING ||
        process_exec_state(process) == PROS_EXEC_POISONED) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    *irq_flags_out = flags;
    return 0; /* Caller owns process_registry_lock until attach_unlock(). */
}

int process_thread_attach_begin_user(struct pros_process *process)
{
    int rc = -1;
    if (!process || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (process_is_registered_locked(process) && process_is_active(process) &&
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&process->quarantined, __ATOMIC_ACQUIRE) == 0u &&
        process_exec_state(process) == PROS_EXEC_PUBLISHING &&
        object_retain(&process->object) == 0)
        rc = 0;
    pros_ticket_lock_release(&process_registry_lock, flags);
    return rc;
}

int process_thread_attach_lock_user(struct pros_process *process,
                                    uint64_t *irq_flags_out)
{
    if (!process || !irq_flags_out || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(process) || !process_is_active(process) ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&process->quarantined, __ATOMIC_ACQUIRE) != 0u ||
        process_exec_state(process) != PROS_EXEC_PUBLISHING) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    *irq_flags_out = flags;
    return 0;
}

void process_thread_attach_unlock(uint64_t irq_flags)
{
    pros_ticket_lock_release(&process_registry_lock, irq_flags);
}

#if defined(PROS_PROCESS_TEST_HOOKS)
uint64_t process_test_registry_lock(void)
{
    return pros_ticket_lock_acquire(&process_registry_lock);
}

void process_test_registry_unlock(uint64_t irq_flags)
{
    pros_ticket_lock_release(&process_registry_lock, irq_flags);
}

uint32_t process_test_registry_lock_waiters(void)
{
    uint32_t next = __atomic_load_n(&process_registry_lock.next, __ATOMIC_ACQUIRE);
    uint32_t owner = __atomic_load_n(&process_registry_lock.owner, __ATOMIC_ACQUIRE);
    return next - owner;
}

int process_test_reap_claim(struct pros_process *parent,
                            struct pros_process *child)
{
    return process_reap_claim(parent, child);
}

void process_test_reap_unclaim(struct pros_process *child)
{
    process_reap_unclaim(child);
}

/*
 * Model one remote CPU's current-process ownership in a host regression.
 * Each occupied slot owns the same strong process reference as a production
 * cpu_local.current_process slot; publication/removal is registry-locked.
 */
int process_test_set_remote_current(uint32_t slot,
                                    struct pros_process *process)
{
    struct pros_process *old;
    uint64_t flags;

    if (slot >= PROS_CPU_TOPOLOGY_MAX_CPUS)
        return -1;

    flags = pros_ticket_lock_acquire(&process_registry_lock);
    old = process_test_remote_current[slot];
    if (old == process) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return 0;
    }

    if (process &&
        (!process_is_registered_locked(process) ||
         !process_is_active(process) ||
         __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 0u ||
         object_retain(&process->object) != 0)) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }

    process_test_remote_current[slot] = process;
    pros_ticket_lock_release(&process_registry_lock, flags);

    /* Do not run the final release while holding the registry lock. */
    if (old && object_release(&old->object) != 0)
        return -1;
    return 0;
}
#endif

static int process_is_live(const struct pros_process *process)
{
    return process &&
        __atomic_load_n(&process->object.type, __ATOMIC_ACQUIRE) ==
            PROS_OBJECT_PROCESS &&
        __atomic_load_n(&process->object.refcount, __ATOMIC_ACQUIRE) != 0u;
}

static int process_is_active(const struct pros_process *process)
{
    uint32_t state;
    if (!process_is_live(process))
        return 0;
    state = __atomic_load_n(&process->state, __ATOMIC_ACQUIRE);
    return state != PROS_PROCESS_ZOMBIE && state != PROS_PROCESS_DEAD &&
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) == 0u;
}

static int process_has_children(const struct pros_process *process) {
    if (!process) return 0;
    for (struct pros_process *child = process_list; child; child = child->next)
        if (child->parent == process && child->state != PROS_PROCESS_DEAD)
            return 1;
    return 0;
}

/*
 * Address-space teardown is a staged operation. A failed TLB-ACK drain leaves
 * the root intact and can be retried; a completed destroy clears root and all
 * owned/pending state. Accept that completed state on a later WAIT retry.
 */
static int process_address_space_reapable(
    const struct pros_address_space *space)
{
    if (!space)
        return -1;
    if (space->root)
        return address_space_can_reap(space);
    if (space->owned_pages || space->pending_unmaps ||
        __atomic_load_n(&space->active_cpu_mask, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&space->destroying, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&space->user_range_pins, __ATOMIC_ACQUIRE) != 0u)
        return -1;
    return 0;
}

static int process_release_resources(struct pros_process *process) {
    struct pros_vfs_vnode *vnode;
    if (!process) return -1;
    /*
     * Each release below is independently retryable: handle_table_close_all()
     * validates before detaching; vnode_put() either decrements the owned
     * reference or leaves it untouched; address_space_destroy() preserves
     * its root until pending TLB work is acknowledged. The ownership fields
     * themselves record completed stages, so no separate journal is needed.
     */
    if (handle_table_close_all(&process->handles) != 0) return -1;

    vnode = process->cwd_vnode;
    if (vnode) {
        if (vfs_vnode_put(vnode) != PROS_VFS_OK) return -1;
        process->cwd_vnode = 0;
    }
    vnode = process->root_vnode;
    if (vnode) {
        if (vfs_vnode_put(vnode) != PROS_VFS_OK) return -1;
        process->root_vnode = 0;
    }
    process->root_mount = 0;

    if (process->address_space.root)
        return address_space_destroy(&process->address_space);
    return process_address_space_reapable(&process->address_space);
}

int process_init(struct pros_process *process,
                 uint64_t pid,
                 uint32_t security_level) {
    if (!process) return -1;
    if (security_level != PROS_SECURITY_LIMITED &&
        security_level != PROS_SECURITY_SUPER) return -1;

    /*
     * process_init is the constructor for caller-owned storage. Callers
     * legitimately pass an uninitialized stack object (for example the ELF
     * rollback self-test), so initialize the complete object before creating
     * its address space and lock state.
     */
    memset(process, 0, sizeof(*process));
    if (address_space_create(&process->address_space) != 0) return -1;

    object_init(&process->object, PROS_OBJECT_PROCESS);
    process->pid = pid;
    process->parent_pid = 0;
    process->security_level = security_level;
    /*
     * Bootstrap identity: privileged processes map to root; limited
     * processes use their kernel-assigned PID only while it fits the v1
     * 32-bit on-disk UID/GID fields. Unknown identity fails closed.
     */
    process->uid = security_level == PROS_SECURITY_SUPER ? 0u :
        ((pid != 0u && pid < UINT32_MAX) ? (uint32_t)pid : UINT32_MAX);
    process->gid = process->uid;
    /*
     * Filesystem authority is not implied by the legacy security-level label.
     * Until a user/group database exists, use the kernel-assigned nonzero PID
     * as a bootstrap identity; values outside v1 on-disk range fail closed.
     */
    process->fs_identity_valid =
        (pid != 0u && pid < UINT32_MAX) ? 1u : 0u;
    process->fs_uid = process->fs_identity_valid ? (uint32_t)pid : UINT32_MAX;
    process->fs_gid = process->fs_identity_valid ? (uint32_t)pid : UINT32_MAX;
    process->fs_identity_reserved[0] = 0u;
    process->fs_identity_reserved[1] = 0u;
    process->fs_identity_reserved[2] = 0u;
    atomic_init(&process->state, PROS_PROCESS_NEW);
    atomic_init(&process->reaping, 0u);
    process->exit_code = 0;
    atomic_init(&process->quarantined, 0u);
    atomic_init(&process->exec_state, PROS_EXEC_EMPTY);
    atomic_init(&process->spawn_staged, 0u);
    atomic_init(&process->exit_work_queued, 0u);
    process->waiter_thread = 0;
    process->quarantine_previous_state = 0;
    process->user_entry = 0;
    process->user_stack_top = 0;
    process->parent = 0;
    process->next = 0;
    process->capability_policy = (security_level == PROS_SECURITY_SUPER)
        ? PROSENJIT_CAP_RIGHTS_ALL
        : (PROSENJIT_CAP_RIGHTS_ALL & ~PROSENJIT_CAP_ADMIN);
    process->syscall_policy = PROSENJIT_SYSCALL_POLICY_DEFAULT;
    handle_table_init(&process->handles);
    return 0;
}

int process_attach_published_root(struct pros_process *process)
{
    struct pros_rootfs_snapshot snapshot = {0};
    struct pros_vfs_vnode *root = 0;
    struct pros_vfs_vnode *cwd = 0;
    uint64_t flags;
    int rc = -1;

    if (!process || !process_registry_cpu_allowed())
        return -2;
    if (pros_rootfs_snapshot_acquire(&snapshot) != PROS_ROOTFS_OK)
        return -3;

    if (!snapshot.mount || !snapshot.root || snapshot.generation == 0u ||
        snapshot.active != 1u || snapshot.mount->active != 1u ||
        snapshot.mount->root != snapshot.root ||
        !snapshot.root->initialized || snapshot.root->mount != snapshot.mount ||
        snapshot.root->type != PROS_VFS_NODE_DIRECTORY) {
        rc = -4;
        goto out;
    }

    if (vfs_vnode_get(snapshot.root) != PROS_VFS_OK) {
        rc = -5;
        goto out;
    }
    root = snapshot.root;
    if (vfs_vnode_get(snapshot.root) != PROS_VFS_OK) {
        rc = -6;
        goto out;
    }
    cwd = snapshot.root;

    /* The private references are acquired before releasing the global token. */
    if (pros_rootfs_snapshot_release(&snapshot) != PROS_ROOTFS_OK) {
        rc = -7;
        goto out;
    }

    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(process)) {
        rc = -8;
    } else if (!process_is_active(process)) {
        rc = -9;
    } else if (process->root_mount || process->root_vnode || process->cwd_vnode) {
        rc = -10;
    } else {
        process->root_mount = root->mount;
        process->root_vnode = root;
        process->cwd_vnode = cwd;
        root = 0;
        cwd = 0;
        rc = 0;
    }
    pros_ticket_lock_release(&process_registry_lock, flags);

out:
    if (snapshot.active != 0u)
        (void)pros_rootfs_snapshot_release(&snapshot);
    if (cwd)
        (void)vfs_vnode_put(cwd);
    if (root)
        (void)vfs_vnode_put(root);
    return rc;
}

int process_vfs_context_acquire(struct pros_process *process,
                                struct pros_vfs_mount **mount_out,
                                struct pros_vfs_vnode **root_out,
                                struct pros_vfs_vnode **cwd_out)
{
    struct pros_vfs_vnode *root = 0;
    struct pros_vfs_vnode *cwd = 0;
    uint64_t flags;
    int rc = -1;

    if (!process || !mount_out || !root_out || !cwd_out ||
        !process_registry_cpu_allowed())
        return -1;
    *mount_out = 0;
    *root_out = 0;
    *cwd_out = 0;

    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (process_is_registered_locked(process) && process_is_active(process) &&
        process->root_mount && process->root_mount->active == 1u &&
        process->root_vnode && process->cwd_vnode &&
        process->root_vnode->mount == process->root_mount &&
        process->cwd_vnode->mount == process->root_mount &&
        process->root_vnode->type == PROS_VFS_NODE_DIRECTORY &&
        process->cwd_vnode->type == PROS_VFS_NODE_DIRECTORY &&
        vfs_vnode_get(process->root_vnode) == PROS_VFS_OK) {
        root = process->root_vnode;
        if (vfs_vnode_get(process->cwd_vnode) == PROS_VFS_OK) {
            cwd = process->cwd_vnode;
            *mount_out = process->root_mount;
            *root_out = root;
            *cwd_out = cwd;
            root = 0;
            cwd = 0;
            rc = 0;
        }
    }
    pros_ticket_lock_release(&process_registry_lock, flags);

    if (cwd)
        (void)vfs_vnode_put(cwd);
    if (root)
        (void)vfs_vnode_put(root);
    return rc;
}

int process_create(struct pros_process *parent,
                   struct pros_process *child,
                   uint64_t pid,
                   uint32_t security_level)
{
    int rc;
    struct pros_vfs_vnode *release_inherited_root = 0;
    struct pros_process_create_reservation reservation = {
        .pid = pid, .storage = child, .next = 0
    };
    if (!child || pid == 0 || !process_registry_cpu_allowed())
        return -1;

    /*
     * Reserve PID and caller storage in one registry transaction. The
     * stack-owned reservation remains linked while process_init() runs
     * outside the lock, preventing another creator/register from claiming
     * either identity before publication.
     */
    uint64_t admission_flags =
        pros_ticket_lock_acquire(&process_registry_lock);
    int reservation_conflict = process_is_registered_locked(child);
    for (struct pros_process *it = process_list; !reservation_conflict && it;
         it = it->next) {
        if (it->pid == pid)
            reservation_conflict = 1;
    }
    for (struct pros_process_create_reservation *it =
             process_create_reservations; !reservation_conflict && it;
         it = it->next) {
        if (it->pid == pid || it->storage == child)
            reservation_conflict = 1;
    }
    for (uint32_t i = 0u; !reservation_conflict &&
         i < PROS_PROCESS_SPAWN_SLOT_COUNT; ++i) {
        if (process_spawn_slots[i].used && process_spawn_slots[i].pid == pid)
            reservation_conflict = 1;
    }
    if (!reservation_conflict) {
        reservation.next = process_create_reservations;
        process_create_reservations = &reservation;
    }
    pros_ticket_lock_release(&process_registry_lock, admission_flags);
    if (reservation_conflict)
        return -1;

    if (process_init(child, pid, security_level) != 0) {
        admission_flags = pros_ticket_lock_acquire(&process_registry_lock);
        process_create_reservation_remove_locked(&reservation);
        pros_ticket_lock_release(&process_registry_lock, admission_flags);
        return -1;
    }

    child->parent_pid = 0u;
    child->parent = 0;
    __atomic_store_n(&child->state, PROS_PROCESS_READY, __ATOMIC_RELEASE);

    /*
     * Parent admission, reservation consumption and publication are one
     * transaction. No competing registration can claim the PID in between.
     */
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (parent && (!process_is_registered_locked(parent) ||
                   !process_is_active(parent) ||
                   __atomic_load_n(&parent->reaping, __ATOMIC_ACQUIRE) != 0u)) {
        rc = -1;
    } else {
        child->parent = parent;
        child->parent_pid = parent ? parent->pid : 0u;
        rc = 0;
        if (parent && (parent->root_mount || parent->root_vnode ||
                       parent->cwd_vnode)) {
            if (!parent->root_mount || !parent->root_vnode ||
                !parent->cwd_vnode || parent->root_mount->active != 1u ||
                parent->root_vnode->mount != parent->root_mount ||
                parent->cwd_vnode->mount != parent->root_mount ||
                parent->root_vnode->type != PROS_VFS_NODE_DIRECTORY ||
                parent->cwd_vnode->type != PROS_VFS_NODE_DIRECTORY ||
                vfs_vnode_get(parent->root_vnode) != PROS_VFS_OK) {
                rc = -1;
            } else if (vfs_vnode_get(parent->cwd_vnode) != PROS_VFS_OK) {
                release_inherited_root = parent->root_vnode;
                rc = -1;
            } else {
                child->root_mount = parent->root_mount;
                child->root_vnode = parent->root_vnode;
                child->cwd_vnode = parent->cwd_vnode;
            }
        }
        if (rc == 0)
            rc = process_register_locked(child, 1);
    }
    process_create_reservation_remove_locked(&reservation);
    pros_ticket_lock_release(&process_registry_lock, flags);

    if (release_inherited_root)
        (void)vfs_vnode_put(release_inherited_root);
    if (rc != 0) {
        child->parent = 0;
        child->parent_pid = 0u;
        (void)process_release_resources(child);
        return -1;
    }

    /* Clear stale PID-keyed security state before the new lifetime is visible. */
    (void)pros_security_monitor_clear(child->pid);
    return 0;
}

/*
 * Keep a timed-out process in RETRYABLE reaping state. Its run-queue admission
 * remains closed, but a later supervisor retry can finish the same teardown
 * after the missing CPU/operation reference has drained.
 */
static void process_exit_mark_retryable(struct pros_process *process)
{
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (process_is_registered_locked(process) &&
        __atomic_load_n(&process->state, __ATOMIC_ACQUIRE) != PROS_PROCESS_DEAD &&
        __atomic_load_n(&process->state, __ATOMIC_ACQUIRE) != PROS_PROCESS_ZOMBIE &&
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) ==
            PROS_PROCESS_REAP_ACTIVE)
        __atomic_store_n(&process->reaping, PROS_PROCESS_REAP_RETRYABLE,
                         __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, flags);
}

int process_exit(struct pros_process *process, int32_t exit_code)
{
    uint64_t flags;
    struct pros_thread *waiter_thread = 0;
    uint32_t current_cpu_refs = 0u;
    uint32_t reap_state;
    int quiesced = 0;

    if (!process || !process_registry_cpu_allowed())
        return -1;

#ifndef PROSENJIT_HOST_TEST
    {
        uint64_t entry_flags;
        __asm__ volatile ("pushfq; popq %0" : "=r"(entry_flags));
        /* Exit/reap transitions are never entered with maskable IRQs enabled. */
        if (entry_flags & (1ULL << 9))
            return -1;
    }
#endif

    /*
     * Registry admission closes new lookup/attach/current-process publication.
     * Existing AP current_process slots are allowed to drain; they are no
     * longer a reason to reject process exit. The exact reference count must
     * still match registry ownership plus one reference per resident CPU.
     */
    flags = pros_ticket_lock_acquire(&process_registry_lock);
    reap_state = __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE);
    if (!process_is_registered_locked(process) ||
        __atomic_load_n(&process->state, __ATOMIC_ACQUIRE) == PROS_PROCESS_DEAD ||
        __atomic_load_n(&process->state, __ATOMIC_ACQUIRE) == PROS_PROCESS_ZOMBIE ||
        process_exec_state(process) == PROS_EXEC_LOADING ||
        process_exec_state(process) == PROS_EXEC_PUBLISHING ||
        process_exec_state(process) == PROS_EXEC_UNLOADING ||
        process_exec_state(process) == PROS_EXEC_POISONED ||
        (reap_state != PROS_PROCESS_REAP_IDLE &&
         reap_state != PROS_PROCESS_REAP_RETRYABLE) ||
        process_has_children(process) ||
        process_current_count_locked(process, &current_cpu_refs) != 0 ||
        __atomic_load_n(&process->object.refcount, __ATOMIC_ACQUIRE) !=
            1u + current_cpu_refs ||
        object_retain(&process->object) != 0) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    __atomic_store_n(&process->reaping, PROS_PROCESS_REAP_ACTIVE,
                     __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, flags);

    /*
     * The reaping bit prevents new AP scheduling/CR3 admission. If the local
     * CPU itself is resident, leave that address space before terminating
     * thread records. Other CPU slots are retired by the reschedule IPI below.
     */
    if (process_current() == process) {
        process_set_current(0);
        if (process_current() == process)
            goto retryable;
    }

    if (thread_terminate_process(process) != 0)
        goto retryable;

#ifndef PROSENJIT_HOST_TEST
    /* Wake every online peer after all of this process's runnable threads
     * have been removed. Failed ICR sends leave a pending bit for retry. */
    (void)pros_smp_ipi_kick_online_cpus();
#endif

    for (uint32_t spins = 0u; spins < PROS_PROCESS_EXIT_QUIESCE_SPINS; ++spins) {
#ifndef PROSENJIT_HOST_TEST
        if ((spins & (PROS_PROCESS_EXIT_REKICK_INTERVAL - 1u)) == 0u)
            (void)pros_smp_ipi_kick_online_cpus();
#endif
        flags = pros_ticket_lock_acquire(&process_registry_lock);
        current_cpu_refs = 0u;
        int snapshot_valid =
            process_is_registered_locked(process) &&
            __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) ==
                PROS_PROCESS_REAP_ACTIVE &&
            __atomic_load_n(&process->state, __ATOMIC_ACQUIRE) != PROS_PROCESS_DEAD &&
            process_current_count_locked(process, &current_cpu_refs) == 0 &&
            __atomic_load_n(&process->object.refcount, __ATOMIC_ACQUIRE) == 2u;
        pros_ticket_lock_release(&process_registry_lock, flags);

        if (snapshot_valid && current_cpu_refs == 0u &&
            thread_process_reapable(process)) {
            quiesced = 1;
            break;
        }
        __asm__ volatile ("pause" ::: "memory");
    }

    if (!quiesced)
        goto retryable;

    /*
     * Revalidate the final ownership set under the registry lock. The active
     * reaping state has prevented new current-process refs and thread attaches
     * throughout the drain. Thread stack/TSS/pending-slot checks above prove
     * that thread_reap_process() may now reclaim each owned stack exactly once.
     */
    flags = pros_ticket_lock_acquire(&process_registry_lock);
    current_cpu_refs = 0u;
    if (!process_is_registered_locked(process) ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) !=
            PROS_PROCESS_REAP_ACTIVE ||
        __atomic_load_n(&process->state, __ATOMIC_ACQUIRE) == PROS_PROCESS_DEAD ||
        process_current_count_locked(process, &current_cpu_refs) != 0 ||
        current_cpu_refs != 0u ||
        __atomic_load_n(&process->object.refcount, __ATOMIC_ACQUIRE) != 2u) {
        if (process_is_registered_locked(process) &&
            __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) ==
                PROS_PROCESS_REAP_ACTIVE)
            __atomic_store_n(&process->reaping, PROS_PROCESS_REAP_RETRYABLE,
                             __ATOMIC_RELEASE);
        pros_ticket_lock_release(&process_registry_lock, flags);
        (void)object_release(&process->object);
        return -2;
    }

    process->exit_code = exit_code;
    atomic_store_explicit(&process->quarantined, 0u, memory_order_release);
    process->quarantine_previous_state = 0u;
    waiter_thread = process->waiter_thread;
    process->waiter_thread = 0;
    __atomic_store_n(&process->spawn_staged, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&process->exit_work_queued, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&process->state, PROS_PROCESS_ZOMBIE, __ATOMIC_RELEASE);
    __atomic_store_n(&process->reaping, PROS_PROCESS_REAP_IDLE, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, flags);
    /* A wake may be deferred until the scheduler publishes the fresh CPL3
     * interrupt frame; thread_wake() records that edge for scheduler retry. */
    if (waiter_thread)
        (void)thread_wake(waiter_thread);
    (void)object_release(&process->object);
    return 0;

retryable:
    process_exit_mark_retryable(process);
    (void)object_release(&process->object);
    return -2;
}

int process_wait(struct pros_process *parent, uint64_t pid, int32_t *exit_code)
{
    struct pros_process *child;
    int32_t child_exit_code;
    if (!parent || !exit_code || pid == 0u || !process_registry_cpu_allowed())
        return -1;

    /*
     * Acquire both lifetime pins while the registry still proves membership.
     * The caller's parent pointer is never dereferenced before membership is
     * established under the registry lock.
     */
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(parent) || !process_is_active(parent) ||
        __atomic_load_n(&parent->reaping, __ATOMIC_ACQUIRE) != 0u ||
        object_retain(&parent->object) != 0) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    child = process_lookup_locked(pid);
    if (!child || child == parent || child->parent != parent ||
        __atomic_load_n(&child->state, __ATOMIC_ACQUIRE) != PROS_PROCESS_ZOMBIE ||
        (child->waiter_thread && child->waiter_thread != thread_current()) ||
        object_retain(&child->object) != 0) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        (void)object_release(&parent->object);
        return -1;
    }
    child_exit_code = child->exit_code;
    child->waiter_thread = 0;
    pros_ticket_lock_release(&process_registry_lock, flags);

    /*
     * This succeeds only when the registry and this waiter are the child's
     * complete reference set. Any concurrent/current/syscall pin makes reap
     * fail closed; a later wait may retry after that pin is released.
     */
    if (process_reap_claim(parent, child) != 0) {
        (void)object_release(&child->object);
        (void)object_release(&parent->object);
        return -3;
    }

    /*
     * Preflight every remaining owner before the first irreversible release.
     * Reaping blocks new process activity. Pending TLB unmaps are allowed
     * because address_space_destroy() drains their ACKs; CPU residency, pins
     * and a still-loaded local CR3 remain hard admission failures. A partial
     * root/cwd pair is valid only as retry progress after one vnode put
     * succeeded and the next put failed.
     */
    if (handle_table_validate(&child->handles, PROSENJIT_CAP_RIGHTS_ALL) != 0 ||
        process_address_space_reapable(&child->address_space) != 0 ||
        ((child->root_vnode || child->cwd_vnode) && !child->root_mount) ||
        (!child->root_vnode && !child->cwd_vnode && child->root_mount) ||
        (child->root_vnode &&
         (!child->root_vnode->initialized || !child->root_vnode->ops ||
          child->root_vnode->mount != child->root_mount ||
          __atomic_load_n(&child->root_vnode->refcount, __ATOMIC_ACQUIRE) == 0u)) ||
        (child->cwd_vnode &&
         (!child->cwd_vnode->initialized || !child->cwd_vnode->ops ||
          child->cwd_vnode->mount != child->root_mount ||
          __atomic_load_n(&child->cwd_vnode->refcount, __ATOMIC_ACQUIRE) == 0u))) {
        process_reap_unclaim(child);
        (void)object_release(&child->object);
        (void)object_release(&parent->object);
        return -3;
    }

    if (!thread_process_reapable(child) || thread_reap_process(child) != 0) {
        process_reap_unclaim(child);
        (void)object_release(&child->object);
        (void)object_release(&parent->object);
        return -3;
    }

    /* Stack teardown precedes address-space destruction and runs outside locks. */
    if (process_release_resources(child) != 0) {
        process_reap_unclaim(child);
        (void)object_release(&child->object);
        (void)object_release(&parent->object);
        return -4;
    }

    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(child) ||
        __atomic_load_n(&child->reaping, __ATOMIC_ACQUIRE) != 1u ||
        __atomic_load_n(&child->object.refcount, __ATOMIC_ACQUIRE) != 2u) {
        if (process_is_registered_locked(child)) {
            __atomic_store_n(&child->state, PROS_PROCESS_ZOMBIE, __ATOMIC_RELEASE);
            __atomic_store_n(&child->reaping, 0u, __ATOMIC_RELEASE);
        }
        pros_ticket_lock_release(&process_registry_lock, flags);
        (void)object_release(&child->object);
        (void)object_release(&parent->object);
        return -5;
    }
    __atomic_store_n(&child->state, PROS_PROCESS_DEAD, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, flags);

    if (process_unregister_internal(child, 1) != 0) {
        flags = pros_ticket_lock_acquire(&process_registry_lock);
        if (process_is_registered_locked(child)) {
            __atomic_store_n(&child->state, PROS_PROCESS_ZOMBIE, __ATOMIC_RELEASE);
            __atomic_store_n(&child->reaping, 0u, __ATOMIC_RELEASE);
        }
        pros_ticket_lock_release(&process_registry_lock, flags);
        (void)object_release(&child->object);
        (void)object_release(&parent->object);
        return -5;
    }

    *exit_code = child_exit_code;
    /* The registry reference was dropped by unregister; this is the wait pin. */
    (void)object_release(&child->object);
    process_spawn_slot_release_reaped(child);
    (void)object_release(&parent->object);
    return 0;
}

/*
 * Resolve a process-relative/absolute directory and atomically replace its
 * owned cwd reference. The resolver enforces the process root boundary;
 * commit rechecks that the root and cwd snapshot did not change meanwhile.
 */
int process_chdir(struct pros_process *process, const char *path)
{
    struct pros_vfs_mount *mount = 0;
    struct pros_vfs_vnode *root = 0;
    struct pros_vfs_vnode *cwd = 0;
    struct pros_vfs_vnode *target = 0;
    struct pros_vfs_vnode *old_owned_cwd = 0;
    uint64_t flags;
    uint8_t namespace_locked = 0u;
    int rc;

    if (!process || !path)
        return PROS_VFS_EINVAL;
    if (process_current() != process)
        return PROS_VFS_EPERM;
    if (process_vfs_context_acquire(process, &mount, &root, &cwd) != 0)
        return PROS_VFS_EPERM;

    /*
     * This resolver preserves ENOENT/ENOTDIR and checks execute/search on the
     * final directory while the VFS namespace mutation gate is still held.
     */
    rc = vfs_process_chdir_lookup(mount, root, cwd, path, &target);
    if (rc != PROS_VFS_OK)
        goto out;
    namespace_locked = 1u;

    /*
     * Keep namespace admission through the process-registry commit. This
     * serializes the final root/permission validation with rename/chmod and
     * prevents the resolved directory moving outside process_root pre-commit.
     */
    rc = PROS_VFS_EBUSY;
    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (process_is_registered_locked(process) && process_is_active(process) &&
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) == 0u &&
        process->root_mount == mount && process->root_vnode == root &&
        process->cwd_vnode == cwd) {
        old_owned_cwd = process->cwd_vnode;
        process->cwd_vnode = target;
        target = 0; /* Transfer the lookup's owned vnode reference to process. */
        rc = PROS_VFS_OK;
    }
    pros_ticket_lock_release(&process_registry_lock, flags);

    vfs_process_chdir_lookup_end(mount);
    namespace_locked = 0u;
    if (old_owned_cwd && vfs_vnode_put(old_owned_cwd) != PROS_VFS_OK)
        rc = PROS_VFS_EIO;

out:
    if (namespace_locked)
        vfs_process_chdir_lookup_end(mount);
    if (target && vfs_vnode_put(target) != PROS_VFS_OK && rc == PROS_VFS_OK)
        rc = PROS_VFS_EIO;
    if (cwd && vfs_vnode_put(cwd) != PROS_VFS_OK && rc == PROS_VFS_OK)
        rc = PROS_VFS_EIO;
    if (root && vfs_vnode_put(root) != PROS_VFS_OK && rc == PROS_VFS_OK)
        rc = PROS_VFS_EIO;
    return rc;
}


int process_dir_open(struct pros_process *process, const char *path,
                     struct pros_vfs_dir *dir)
{
    struct pros_vfs_mount *mount = 0;
    struct pros_vfs_vnode *root = 0;
    struct pros_vfs_vnode *cwd = 0;
    int rc;

    if (!process || !path || !dir || process_current() != process)
        return -1;
    rc = process_vfs_context_acquire(process, &mount, &root, &cwd);
    if (rc != 0)
        return rc;

    rc = vfs_process_dir_open(mount, root, cwd, path, dir);
    if (vfs_vnode_put(cwd) != PROS_VFS_OK && rc == PROS_VFS_OK) {
        (void)vfs_dir_close(dir);
        rc = -1;
    }
    if (vfs_vnode_put(root) != PROS_VFS_OK && rc == PROS_VFS_OK) {
        (void)vfs_dir_close(dir);
        rc = -1;
    }
    return rc;
}

int process_file_open(struct pros_process *process, const char *path,
                      uint32_t flags, struct pros_vfs_file *file)
{
    struct pros_vfs_mount *mount = 0;
    struct pros_vfs_vnode *root = 0;
    struct pros_vfs_vnode *cwd = 0;
    int rc;

    if (!process || !path || !file || process_current() != process)
        return -1;
    rc = process_vfs_context_acquire(process, &mount, &root, &cwd);
    if (rc != 0)
        return rc;

    rc = vfs_process_file_open(mount, root, cwd, path, flags, file);
    /* The open file owns its own vnode reference; context refs are temporary. */
    if (vfs_vnode_put(cwd) != PROS_VFS_OK && rc == PROS_VFS_OK) {
        (void)vfs_file_close(file);
        rc = -1;
    }
    if (vfs_vnode_put(root) != PROS_VFS_OK && rc == PROS_VFS_OK) {
        (void)vfs_file_close(file);
        rc = -1;
    }
    return rc;
}


static int process_rooted_namespace_mutate(struct pros_process *process,
                                            const char *path,
                                            uint32_t operation)
{
    struct pros_vfs_mount *mount = 0;
    struct pros_vfs_vnode *root = 0;
    struct pros_vfs_vnode *cwd = 0;
    int rc;

    if (!process || !path || process_current() != process)
        return -1;
    rc = process_vfs_context_acquire(process, &mount, &root, &cwd);
    if (rc != 0)
        return rc;

    if (operation == 1u)
        rc = vfs_process_mkdir(mount, root, cwd, path);
    else if (operation == 2u)
        rc = vfs_process_unlink(mount, root, cwd, path);
    else if (operation == 3u)
        rc = vfs_process_rmdir(mount, root, cwd, path);
    else
        rc = PROS_VFS_EINVAL;

    if (vfs_vnode_put(cwd) != PROS_VFS_OK && rc == PROS_VFS_OK)
        rc = PROS_VFS_EIO;
    if (vfs_vnode_put(root) != PROS_VFS_OK && rc == PROS_VFS_OK)
        rc = PROS_VFS_EIO;
    return rc;
}

int process_mkdir(struct pros_process *process, const char *path)
{
    return process_rooted_namespace_mutate(process, path, 1u);
}

int process_unlink(struct pros_process *process, const char *path)
{
    return process_rooted_namespace_mutate(process, path, 2u);
}

int process_rmdir(struct pros_process *process, const char *path)
{
    return process_rooted_namespace_mutate(process, path, 3u);
}

int process_set_state(struct pros_process *process, uint32_t state)
{
    if (!process || state > PROS_PROCESS_DEAD || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_live(process) ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 0u ||
        process_exec_state(process) == PROS_EXEC_LOADING ||
        process_exec_state(process) == PROS_EXEC_PUBLISHING ||
        process_exec_state(process) == PROS_EXEC_UNLOADING ||
        process_exec_state(process) == PROS_EXEC_POISONED ||
        (__atomic_load_n(&process->state, __ATOMIC_ACQUIRE) == PROS_PROCESS_DEAD &&
         state != PROS_PROCESS_DEAD) ||
        (atomic_load_explicit(&process->quarantined, memory_order_acquire) != 0u &&
         state != PROS_PROCESS_BLOCKED)) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    __atomic_store_n(&process->state, state, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, flags);
    return 0;
}

uint32_t process_state(const struct pros_process *process) {
    if (!process_registry_cpu_allowed()) return PROS_PROCESS_DEAD;
    return process_is_live(process) ? process->state : PROS_PROCESS_DEAD;
}

uint64_t process_allowed_capabilities(const struct pros_process *process) {
    if (!process_registry_cpu_allowed()) return 0u;
    return process_is_live(process) ? process->capability_policy : 0;
}

uint64_t process_allowed_syscalls(const struct pros_process *process) {
    if (!process_registry_cpu_allowed()) return 0u;
    return process_is_live(process) ? process->syscall_policy : 0;
}

int process_set_syscall_policy(struct pros_process *process, uint64_t policy) {
    if (!process_registry_cpu_allowed() || !process_is_active(process) ||
        (policy & ~PROSENJIT_SYSCALL_POLICY_ALL) != 0)
        return -1;
    /* Only a Super process may tighten its own policy at this layer. */
    if (process->security_level != PROS_SECURITY_SUPER)
        return -1;
    process->syscall_policy = policy;
    return 0;
}

int process_apply_syscall_policy(struct pros_process *actor,
                                 struct pros_process *target,
                                 uint64_t policy) {
    if (!process_registry_cpu_allowed() ||
        !process_is_active(actor) || !process_is_active(target) ||
        (policy & ~PROSENJIT_SYSCALL_POLICY_ALL) != 0 ||
        actor->security_level != PROS_SECURITY_SUPER)
        return -1;
    target->syscall_policy = policy;
    return 0;
}

int process_grant_handle(struct pros_process *process,
                         struct pros_object *object,
                         uint64_t rights,
                         uint64_t *handle_out) {
    if (!process_registry_cpu_allowed() ||
        !process_is_active(process) || !object || !handle_out || rights == 0 ||
        (rights & ~process->capability_policy) != 0) return -1;
    uint64_t handle = handle_alloc(&process->handles, object, rights);
    if (handle == PROSENJIT_HANDLE_INVALID) return -1;
    *handle_out = handle;
    return 0;
}


int process_check_handle(const struct pros_process *process,
                         uint64_t handle,
                         uint64_t required_rights,
                         uint16_t expected_type) {
    if (!process_registry_cpu_allowed() || !process_is_active(process) ||
        (required_rights & ~process->capability_policy) != 0) return -1;
    return handle_check(&process->handles, handle, required_rights,
                        expected_type);
}

int process_acquire_handle(const struct pros_process *process,
                           uint64_t handle,
                           uint64_t required_rights,
                           uint16_t expected_type,
                           struct pros_object **object_out)
{
    struct pros_object *object;
    if (!object_out)
        return -1;
    *object_out = 0;
    if (!process_registry_cpu_allowed() || !process_is_active(process) ||
        (required_rights & ~process->capability_policy) != 0u)
        return -1;
    object = handle_acquire((struct pros_handle_table *)&process->handles,
                            handle, required_rights, expected_type);
    if (!object)
        return -1;
    *object_out = object;
    return 0;
}

int process_handle_type(const struct pros_process *process,
                        uint64_t handle,
                        uint16_t *type_out)
{
    struct pros_object *object = 0;
    if (!type_out ||
        process_acquire_handle(process, handle, 0u, PROS_OBJECT_NONE,
                               &object) != 0)
        return -1;
    *type_out = __atomic_load_n(&object->type, __ATOMIC_ACQUIRE);
    return object_release(object);
}

int process_close_handle(struct pros_process *process, uint64_t handle) {
    if (!process_registry_cpu_allowed() || !process_is_active(process)) return -1;
    return handle_close(&process->handles, handle);
}

uint64_t process_duplicate_handle(struct pros_process *process,
                                  uint64_t source_handle,
                                  uint64_t requested_rights) {
    if (!process_registry_cpu_allowed() ||
        !process_is_active(process) || requested_rights == 0 ||
        (requested_rights & ~process->capability_policy) != 0)
        return PROSENJIT_HANDLE_INVALID;
    return handle_duplicate(&process->handles, source_handle, requested_rights);
}

uint64_t process_transfer_handle_copy(struct pros_process *source,
                                      struct pros_process *target,
                                      uint64_t source_handle,
                                      uint64_t requested_rights) {
    if (!process_registry_cpu_allowed() ||
        !process_is_active(source) || !process_is_active(target) ||
        source == target || requested_rights == 0 ||
        (requested_rights & ~target->capability_policy) != 0)
        return PROSENJIT_HANDLE_INVALID;

    /*
     * Validate the source generation/TRANSFER authority and attenuate rights
     * while the object layer owns both handle-table locks.
     */
    return handle_transfer_copy(&source->handles, &target->handles,
                                source_handle, requested_rights);
}


uint64_t process_transfer_handle_move(struct pros_process *source,
                                      struct pros_process *target,
                                      uint64_t source_handle,
                                      uint64_t requested_rights) {
    if (!process_registry_cpu_allowed() ||
        !process_is_active(source) || !process_is_active(target) ||
        source == target || requested_rights == 0 ||
        (requested_rights & ~target->capability_policy) != 0)
        return PROSENJIT_HANDLE_INVALID;

    /*
     * The object layer performs the source capability check, attenuates
     * rights, allocates the target handle first, and consumes the source
     * only after the target handle exists.
     */
    return handle_transfer_move(&source->handles, &target->handles,
                                source_handle, requested_rights);
}

void process_set_current(struct pros_process *process)
{
    if (!process_registry_cpu_allowed())
        return;
#ifndef PROSENJIT_HOST_TEST
    uint64_t irq_flags = process_irq_save_disable();
#endif
    struct pros_process *old;
    struct pros_process *next;
    uint64_t lock_flags = pros_ticket_lock_acquire(&process_registry_lock);

    old = process_current_local();
    next = 0;
    if (process && process_is_registered_locked(process) &&
        process_is_active(process) &&
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) == 0u)
        next = process;

    if (next == old) {
        pros_ticket_lock_release(&process_registry_lock, lock_flags);
#ifndef PROSENJIT_HOST_TEST
        process_irq_restore(irq_flags);
#endif
        return;
    }

    /* The CPU-current slot itself owns one process reference. */
    if (next && object_retain(&next->object) != 0) {
        pros_ticket_lock_release(&process_registry_lock, lock_flags);
#ifndef PROSENJIT_HOST_TEST
        process_irq_restore(irq_flags);
#endif
        return;
    }

#ifdef PROSENJIT_HOST_TEST
    /* Host fixtures do not execute privileged CR3 or GS_BASE operations. */
    host_current_process = next;
#else
    {
        struct pros_cpu_local *cpu = kernel_cpu_current_local();
        if (!cpu || cpu->logical_id >= 64u) {
            pros_ticket_lock_release(&process_registry_lock, lock_flags);
            if (next)
                (void)object_release(&next->object);
            process_irq_restore(irq_flags);
            return;
        }

        if (next) {
            if (address_space_cpu_enter(&next->address_space,
                                        cpu->logical_id) != 0) {
                pros_ticket_lock_release(&process_registry_lock, lock_flags);
                (void)object_release(&next->object);
                process_irq_restore(irq_flags);
                return;
            }
            if (address_space_switch(&next->address_space) != 0) {
                (void)address_space_cpu_leave(&next->address_space,
                                              cpu->logical_id);
                pros_ticket_lock_release(&process_registry_lock, lock_flags);
                (void)object_release(&next->object);
                process_irq_restore(irq_flags);
                return;
            }
        } else if (paging_switch_kernel() != 0) {
            pros_ticket_lock_release(&process_registry_lock, lock_flags);
            process_irq_restore(irq_flags);
            return;
        }

        /* Publish this CPU's process only after its CR3 switch succeeded. */
        kernel_cpu_set_current_process(next);
        /* Old residency is retired only after CR3 has changed on this CPU. */
        if (old && (!next || old->address_space.root != next->address_space.root))
            (void)address_space_cpu_leave(&old->address_space,
                                          cpu->logical_id);
    }
#endif
    pros_ticket_lock_release(&process_registry_lock, lock_flags);
    /* Drop the previous CPU-current pin only after publishing the new one. */
    if (old)
        (void)object_release(&old->object);
#ifndef PROSENJIT_HOST_TEST
    process_irq_restore(irq_flags);
#endif
}

struct pros_process *process_current(void)
{
    struct pros_process *process;
    if (!process_registry_cpu_allowed())
        return 0;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    process = process_current_local();
    pros_ticket_lock_release(&process_registry_lock, flags);
    return process;
}

struct pros_process *process_current_retain(void)
{
    struct pros_process *process;
    if (!process_registry_cpu_allowed())
        return 0;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    process = process_current_local();
    if (!process || !process_is_active(process) ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 0u ||
        object_retain(&process->object) != 0)
        process = 0;
    pros_ticket_lock_release(&process_registry_lock, flags);
    return process;
}

static int process_selftest_run(void)
{
    struct pros_process parent;
    struct pros_process child;
    int32_t exit_code = 0;

    if (process_manager_init() != 0)
        return -1;

    /*
     * Deterministically model the interval where a creator owns PID/storage
     * but is still constructing the address space outside the registry lock.
     * Competing creates must fail before process_init() can clear their memory.
     */
    {
        struct pros_process reserved_storage;
        struct pros_process duplicate_pid_storage;
        struct pros_process duplicate_register_storage;
        struct pros_process_create_reservation test_reservation = {
            .pid = 999u, .storage = &reserved_storage, .next = 0
        };
        memset(&reserved_storage, 0x5Au, sizeof(reserved_storage));
        memset(&duplicate_pid_storage, 0xA5, sizeof(duplicate_pid_storage));
        uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
        test_reservation.next = process_create_reservations;
        process_create_reservations = &test_reservation;
        pros_ticket_lock_release(&process_registry_lock, flags);

        int duplicate_pid_rc = process_create(0, &duplicate_pid_storage,
                                              999u, PROS_SECURITY_LIMITED);
        int duplicate_storage_rc = process_create(0, &reserved_storage,
                                                  998u, PROS_SECURITY_LIMITED);
        int reserved_storage_register_rc = process_register(&reserved_storage);
        int duplicate_register_init_rc =
            process_init(&duplicate_register_storage, 999u,
                         PROS_SECURITY_LIMITED);
        int duplicate_register_rc = -1;
        int duplicate_register_cleanup_rc = -1;
        if (duplicate_register_init_rc == 0) {
            duplicate_register_rc = process_register(&duplicate_register_storage);
            duplicate_register_cleanup_rc =
                process_release_resources(&duplicate_register_storage);
            if (duplicate_register_rc == 0 && duplicate_register_cleanup_rc == 0) {
                __atomic_store_n(&duplicate_register_storage.state,
                                 PROS_PROCESS_DEAD, __ATOMIC_RELEASE);
                duplicate_register_cleanup_rc =
                    process_unregister(&duplicate_register_storage);
            }
        }
        int sentinel_ok = 1;
        for (size_t i = 0u; i < sizeof(duplicate_pid_storage); ++i) {
            if (((const unsigned char *)&duplicate_pid_storage)[i] != 0xA5u)
                sentinel_ok = 0;
        }
        for (size_t i = 0u; i < sizeof(reserved_storage); ++i) {
            if (((const unsigned char *)&reserved_storage)[i] != 0x5Au)
                sentinel_ok = 0;
        }
        flags = pros_ticket_lock_acquire(&process_registry_lock);
        process_create_reservation_remove_locked(&test_reservation);
        pros_ticket_lock_release(&process_registry_lock, flags);
        if (duplicate_pid_rc == 0 || duplicate_storage_rc == 0 ||
            reserved_storage_register_rc == 0 || duplicate_register_init_rc != 0 ||
            duplicate_register_rc == 0 ||
            duplicate_register_cleanup_rc != 0 || !sentinel_ok)
            return -15;
    }

    if (process_create(0, &parent, 1001u, PROS_SECURITY_SUPER) != 0)
        return -2;
    if (parent.state != PROS_PROCESS_READY ||
        process_lookup(1001u) != &parent)
        return -3;
    if (process_create(&parent, &child, 1002u, PROS_SECURITY_LIMITED) != 0)
        return -4;
    if (parent.uid != 0u || parent.gid != 0u ||
        child.uid != 1002u || child.gid != 1002u)
        return -30;
    if (!parent.fs_identity_valid || parent.fs_uid != 1001u ||
        parent.fs_gid != 1001u || !child.fs_identity_valid ||
        child.fs_uid != 1002u || child.fs_gid != 1002u)
        return -31;
    if (child.parent != &parent || child.parent_pid != parent.pid)
        return -5;
    if (process_create(&parent, &child, 1002u, PROS_SECURITY_LIMITED) == 0 ||
        child.parent != &parent || child.parent_pid != parent.pid ||
        process_lookup(child.pid) != &child ||
        process_state(&child) != PROS_PROCESS_READY ||
        child.address_space.root == 0 ||
        __atomic_load_n(&child.object.refcount, __ATOMIC_ACQUIRE) != 1u)
        return -6;

    /* Quarantine must prevent an ordinary state transition from escaping
     * the security-enforced BLOCKED state. */
    child.quarantined = 1u;
    child.state = PROS_PROCESS_BLOCKED;
    child.quarantine_previous_state = (uint8_t)PROS_PROCESS_READY + 1u;
    if (process_set_state(&child, PROS_PROCESS_READY) == 0 ||
        process_state(&child) != PROS_PROCESS_BLOCKED)
        return -7;
    child.quarantined = 0u;
    child.quarantine_previous_state = 0u;
    child.state = PROS_PROCESS_READY;

    /* Parent cannot exit while it still has a live child. */
    if (process_exit(&parent, 7) == 0)
        return -7;

    /* Security quarantine metadata must be cleared when a process exits. */
    child.quarantined = 1u;
    child.quarantine_previous_state = (uint8_t)PROS_PROCESS_READY + 1u;
    if (process_exit(&child, 42) != 0 ||
        process_state(&child) != PROS_PROCESS_ZOMBIE ||
        child.quarantined ||
        child.quarantine_previous_state != 0u)
        return -8;
    {
        int wait_rc = process_wait(&parent, child.pid, &exit_code);
        if (wait_rc != 0)
            return -90 + wait_rc;
        if (exit_code != 42)
            return -96;
        if (process_lookup(child.pid) != 0)
            return -97;
    }

    parent.quarantined = 1u;
    parent.quarantine_previous_state = (uint8_t)PROS_PROCESS_READY + 1u;
    if (process_exit(&parent, 7) != 0 ||
        parent.quarantined ||
        parent.quarantine_previous_state != 0u ||
        process_state(&parent) != PROS_PROCESS_ZOMBIE)
        return -10;

    if (process_wait(&parent, child.pid, &exit_code) == 0)
        return -11;
    if (process_wait(&parent, parent.pid, &exit_code) == 0)
        return -12;
    if (process_release_resources(&parent) != 0)
        return -13;
    parent.state = PROS_PROCESS_DEAD;
    if (process_unregister(&parent) != 0)
        return -14;
    return 0;
}


/*
 * Production process_exit()/process_wait() are BSP teardown transactions
 * and require local maskable interrupts to remain disabled. Keep that guard
 * intact and run the lifecycle fixture under the identical precondition.
 */
int process_selftest(void)
{
    if (!process_registry_cpu_allowed()) return -1;
#ifndef PROSENJIT_HOST_TEST
    uint64_t irq_flags = process_irq_save_disable();
    int rc = process_selftest_run();
    process_irq_restore(irq_flags);
    return rc;
#else
    return process_selftest_run();
#endif
}


/* -------------------------------------------------------------------------- */
/* Native process spawn, wait, termination and deferred exit worker.          */
/* -------------------------------------------------------------------------- */

static int process_spawn_string_length(const char *value, uint32_t *length_out)
{
    uint32_t length = 0u;
    if (!value || !length_out)
        return -1;
    while (length <= PROSENJIT_PROCESS_SPAWN_MAX_STRING) {
        if (value[length] == '\0') {
            *length_out = length;
            return 0;
        }
        ++length;
    }
    return -1;
}

static int process_spawn_validate_vectors(const char *const *argv,
                                          uint32_t argc,
                                          const char *const *envp,
                                          uint32_t envc)
{
    uint64_t total = 0u;
    uint32_t length = 0u;
    if (argc > PROSENJIT_PROCESS_SPAWN_MAX_ARGS ||
        envc > PROSENJIT_PROCESS_SPAWN_MAX_ENVS ||
        (argc != 0u && !argv) || (envc != 0u && !envp))
        return -1;
    for (uint32_t i = 0u; i < argc; ++i) {
        if (process_spawn_string_length(argv[i], &length) != 0)
            return -1;
        total += (uint64_t)length + 1u;
        if (total > PROSENJIT_PROCESS_SPAWN_REQUEST_MAX)
            return -1;
    }
    for (uint32_t i = 0u; i < envc; ++i) {
        if (process_spawn_string_length(envp[i], &length) != 0)
            return -1;
        total += (uint64_t)length + 1u;
        if (total > PROSENJIT_PROCESS_SPAWN_REQUEST_MAX)
            return -1;
    }
    return 0;
}

static int process_spawn_read_file(struct pros_process *process,
                                   const char *path,
                                   uint32_t flags,
                                   uint64_t maximum,
                                   uint8_t **bytes_out,
                                   uint64_t *length_out)
{
    struct pros_vfs_file file = {0};
    uint8_t *bytes = 0;
    uint64_t length = 0u;
    uint64_t done = 0u;
    int rc;

    if (!process || !path || path[0] == '\0' || !bytes_out ||
        !length_out || maximum == 0u)
        return PROS_VFS_EINVAL;
    *bytes_out = 0;
    *length_out = 0u;

    rc = process_file_open(process, path, flags, &file);
    if (rc != PROS_VFS_OK)
        return rc < 0 ? rc : PROS_VFS_EIO;
    if (!file.vnode || file.vnode->type != PROS_VFS_NODE_FILE ||
        file.vnode->size == 0u || file.vnode->size > maximum) {
        (void)vfs_file_close(&file);
        return PROS_VFS_EINVAL;
    }
    length = file.vnode->size;
    bytes = (uint8_t *)kmalloc(length);
    if (!bytes) {
        (void)vfs_file_close(&file);
        return PROS_VFS_ENOMEM;
    }

    while (done < length) {
        uint32_t want = (uint32_t)((length - done) > 4096u
                                   ? 4096u : length - done);
        uint32_t got = 0u;
        rc = vfs_file_read(&file, bytes + done, want, &got);
        if (rc != PROS_VFS_OK || got == 0u || got > want) {
            (void)vfs_file_close(&file);
            kfree(bytes);
            return rc == PROS_VFS_OK ? PROS_VFS_EIO : rc;
        }
        done += got;
    }
    {
        uint8_t extra = 0u;
        uint32_t got = 0u;
        rc = vfs_file_read(&file, &extra, 1u, &got);
        if (rc != PROS_VFS_OK || got != 0u) {
            (void)vfs_file_close(&file);
            kfree(bytes);
            return rc == PROS_VFS_OK ? PROS_VFS_EIO : rc;
        }
    }
    rc = vfs_file_close(&file);
    if (rc != PROS_VFS_OK) {
        kfree(bytes);
        return rc;
    }
    *bytes_out = bytes;
    *length_out = length;
    return PROS_VFS_OK;
}

static struct pros_process_spawn_slot *process_spawn_slot_reserve(
    struct pros_process *parent)
{
    struct pros_process_spawn_slot *slot = 0;
    uint64_t flags;
    uint64_t pid;

    if (!parent || !process_registry_cpu_allowed())
        return 0;
    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(parent) || !process_is_active(parent) ||
        __atomic_load_n(&parent->reaping, __ATOMIC_ACQUIRE) != 0u ||
        process_current_local() != parent ||
        next_pid == 0u || next_pid == UINT64_MAX) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return 0;
    }
    for (uint32_t i = 0u; i < PROS_PROCESS_SPAWN_SLOT_COUNT; ++i) {
        if (!process_spawn_slots[i].used) {
            slot = &process_spawn_slots[i];
            break;
        }
    }
    if (!slot) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return 0;
    }

    pid = next_pid;
    for (;;) {
        int collision = 0;
        for (struct pros_process *it = process_list; it; it = it->next) {
            if (it->pid == pid) {
                collision = 1;
                break;
            }
        }
        for (struct pros_process_create_reservation *it =
                 process_create_reservations; !collision && it; it = it->next) {
            if (it->pid == pid)
                collision = 1;
        }
        for (uint32_t i = 0u; !collision &&
             i < PROS_PROCESS_SPAWN_SLOT_COUNT; ++i) {
            if (process_spawn_slots[i].used &&
                process_spawn_slots[i].pid == pid)
                collision = 1;
        }
        if (!collision)
            break;
        if (pid == UINT64_MAX - 1u) {
            pros_ticket_lock_release(&process_registry_lock, flags);
            return 0;
        }
        ++pid;
    }
    if (pid == UINT64_MAX) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return 0;
    }
    *slot = (struct pros_process_spawn_slot){0};
    slot->used = 1u;
    slot->owner_pid = parent->pid;
    slot->pid = pid;
    next_pid = pid + 1u;
    pros_ticket_lock_release(&process_registry_lock, flags);
    return slot;
}

static void process_spawn_slot_release_unregistered(
    struct pros_process_spawn_slot *slot)
{
    uint64_t flags;
    if (!slot)
        return;
    /* Slot allocation and release share the registry lock. */
    flags = pros_ticket_lock_acquire(&process_registry_lock);
    *slot = (struct pros_process_spawn_slot){0};
    pros_ticket_lock_release(&process_registry_lock, flags);
}

static void process_spawn_slot_release_reaped(struct pros_process *process)
{
    if (!process)
        return;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    for (uint32_t i = 0u; i < PROS_PROCESS_SPAWN_SLOT_COUNT; ++i) {
        struct pros_process_spawn_slot *slot = &process_spawn_slots[i];
        if (slot->used && &slot->process == process &&
            __atomic_load_n(&process->state, __ATOMIC_ACQUIRE) ==
                PROS_PROCESS_DEAD) {
            *slot = (struct pros_process_spawn_slot){0};
            break;
        }
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
}

static int process_spawn_register_staged(
    struct pros_process_spawn_slot *slot, struct pros_process *parent)
{
    struct pros_process *child;
    int rc = -1;
    uint64_t flags;

    if (!slot || !slot->used || !parent)
        return -1;
    child = &slot->process;
    if (process_init(child, slot->pid, PROS_SECURITY_LIMITED) != 0)
        return -1;
    slot->initialized = 1u;
    child->parent = parent;
    child->parent_pid = parent->pid;
    child->uid = parent->uid;
    child->gid = parent->gid;
    child->fs_identity_valid = parent->fs_identity_valid;
    child->fs_uid = parent->fs_uid;
    child->fs_gid = parent->fs_gid;
    child->capability_policy =
        parent->capability_policy & ~PROSENJIT_CAP_ADMIN;
    /* Descendants cannot create or terminate further descendants in v1. */
    child->syscall_policy = parent->syscall_policy &
        ~(PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_PROCESS_SPAWN) |
          PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_PROCESS_TERMINATE) |
          PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_PROCESS_SPAWN_CLEANUP_RETRY));
    __atomic_store_n(&child->spawn_staged, 1u, __ATOMIC_RELEASE);

    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (slot->used && slot->pid == child->pid &&
        process_is_registered_locked(parent) && process_is_active(parent) &&
        __atomic_load_n(&parent->reaping, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&parent->exit_work_queued, __ATOMIC_ACQUIRE) == 0u &&
        parent->root_mount && parent->root_mount->active == 1u &&
        parent->root_vnode && parent->cwd_vnode &&
        parent->root_vnode->mount == parent->root_mount &&
        parent->cwd_vnode->mount == parent->root_mount &&
        parent->root_vnode->type == PROS_VFS_NODE_DIRECTORY &&
        parent->cwd_vnode->type == PROS_VFS_NODE_DIRECTORY &&
        vfs_vnode_get(parent->root_vnode) == PROS_VFS_OK) {
        if (vfs_vnode_get(parent->cwd_vnode) == PROS_VFS_OK) {
            child->root_mount = parent->root_mount;
            child->root_vnode = parent->root_vnode;
            child->cwd_vnode = parent->cwd_vnode;
            rc = process_register_locked(child, 0);
            if (rc == 0)
                slot->registered = 1u;
        } else {
            (void)vfs_vnode_put(parent->root_vnode);
        }
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
    return rc;
}

static int process_spawn_queue_exit(struct pros_process *process,
                                    int32_t exit_code)
{
    uint64_t flags;
    if (!process || !process_exit_worker_initialized)
        return -1;
    flags = pros_ticket_lock_acquire(&process_exit_queue_lock);
    if (process_exit_queue_count >= PROS_PROCESS_EXIT_QUEUE_CAPACITY) {
        pros_ticket_lock_release(&process_exit_queue_lock, flags);
        return -1;
    }
    process_exit_queue[process_exit_queue_tail].process = process;
    process_exit_queue[process_exit_queue_tail].exit_code = exit_code;
    process_exit_queue_tail =
        (process_exit_queue_tail + 1u) % PROS_PROCESS_EXIT_QUEUE_CAPACITY;
    ++process_exit_queue_count;
    pros_ticket_lock_release(&process_exit_queue_lock, flags);
#ifndef PROSENJIT_HOST_TEST
    (void)pros_smp_ipi_kick_online_cpus();
#endif
    return 0;
}

#if !defined(PROSENJIT_HOST_TEST) || defined(PROS_PROCESS_TEST_HOOKS)
static int process_exit_queue_pop(struct pros_process_exit_job *job)
{
    uint64_t flags;
    if (!job)
        return -1;
    flags = pros_ticket_lock_acquire(&process_exit_queue_lock);
    /* A failed requeue uses a reserved slot and is serviced before the ring. */
    if (process_exit_retry_job.process) {
        *job = process_exit_retry_job;
        process_exit_retry_job = (struct pros_process_exit_job){0};
        pros_ticket_lock_release(&process_exit_queue_lock, flags);
        return 1;
    }
    if (process_exit_queue_count == 0u) {
        pros_ticket_lock_release(&process_exit_queue_lock, flags);
        return 0;
    }
    *job = process_exit_queue[process_exit_queue_head];
    process_exit_queue[process_exit_queue_head] =
        (struct pros_process_exit_job){0};
    process_exit_queue_head =
        (process_exit_queue_head + 1u) % PROS_PROCESS_EXIT_QUEUE_CAPACITY;
    --process_exit_queue_count;
    pros_ticket_lock_release(&process_exit_queue_lock, flags);
    return 1;
}
#endif

#if defined(PROS_PROCESS_TEST_HOOKS)
void process_test_exit_worker_enable(void)
{
    process_exit_worker_initialized = 1u;
}

int process_test_exit_queue_push(struct pros_process *process, int32_t exit_code)
{
    return process_spawn_queue_exit(process, exit_code);
}

int process_test_exit_queue_pop(struct pros_process **process_out,
                                int32_t *exit_code_out)
{
    struct pros_process_exit_job job = {0};
    int rc;
    if (!process_out || !exit_code_out)
        return -1;
    *process_out = 0;
    *exit_code_out = 0;
    rc = process_exit_queue_pop(&job);
    if (rc > 0) {
        *process_out = job.process;
        *exit_code_out = job.exit_code;
    }
    return rc;
}
#endif

#ifndef PROSENJIT_HOST_TEST
static void process_exit_worker_entry(void)
{
    for (;;) {
        struct pros_process_exit_job job = {0};
        int have_job = process_exit_queue_pop(&job);
        if (have_job <= 0) {
            __asm__ volatile ("sti; hlt; cli" ::: "memory");
            continue;
        }
        if (!job.process)
            continue;
        int rc = process_exit(job.process, job.exit_code);
        if (rc != 0) {
            /*
             * A quiescence timeout is retryable. Keep the process registered
             * and staged/runnable admission closed until a later timer wake
             * retries the exact same teardown transaction.
             */
            uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
            int still_registered = process_is_registered_locked(job.process) &&
                __atomic_load_n(&job.process->state, __ATOMIC_ACQUIRE) !=
                    PROS_PROCESS_ZOMBIE &&
                __atomic_load_n(&job.process->state, __ATOMIC_ACQUIRE) !=
                    PROS_PROCESS_DEAD;
            pros_ticket_lock_release(&process_registry_lock, flags);
            if (still_registered) {
                if (process_spawn_queue_exit(job.process, job.exit_code) != 0) {
                    /*
                     * Producers may refill the ring after this worker pops a
                     * job. Preserve the failed retry in the reserved slot;
                     * process_exit_queue_pop() prioritizes it next iteration.
                     * The single-worker invariant guarantees the slot is empty.
                     */
                    flags = pros_ticket_lock_acquire(&process_exit_queue_lock);
                    process_exit_retry_job = job;
                    pros_ticket_lock_release(&process_exit_queue_lock, flags);
                }
            }
            __asm__ volatile ("sti; hlt; cli" ::: "memory");
        }
    }
}

#endif

int process_loader_worker_init(void)
{
#ifdef PROSENJIT_HOST_TEST
    return -1;
#else
    if (process_exit_worker_initialized)
        return 0;
    if (!process_registry_cpu_allowed() ||
        thread_init_kernel(&process_exit_worker_thread,
                           0x50524F5300000001ULL,
                           (uint64_t)(uintptr_t)process_exit_worker_entry) != 0)
        return -1;
    if (thread_set_state(&process_exit_worker_thread, PROS_THREAD_READY) != 0 ||
        thread_enqueue(&process_exit_worker_thread) != 0) {
        (void)thread_reap_kernel(&process_exit_worker_thread);
        return -1;
    }
    process_exit_worker_initialized = 1u;
    return 0;
#endif
}

static int process_spawn_cleanup_slot(struct pros_process_spawn_slot *slot)
{
    struct pros_process *child;
    int rc;
    if (!slot || !slot->used)
        return -1;
    child = &slot->process;

    if (!slot->registered) {
        if (!slot->initialized) {
            /* process_init failed before the slot acquired an object. */
            process_spawn_slot_release_unregistered(slot);
            return 0;
        }
        rc = process_release_resources(child);
        if (rc != 0)
            return -1;
        (void)object_release(&child->object);
        process_spawn_slot_release_unregistered(slot);
        return 0;
    }

    if (slot->thread_initialized || thread_process_has_live(child)) {
        uint32_t state = process_state(child);
        if (state != PROS_PROCESS_ZOMBIE && state != PROS_PROCESS_DEAD) {
            rc = process_exit(child, -1);
            if (rc != 0)
                return -1;
        }
        if (process_state(child) == PROS_PROCESS_ZOMBIE) {
            int32_t ignored = 0;
            rc = process_wait(slot->process.parent, slot->pid, &ignored);
            return rc;
        }
        return -1;
    }

    rc = process_release_resources(child);
    if (rc != 0)
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(child) ||
        __atomic_load_n(&child->object.refcount, __ATOMIC_ACQUIRE) != 1u) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    child->parent = 0;
    child->parent_pid = 0u;
    child->waiter_thread = 0;
    __atomic_store_n(&child->spawn_staged, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&child->state, PROS_PROCESS_DEAD, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, flags);
    rc = process_unregister_internal(child, 0);
    if (rc == 0)
        process_spawn_slot_release_unregistered(slot);
    return rc;
}

int process_spawn_cleanup_retry(struct pros_process *parent, uint64_t token)
{
    struct pros_process_spawn_slot *slot = 0;
    uint64_t flags;
    int rc;
    if (!parent || token == 0u || process_current() != parent)
        return -1;
    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(parent) || !process_is_active(parent) ||
        __atomic_load_n(&parent->reaping, __ATOMIC_ACQUIRE) != 0u ||
        (parent->syscall_policy & PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_PROCESS_SPAWN_CLEANUP_RETRY)) == 0u) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    for (uint32_t i = 0u; i < PROS_PROCESS_SPAWN_SLOT_COUNT; ++i) {
        struct pros_process_spawn_slot *candidate = &process_spawn_slots[i];
        if (candidate->used && candidate->owner_pid == parent->pid &&
            candidate->cleanup_pending && !candidate->cleanup_busy &&
            candidate->cleanup_token == token) {
            candidate->cleanup_busy = 1u;
            slot = candidate;
            break;
        }
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
    if (!slot)
        return -1;

    rc = process_spawn_cleanup_slot(slot);
    if (rc != 0) {
        flags = pros_ticket_lock_acquire(&process_registry_lock);
        if (slot->used)
            slot->cleanup_busy = 0u;
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    /* Successful cleanup owns and releases the slot inside the helper or
     * process_wait(); do not touch this address again because another spawn
     * may already have reused the slot. */
    return 0;
}

static int process_spawn_mark_cleanup_pending(
    struct pros_process_spawn_slot *slot, uint64_t *token_out)
{
    uint64_t flags;
    if (!slot || !token_out)
        return -1;
    *token_out = 0u;
    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!slot->used) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    if (process_next_cleanup_token == 0u ||
        process_next_cleanup_token >= 0x100000000ULL) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    slot->cleanup_pending = 1u;
    slot->cleanup_busy = 0u;
    slot->cleanup_token = PROS_PROCESS_CLEANUP_TOKEN_BASE |
                          process_next_cleanup_token++;
    *token_out = slot->cleanup_token;
    pros_ticket_lock_release(&process_registry_lock, flags);
    return 0;
}

int process_spawn_path(struct pros_process *parent,
                       const char *image_path,
                       const char *manifest_path,
                       const char *const *argv, uint32_t argc,
                       const char *const *envp, uint32_t envc,
                       uint64_t *pid_out, uint64_t *cleanup_token_out)
{
    struct pros_app_manifest manifest = {0};
    struct pros_elf_load_result elf_result = {0};
    struct pros_process_spawn_slot *slot = 0;
    uint8_t *image = 0;
    uint8_t *manifest_bytes = 0;
    uint64_t image_length = 0u, manifest_length = 0u;
    uint64_t quarantine_id = 0u;
    uint32_t path_length = 0u;
    int parent_pinned = 0;
    int load_started = 0;
    int rc = -1;

    if (pid_out)
        *pid_out = 0u;
    if (cleanup_token_out)
        *cleanup_token_out = 0u;
    if (!parent || !image_path || !manifest_path || !pid_out ||
        !cleanup_token_out ||
        process_spawn_string_length(image_path, &path_length) != 0 ||
        path_length == 0u || path_length >= PROS_VFS_PATH_MAX ||
        process_spawn_string_length(manifest_path, &path_length) != 0 ||
        path_length == 0u || path_length >= PROS_VFS_PATH_MAX ||
        process_spawn_validate_vectors(argv, argc, envp, envc) != 0 ||
        process_current() != parent)
        return -1;

    {
        uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
        if (process_is_registered_locked(parent) && process_is_active(parent) &&
            __atomic_load_n(&parent->reaping, __ATOMIC_ACQUIRE) == 0u &&
            __atomic_load_n(&parent->exit_work_queued, __ATOMIC_ACQUIRE) == 0u &&
            (parent->syscall_policy &
             PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_PROCESS_SPAWN)) != 0u &&
            object_retain(&parent->object) == 0)
            parent_pinned = 1;
        pros_ticket_lock_release(&process_registry_lock, flags);
    }
    if (!parent_pinned)
        return -1;

    /* O_EXEC is enforced by the VFS before the executable bytes are copied. */
    rc = process_spawn_read_file(parent, image_path,
            PROS_VFS_O_READ | PROS_VFS_O_EXEC,
            PROS_APP_MANIFEST_MAX_IMAGE_BYTES, &image, &image_length);
    if (rc != PROS_VFS_OK)
        goto out;
    rc = process_spawn_read_file(parent, manifest_path, PROS_VFS_O_READ,
            PROS_APP_MANIFEST_BYTES, &manifest_bytes, &manifest_length);
    if (rc != PROS_VFS_OK)
        goto out;
    if (manifest_length != PROS_APP_MANIFEST_BYTES ||
        pros_app_manifest_parse(manifest_bytes, manifest_length,
                                &manifest) != PROS_APP_MANIFEST_OK ||
        pros_app_manifest_verify(&manifest, image, image_length) !=
            PROS_APP_MANIFEST_OK ||
        pros_elf_validate(image, image_length) != PROS_ELF_OK) {
        rc = -2;
        goto out;
    }

    slot = process_spawn_slot_reserve(parent);
    if (!slot) {
        rc = -3;
        goto out;
    }
    rc = process_spawn_register_staged(slot, parent);
    if (rc != 0)
        goto cleanup;

    if (process_exec_load_begin(&slot->process) != 0) {
        rc = -4;
        goto cleanup;
    }
    load_started = 1;
    rc = pros_elf_load_with_args(&slot->process, image, image_length,
                                 argv, argc, envp, envc, &elf_result);
    if (rc == PROS_ELF_EROLLBACK) {
        (void)process_exec_load_poison(&slot->process);
        load_started = 0;
        rc = -5;
        goto cleanup;
    }
    if (process_exec_load_finish(&slot->process,
                                 rc == PROS_ELF_OK) != 0) {
        (void)process_exec_load_poison(&slot->process);
        load_started = 0;
        rc = -5;
        goto cleanup;
    }
    load_started = 0;
    if (rc != PROS_ELF_OK) {
        rc = -6;
        goto cleanup;
    }
    __atomic_store_n(&slot->process.state, PROS_PROCESS_READY,
                     __ATOMIC_RELEASE);

    rc = pros_app_manifest_admit(&manifest, image, image_length,
                                 &slot->process, timer_ticks(),
                                 &quarantine_id);
    if (rc != PROS_APP_MANIFEST_OK) {
        rc = -7;
        goto cleanup;
    }

    if (thread_init_user(&slot->thread, &slot->process, slot->pid) != 0) {
        slot->thread_initialized =
            (uint8_t)(thread_process_has_live(&slot->process) != 0);
        rc = -8;
        goto cleanup;
    }
    slot->thread_initialized = 1u;

    {
        uint64_t publish_flags = 0u;
        if (process_thread_publish_begin(&slot->process,
                                         &publish_flags) != 0) {
            rc = -9;
            goto cleanup;
        }
        __atomic_store_n(&slot->process.spawn_staged, 0u, __ATOMIC_RELEASE);
        if (thread_enqueue(&slot->thread) != 0) {
            __atomic_store_n(&slot->process.spawn_staged, 1u,
                             __ATOMIC_RELEASE);
            process_thread_publish_end(publish_flags);
            rc = -10;
            goto cleanup;
        }
        process_thread_publish_end(publish_flags);
    }

    *pid_out = slot->pid;
    rc = 0;
    goto out;

cleanup:
    if (load_started) {
        if (process_exec_load_finish(&slot->process, 0) != 0)
            (void)process_exec_load_poison(&slot->process);
    }
    if (slot && slot->used) {
        if (process_spawn_cleanup_slot(slot) != 0) {
            uint64_t token = 0u;
            if (process_spawn_mark_cleanup_pending(slot, &token) == 0)
                *cleanup_token_out = token;
            else
                *cleanup_token_out = 0u;
            if (rc == 0)
                rc = -11;
        }
    }

out:
    if (image)
        kfree(image);
    if (manifest_bytes)
        kfree(manifest_bytes);
    if (parent_pinned)
        (void)object_release(&parent->object);
    (void)quarantine_id;
    return rc;
}

int process_wait_block_current(struct pros_process *parent, uint64_t pid,
                               struct pros_thread *thread,
                               int32_t *exit_code, uint8_t *blocked_out)
{
    struct pros_process *child = 0;
    uint64_t flags;
    if (blocked_out)
        *blocked_out = 0u;
    if (!parent || !thread || !exit_code || !blocked_out || pid == 0u ||
        !process_registry_cpu_allowed() || process_current() != parent ||
        thread_current() != thread || thread->process != parent)
        return -1;

    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(parent) || !process_is_active(parent) ||
        __atomic_load_n(&parent->reaping, __ATOMIC_ACQUIRE) != 0u ||
        (parent->syscall_policy & PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_PROCESS_WAIT)) == 0u) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    child = process_lookup_locked(pid);
    if (!child || child == parent || child->parent != parent ||
        __atomic_load_n(&child->spawn_staged, __ATOMIC_ACQUIRE) != 0u) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    if (__atomic_load_n(&child->state, __ATOMIC_ACQUIRE) ==
        PROS_PROCESS_ZOMBIE) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return process_wait(parent, pid, exit_code);
    }
    if (__atomic_load_n(&child->state, __ATOMIC_ACQUIRE) == PROS_PROCESS_DEAD ||
        child->waiter_thread || thread->state != PROS_THREAD_RUNNING ||
        thread->wait_channel || thread->blocked_syscall != 0u ||
        __atomic_load_n(&thread->blocked_object, __ATOMIC_ACQUIRE) != 0) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    child->waiter_thread = thread;
    thread->blocked_syscall = PROSENJIT_SYS_PROCESS_WAIT;
    if (thread_block(child) != 0) {
        child->waiter_thread = 0;
        thread->blocked_syscall = 0u;
        atomic_store_explicit(&thread->blocked_wait_kind,
                              PROS_THREAD_WAIT_NONE, memory_order_release);
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    /* Distinguish this process pointer from an IPC channel wait target. */
    atomic_store_explicit(&thread->blocked_wait_kind,
                          PROS_THREAD_WAIT_CHILD, memory_order_release);
    *blocked_out = 1u;
    pros_ticket_lock_release(&process_registry_lock, flags);
    return 0;
}

void process_cancel_child_wait(struct pros_thread *thread)
{
    if (!thread || !process_registry_cpu_allowed())
        return;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    for (struct pros_process *it = process_list; it; it = it->next) {
        if (it->waiter_thread == thread)
            it->waiter_thread = 0;
    }
    /*
     * A scheduler-side invalid-frame path may retire a blocked WAIT caller.
     * Remove the process pointer from its generic wait_channel as well; it is
     * not an IPC channel and must never survive into thread_reap_process().
     */
    if (__atomic_load_n(&thread->blocked_wait_kind, __ATOMIC_ACQUIRE) ==
        PROS_THREAD_WAIT_CHILD) {
        thread->wait_channel = 0;
        __atomic_store_n(&thread->blocked_wait_kind, PROS_THREAD_WAIT_NONE,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&thread->wait_wake_pending, 0u, __ATOMIC_RELEASE);
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
}

int process_terminate_child(struct pros_process *parent,
                            uint64_t pid, int32_t exit_code)
{
    struct pros_process *child = 0;
    uint64_t flags;
    int rc;
    if (!parent || pid == 0u || pid == parent->pid ||
        !process_registry_cpu_allowed() || process_current() != parent ||
        !process_exit_worker_initialized)
        return -1;
    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(parent) || !process_is_active(parent) ||
        __atomic_load_n(&parent->reaping, __ATOMIC_ACQUIRE) != 0u ||
        (parent->syscall_policy &
         PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_PROCESS_TERMINATE)) == 0u) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    child = process_lookup_locked(pid);
    if (!child || child->parent != parent ||
        __atomic_load_n(&child->spawn_staged, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&child->state, __ATOMIC_ACQUIRE) == PROS_PROCESS_ZOMBIE ||
        __atomic_load_n(&child->exit_work_queued, __ATOMIC_ACQUIRE) != 0u ||
        process_has_children(child) ||
        process_exec_state(child) != PROS_EXEC_SPENT) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    __atomic_store_n(&child->exit_work_queued, 1u, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, flags);

    rc = process_spawn_queue_exit(child, exit_code);
    if (rc != 0) {
        flags = pros_ticket_lock_acquire(&process_registry_lock);
        if (process_is_registered_locked(child))
            __atomic_store_n(&child->exit_work_queued, 0u, __ATOMIC_RELEASE);
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -2; /* Bounded exit queue is temporarily full. */
    }
    return 0;
}

int process_request_user_exit(struct pros_process *process, int32_t exit_code)
{
    struct pros_thread *thread;
    uint64_t flags;
    int rc;
    if (!process || !process_exit_worker_initialized ||
        process_current() != process)
        return -1;
    thread = thread_current();
    if (!thread || thread->process != process ||
        __atomic_load_n(&thread->state, __ATOMIC_ACQUIRE) != PROS_THREAD_RUNNING)
        return -1;

    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(process) || !process_is_active(process) ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 0u ||
        process_exec_state(process) != PROS_EXEC_SPENT ||
        (process->syscall_policy & PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_PROCESS_EXIT)) == 0u ||
        __atomic_load_n(&process->exit_work_queued, __ATOMIC_ACQUIRE) != 0u ||
        process_has_children(process)) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    __atomic_store_n(&process->exit_work_queued, 1u, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, flags);

    /*
     * Block the caller before publishing the exit job. This prevents the
     * worker from beginning teardown while this syscall's thread is RUNNING.
     */
    if (thread_block_current() != 0) {
        flags = pros_ticket_lock_acquire(&process_registry_lock);
        if (process_is_registered_locked(process))
            __atomic_store_n(&process->exit_work_queued, 0u, __ATOMIC_RELEASE);
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    rc = process_spawn_queue_exit(process, exit_code);
    if (rc != 0) {
        int unblock_rc = thread_unblock_current();
        if (unblock_rc != 0)
            (void)thread_wake(thread);
        flags = pros_ticket_lock_acquire(&process_registry_lock);
        if (process_is_registered_locked(process))
            __atomic_store_n(&process->exit_work_queued, 0u, __ATOMIC_RELEASE);
        pros_ticket_lock_release(&process_registry_lock, flags);
        return unblock_rc == 0 ? -2 : -1;
    }
    return 0;
}
