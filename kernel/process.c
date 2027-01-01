#include "process.h"
#include <string.h>
#include "../../include/abi/syscall.h"
#include "../../include/abi/capability.h"
#include "paging.h"
#include "thread.h"
#include "security_monitor.h"
#include "ticket_lock.h"
#include "scheduler_cpu_admission.h"
#include "rootfs.h"
#include "vfs.h"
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
#if defined(PROSENJIT_TEST_BOOT)
static volatile uint32_t process_test_fail_root_vnode_put;
static volatile uint32_t process_test_fail_address_space_destroy;
void process_test_fail_next_root_vnode_put(void)
{
    __atomic_store_n(&process_test_fail_root_vnode_put, 1u, __ATOMIC_RELEASE);
}
#endif
#if defined(PROS_PROCESS_TEST_HOOKS)
static volatile uint32_t process_test_fail_unregister_after_release;
void process_test_fail_next_unregister_after_release(void)
{
    __atomic_store_n(&process_test_fail_unregister_after_release, 1u,
                     __ATOMIC_RELEASE);
}
#endif
#if defined(PROSENJIT_TEST_BOOT)
static void process_test_vnode_release(struct pros_vfs_vnode *vnode)
{
    if (vnode)
        __atomic_store_n(&vnode->initialized, 0u, __ATOMIC_RELEASE);
}
static const struct pros_vfs_vnode_ops process_test_vnode_ops = {
    .release = process_test_vnode_release
};
#endif
static int process_has_children(const struct pros_process *process);
static struct pros_process *process_list;
static uint64_t next_pid = 1;
static struct pros_ticket_lock process_registry_lock =
    PROS_TICKET_LOCK_INITIALIZER;

/* Reserve caller storage and PID before process_init() clears the object. */
#define PROS_PROCESS_CREATE_RESERVATIONS 128u
struct pros_process_create_reservation {
    struct pros_process *storage;
    uint64_t pid;
};
static struct pros_process_create_reservation
    process_create_reservations[PROS_PROCESS_CREATE_RESERVATIONS];

static int process_create_reserve_locked(struct pros_process *storage,
                                         uint64_t pid)
{
    uint32_t free_slot = PROS_PROCESS_CREATE_RESERVATIONS;
    for (uint32_t i = 0u; i < PROS_PROCESS_CREATE_RESERVATIONS; ++i) {
        struct pros_process_create_reservation *r =
            &process_create_reservations[i];
        struct pros_process *owner =
            __atomic_load_n(&r->storage, __ATOMIC_ACQUIRE);
        if (owner && (owner == storage || r->pid == pid))
            return -1;
        if (!owner && free_slot == PROS_PROCESS_CREATE_RESERVATIONS)
            free_slot = i;
    }
    for (struct pros_process *it = process_list; it; it = it->next)
        if (it == storage || it->pid == pid)
            return -1;
    if (free_slot == PROS_PROCESS_CREATE_RESERVATIONS)
        return -1;
    process_create_reservations[free_slot].pid = pid;
    __atomic_store_n(&process_create_reservations[free_slot].storage,
                     storage, __ATOMIC_RELEASE);
    return 0;
}

static void process_create_unreserve_locked(struct pros_process *storage,
                                            uint64_t pid)
{
    for (uint32_t i = 0u; i < PROS_PROCESS_CREATE_RESERVATIONS; ++i) {
        struct pros_process_create_reservation *r =
            &process_create_reservations[i];
        if (__atomic_load_n(&r->storage, __ATOMIC_ACQUIRE) == storage &&
            r->pid == pid) {
            __atomic_store_n(&r->storage, 0, __ATOMIC_RELEASE);
            r->pid = 0u;
            return;
        }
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
        uint32_t state = __atomic_load_n(&it->state, __ATOMIC_ACQUIRE);
        if (it->pid == pid && state != PROS_PROCESS_NEW &&
            state != PROS_PROCESS_DEAD &&
            __atomic_load_n(&it->reaping, __ATOMIC_ACQUIRE) == 0u)
            return it;
    }
    return 0;
}

static int process_register_locked(struct pros_process *process,
                                   int allow_create_reservation)
{
    if (!process_is_live(process) || process->pid == 0 ||
        process_is_registered_locked(process))
        return -1;
    int owns_reservation = 0;
    for (uint32_t i = 0u; i < PROS_PROCESS_CREATE_RESERVATIONS; ++i) {
        struct pros_process_create_reservation *r =
            &process_create_reservations[i];
        struct pros_process *owner =
            __atomic_load_n(&r->storage, __ATOMIC_ACQUIRE);
        if (owner && (owner == process || r->pid == process->pid)) {
            if (!allow_create_reservation || owner != process ||
                r->pid != process->pid)
                return -1;
            owns_reservation = 1;
        }
    }
    if (allow_create_reservation && !owns_reservation)
        return -1;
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
        (!process_is_registered_locked(process) || !process_is_active(process) ||
         __atomic_load_n(&process->state, __ATOMIC_ACQUIRE) == PROS_PROCESS_NEW)) {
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
    if (process_is_registered_locked(process) && process_is_active(process) &&
        (__atomic_load_n(&process->state, __ATOMIC_ACQUIRE) ==
             PROS_PROCESS_READY ||
         __atomic_load_n(&process->state, __ATOMIC_ACQUIRE) ==
             PROS_PROCESS_NEW) &&
        atomic_load_explicit(&process->quarantined, memory_order_acquire) == 0u &&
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
 * Thread stack cleanup may be requested by process_wait/unregister as well as
 * by the early /init rollback path. Claim a separate one-shot owner under the
 * same registry lock that serializes process attach/scheduler admission.
 */
int process_thread_reap_begin(struct pros_process *process,
                              uint32_t *previous_reap_state)
{
    uint64_t flags;
    uint32_t reap_state;
    uint32_t expected = 0u;
    if (!process || !previous_reap_state || !process_registry_cpu_allowed())
        return -1;

    flags = pros_ticket_lock_acquire(&process_registry_lock);
    reap_state = __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE);
    if (!process_is_registered_locked(process) ||
        !process_is_live(process) ||
        (reap_state != PROS_PROCESS_REAP_IDLE &&
         reap_state != PROS_PROCESS_REAP_ACTIVE &&
         reap_state != PROS_PROCESS_REAP_RETRYABLE) ||
        !__atomic_compare_exchange_n(&process->thread_reap_claim,
            &expected, 1u, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    *previous_reap_state = reap_state;
    if (reap_state != PROS_PROCESS_REAP_ACTIVE)
        __atomic_store_n(&process->reaping, PROS_PROCESS_REAP_ACTIVE,
                         __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, flags);
    return 0;
}

void process_thread_reap_end(struct pros_process *process,
                             uint32_t previous_reap_state)
{
    if (!process || !process_registry_cpu_allowed())
        return;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (__atomic_load_n(&process->thread_reap_claim, __ATOMIC_ACQUIRE) == 1u) {
        if (process_is_registered_locked(process) &&
            __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) ==
                PROS_PROCESS_REAP_ACTIVE &&
            previous_reap_state <= PROS_PROCESS_REAP_RETRYABLE)
            __atomic_store_n(&process->reaping, previous_reap_state,
                             __ATOMIC_RELEASE);
        __atomic_store_n(&process->thread_reap_claim, 0u, __ATOMIC_RELEASE);
    }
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
    struct pros_process **link;
    uint32_t expected_refs = reap_owner ? 2u : 1u;
    if (!process || !process_registry_cpu_allowed())
        return -1;
#if defined(PROS_PROCESS_TEST_HOOKS)
    /* Inject the late failure after process_wait() has released every resource. */
    if (reap_owner &&
        __atomic_exchange_n(&process_test_fail_unregister_after_release, 0u,
                            __ATOMIC_ACQ_REL) != 0u)
        return -1;
#endif

    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(process) ||
        __atomic_load_n(&process->state, __ATOMIC_ACQUIRE) != PROS_PROCESS_DEAD ||
        process->address_space.root != 0 || process->root_mount ||
        process->root_vnode || process->cwd_vnode ||
        __atomic_load_n(&process->resource_cleanup_state, __ATOMIC_ACQUIRE) !=
            PROS_PROCESS_RESOURCE_ALL_RELEASED ||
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
        __atomic_load_n(&process->resource_cleanup_state, __ATOMIC_ACQUIRE) !=
            PROS_PROCESS_RESOURCE_ALL_RELEASED ||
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

static int process_thread_attach_begin_internal(
    struct pros_process *process, int user_publication)
{
    int rc = -1;
    uint8_t exec_state;
    if (!process || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    exec_state = process_exec_state(process);
    if (process_is_registered_locked(process) && process_is_active(process) &&
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) == 0u &&
        (user_publication ? exec_state == PROS_EXEC_PUBLISHING :
         (exec_state == PROS_EXEC_EMPTY || exec_state == PROS_EXEC_SPENT)) &&
        __atomic_load_n(&process->quarantined, __ATOMIC_ACQUIRE) == 0u &&
        object_retain(&process->object) == 0)
        rc = 0;
    pros_ticket_lock_release(&process_registry_lock, flags);
    return rc;
}

static int process_thread_attach_lock_internal(
    struct pros_process *process, uint64_t *irq_flags_out,
    int user_publication)
{
    uint8_t exec_state;
    if (!process || !irq_flags_out || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    exec_state = process_exec_state(process);
    if (!process_is_registered_locked(process) || !process_is_active(process) ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 0u ||
        (user_publication ? exec_state != PROS_EXEC_PUBLISHING :
         (exec_state != PROS_EXEC_EMPTY && exec_state != PROS_EXEC_SPENT)) ||
        __atomic_load_n(&process->quarantined, __ATOMIC_ACQUIRE) != 0u) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    *irq_flags_out = flags;
    return 0; /* Caller owns process_registry_lock until attach_unlock(). */
}

int process_thread_attach_begin(struct pros_process *process)
{
    return process_thread_attach_begin_internal(process, 0);
}

int process_thread_attach_begin_user(struct pros_process *process)
{
    return process_thread_attach_begin_internal(process, 1);
}

int process_thread_attach_lock(struct pros_process *process,
                               uint64_t *irq_flags_out)
{
    return process_thread_attach_lock_internal(process, irq_flags_out, 0);
}

int process_thread_attach_lock_user(struct pros_process *process,
                                    uint64_t *irq_flags_out)
{
    return process_thread_attach_lock_internal(process, irq_flags_out, 1);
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
 * A null address-space root is a completed-release marker only when all of
 * its secondary ownership lists, CPU pins and destroy gate are also retired.
 */
static int process_address_space_released(
    const struct pros_address_space *space)
{
    return space && !space->root && !space->owned_pages &&
        !space->pending_unmaps &&
        __atomic_load_n(&space->active_cpu_mask, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&space->user_range_pins, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&space->destroying, __ATOMIC_ACQUIRE) == 0u;
}

static int process_release_resources(struct pros_process *process)
{
    struct pros_vfs_vnode *vnode;
    uint32_t cleaned;
    if (!process)
        return -1;
    cleaned = __atomic_load_n(&process->resource_cleanup_state,
                              __ATOMIC_ACQUIRE);
    if (cleaned & ~PROS_PROCESS_RESOURCE_ALL_RELEASED)
        return -1;

    /* close_all is idempotent for the already-empty table. */
    if (handle_table_close_all(&process->handles) != 0)
        return -1;
    __atomic_fetch_or(&process->resource_cleanup_state,
                      PROS_PROCESS_RESOURCE_HANDLES_RELEASED,
                      __ATOMIC_RELEASE);

    cleaned = __atomic_load_n(&process->resource_cleanup_state,
                              __ATOMIC_ACQUIRE);
    if (!(cleaned & PROS_PROCESS_RESOURCE_CWD_RELEASED)) {
        vnode = process->cwd_vnode;
        if (vnode && vfs_vnode_put(vnode) != PROS_VFS_OK)
            return -1;
        process->cwd_vnode = 0;
        __atomic_fetch_or(&process->resource_cleanup_state,
                          PROS_PROCESS_RESOURCE_CWD_RELEASED,
                          __ATOMIC_RELEASE);
    } else if (process->cwd_vnode) {
        return -1;
    }

    cleaned = __atomic_load_n(&process->resource_cleanup_state,
                              __ATOMIC_ACQUIRE);
    if (!(cleaned & PROS_PROCESS_RESOURCE_ROOT_RELEASED)) {
        vnode = process->root_vnode;
        if (vnode) {
#if defined(PROSENJIT_TEST_BOOT)
            if (__atomic_exchange_n(&process_test_fail_root_vnode_put, 0u,
                                    __ATOMIC_ACQ_REL) != 0u)
                return -1;
#endif
            if (vfs_vnode_put(vnode) != PROS_VFS_OK)
                return -1;
        }
        process->root_vnode = 0;
        __atomic_fetch_or(&process->resource_cleanup_state,
                          PROS_PROCESS_RESOURCE_ROOT_RELEASED,
                          __ATOMIC_RELEASE);
    } else if (process->root_vnode) {
        return -1;
    }

    cleaned = __atomic_load_n(&process->resource_cleanup_state,
                              __ATOMIC_ACQUIRE);
    if (!(cleaned & PROS_PROCESS_RESOURCE_MOUNT_RELEASED)) {
        if (process->root_vnode || process->cwd_vnode)
            return -1;
        process->root_mount = 0;
        __atomic_fetch_or(&process->resource_cleanup_state,
                          PROS_PROCESS_RESOURCE_MOUNT_RELEASED,
                          __ATOMIC_RELEASE);
    } else if (process->root_mount) {
        return -1;
    }

    cleaned = __atomic_load_n(&process->resource_cleanup_state,
                              __ATOMIC_ACQUIRE);
    if (!(cleaned & PROS_PROCESS_RESOURCE_ADDRESS_SPACE_RELEASED)) {
        if (process->address_space.root) {
#if defined(PROSENJIT_TEST_BOOT)
            if (__atomic_exchange_n(&process_test_fail_address_space_destroy,
                                    0u, __ATOMIC_ACQ_REL) != 0u)
                return -1;
#endif
            if (address_space_destroy(&process->address_space) != 0)
                return -1;
        }
        if (!process_address_space_released(&process->address_space))
            return -1;
        __atomic_fetch_or(&process->resource_cleanup_state,
                          PROS_PROCESS_RESOURCE_ADDRESS_SPACE_RELEASED,
                          __ATOMIC_RELEASE);
    } else if (!process_address_space_released(&process->address_space)) {
        return -1;
    }

    cleaned = __atomic_load_n(&process->resource_cleanup_state,
                              __ATOMIC_ACQUIRE);
    return cleaned == PROS_PROCESS_RESOURCE_ALL_RELEASED &&
           !process->root_mount && !process->root_vnode &&
           !process->cwd_vnode &&
           process_address_space_released(&process->address_space)
        ? 0 : -1;
}

#if defined(PROS_PROCESS_TEST_HOOKS)
/*
 * Test-only entry to the production owner cleanup transaction. This keeps
 * tests from reaching the private static helper or widening the production
 * process API; process_unregister() still validates the completed ledger.
 */
int process_test_release_resources(struct pros_process *process)
{
    return process_release_resources(process);
}
#endif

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
    atomic_init(&process->thread_reap_claim, 0u);
    atomic_init(&process->resource_cleanup_state, 0u);
    process->exit_code = 0;
    atomic_init(&process->quarantined, 0u);
    atomic_init(&process->exec_state, PROS_EXEC_EMPTY);
    atomic_init(&process->execution_authority_valid, 0u);
    process->delegable_capability_policy = 0u;
    process->delegable_syscall_policy = 0u;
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

static int process_create_internal(struct pros_process *parent,
                                   struct pros_process *child,
                                   uint64_t pid,
                                   uint32_t security_level,
                                   int staged)
{
    int rc;
    struct pros_vfs_vnode *release_inherited_root = 0;
    if (!child || pid == 0 || !process_registry_cpu_allowed())
        return -1;

    uint64_t admission_flags =
        pros_ticket_lock_acquire(&process_registry_lock);
    rc = process_create_reserve_locked(child, pid);
    pros_ticket_lock_release(&process_registry_lock, admission_flags);
    if (rc != 0)
        return -1;

    if (process_init(child, pid, security_level) != 0) {
        admission_flags = pros_ticket_lock_acquire(&process_registry_lock);
        process_create_unreserve_locked(child, pid);
        pros_ticket_lock_release(&process_registry_lock, admission_flags);
        return -1;
    }

    child->parent_pid = 0u;
    child->parent = 0;
    __atomic_store_n(&child->state,
                     staged ? PROS_PROCESS_NEW : PROS_PROCESS_READY,
                     __ATOMIC_RELEASE);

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
    process_create_unreserve_locked(child, pid);
    pros_ticket_lock_release(&process_registry_lock, flags);

    if (release_inherited_root)
        (void)vfs_vnode_put(release_inherited_root);
    if (rc != 0) {
        child->parent = 0;
        child->parent_pid = 0u;
        (void)process_release_resources(child);
        return -1;
    }
    (void)pros_security_monitor_clear(child->pid);
    return 0;
}

int process_create(struct pros_process *parent, struct pros_process *child,
                   uint64_t pid, uint32_t security_level)
{
    return process_create_internal(parent, child, pid, security_level, 0);
}

int process_create_staged(struct pros_process *parent, struct pros_process *child,
                          uint64_t pid, uint32_t security_level)
{
    return process_create_internal(parent, child, pid, security_level, 1);
}

int process_commit_staged(struct pros_process *child)
{
    int rc = -1;
    if (!child || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (process_is_registered_locked(child) &&
        __atomic_load_n(&child->state, __ATOMIC_ACQUIRE) == PROS_PROCESS_NEW &&
        __atomic_load_n(&child->reaping, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&child->quarantined, __ATOMIC_ACQUIRE) == 0u &&
        thread_process_has_live(child) != 0 &&
        !thread_process_is_current(child)) {
        __atomic_store_n(&child->state, PROS_PROCESS_READY, __ATOMIC_RELEASE);
        rc = 0;
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
    return rc;
}

int process_abort_staged(struct pros_process *child)
{
    if (!child || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    uint32_t state = __atomic_load_n(&child->state, __ATOMIC_ACQUIRE);
    if (!process_is_registered_locked(child) ||
        (state != PROS_PROCESS_NEW && state != PROS_PROCESS_DEAD) ||
        __atomic_load_n(&child->reaping, __ATOMIC_ACQUIRE) != 0u ||
        process_has_children(child) || thread_process_has_live(child) ||
        thread_process_is_current(child)) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    __atomic_store_n(&child->state, PROS_PROCESS_DEAD, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, flags);
    if (process_release_resources(child) != 0)
        return -1;
    return process_unregister(child);
}

/*
 * Keep a timed-out process in RETRYABLE reaping state. Its run-queue admission
 * remains closed, but a later supervisor retry can finish the same teardown
 * after the missing CPU/operation reference has drained.
 */
static void process_exit_mark_retryable(struct pros_process *process,
                                          uint8_t previous_exec_state)
{
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (process_is_registered_locked(process) &&
        __atomic_load_n(&process->state, __ATOMIC_ACQUIRE) != PROS_PROCESS_DEAD &&
        __atomic_load_n(&process->state, __ATOMIC_ACQUIRE) != PROS_PROCESS_ZOMBIE &&
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) ==
            PROS_PROCESS_REAP_ACTIVE) {
        /* Restore the exact pre-exit execution state before reopening retry. */
        if (process_exec_state(process) == PROS_EXEC_UNLOADING)
            __atomic_store_n(&process->exec_state, previous_exec_state,
                             __ATOMIC_RELEASE);
        __atomic_store_n(&process->reaping, PROS_PROCESS_REAP_RETRYABLE,
                         __ATOMIC_RELEASE);
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
}

int process_exit(struct pros_process *process, int32_t exit_code)
{
    uint64_t flags;
    uint32_t current_cpu_refs = 0u;
    uint32_t reap_state;
    uint8_t previous_exec_state = PROS_EXEC_EMPTY;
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
    previous_exec_state = process_exec_state(process);
    if (previous_exec_state != PROS_EXEC_EMPTY &&
        previous_exec_state != PROS_EXEC_AUTHORIZED &&
        previous_exec_state != PROS_EXEC_SPENT) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        (void)object_release(&process->object);
        return -1;
    }
    /* Claim unload and close execution admission in the same registry epoch. */
    __atomic_store_n(&process->exec_state, PROS_EXEC_UNLOADING,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&process->reaping, PROS_PROCESS_REAP_ACTIVE,
                     __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, flags);
#if defined(PROSENJIT_TEST_BOOT)
    /* The state/reap claim is public before the remote user-init attempt. */
    kernel_exec_race_after_exit_claim(process);
#endif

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
                PROS_PROCESS_REAP_ACTIVE) {
            if (process_exec_state(process) == PROS_EXEC_UNLOADING)
                __atomic_store_n(&process->exec_state, previous_exec_state,
                                 __ATOMIC_RELEASE);
            __atomic_store_n(&process->reaping, PROS_PROCESS_REAP_RETRYABLE,
                             __ATOMIC_RELEASE);
        }
        pros_ticket_lock_release(&process_registry_lock, flags);
        (void)object_release(&process->object);
        return -2;
    }

    if (process_exec_state(process) != PROS_EXEC_UNLOADING) {
        __atomic_store_n(&process->exec_state, previous_exec_state,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&process->reaping, PROS_PROCESS_REAP_RETRYABLE,
                         __ATOMIC_RELEASE);
        pros_ticket_lock_release(&process_registry_lock, flags);
        (void)object_release(&process->object);
        return -2;
    }
    __atomic_store_n(&process->exec_state, PROS_EXEC_EMPTY, __ATOMIC_RELEASE);
    process->exit_code = exit_code;
    atomic_store_explicit(&process->quarantined, 0u, memory_order_release);
    process->quarantine_previous_state = 0u;
    __atomic_store_n(&process->state, PROS_PROCESS_ZOMBIE, __ATOMIC_RELEASE);
    __atomic_store_n(&process->reaping, PROS_PROCESS_REAP_IDLE, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, flags);
    (void)object_release(&process->object);
    return 0;

retryable:
    process_exit_mark_retryable(process, previous_exec_state);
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
        object_retain(&child->object) != 0) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        (void)object_release(&parent->object);
        return -1;
    }
    child_exit_code = child->exit_code;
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
     * Reaping blocks new process activity; the address-space preflight also
     * proves no CPU, user-range pin, pending TLB unmap, or current CR3 still
     * references the address space.
     */
    uint32_t cleanup_state = __atomic_load_n(
        &child->resource_cleanup_state, __ATOMIC_ACQUIRE);
    int address_space_preflight_ok =
        (cleanup_state & PROS_PROCESS_RESOURCE_ADDRESS_SPACE_RELEASED)
            ? process_address_space_released(&child->address_space)
            : (child->address_space.root
                ? address_space_can_destroy(&child->address_space) == 0
                : process_address_space_released(&child->address_space));
    if ((cleanup_state & ~PROS_PROCESS_RESOURCE_ALL_RELEASED) != 0u ||
        handle_table_validate(&child->handles, PROSENJIT_CAP_RIGHTS_ALL) != 0 ||
        !address_space_preflight_ok ||
        ((cleanup_state & PROS_PROCESS_RESOURCE_CWD_RELEASED) &&
         child->cwd_vnode) ||
        ((cleanup_state & PROS_PROCESS_RESOURCE_ROOT_RELEASED) &&
         child->root_vnode) ||
        ((cleanup_state & PROS_PROCESS_RESOURCE_MOUNT_RELEASED) &&
         child->root_mount) ||
        /* Either vnode may already be released by a retryable prior reap. */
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
    int rc = -1;

    if (!process || !path || process_current() != process ||
        process_vfs_context_acquire(process, &mount, &root, &cwd) != 0)
        return -1;

    if (vfs_process_path_lookup(mount, root, cwd, path, &target) != PROS_VFS_OK ||
        !target || target->type != PROS_VFS_NODE_DIRECTORY)
        goto out;

    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (process_is_registered_locked(process) && process_is_active(process) &&
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) == 0u &&
        process->root_mount == mount && process->root_vnode == root &&
        process->cwd_vnode == cwd) {
        old_owned_cwd = process->cwd_vnode;
        process->cwd_vnode = target;
        target = 0; /* Transfer the lookup's owned vnode reference to process. */
        rc = 0;
    }
    pros_ticket_lock_release(&process_registry_lock, flags);

    if (old_owned_cwd && vfs_vnode_put(old_owned_cwd) != PROS_VFS_OK)
        rc = -1;

out:
    if (target)
        (void)vfs_vnode_put(target);
    if (cwd)
        (void)vfs_vnode_put(cwd);
    if (root)
        (void)vfs_vnode_put(root);
    return rc;
}

int process_set_state(struct pros_process *process, uint32_t state)
{
    uint8_t exec_state;
    if (!process || state > PROS_PROCESS_DEAD || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    exec_state = process_exec_state(process);
    if (!process_is_live(process) ||
        (exec_state != PROS_EXEC_EMPTY && exec_state != PROS_EXEC_SPENT) ||
        state == PROS_PROCESS_ZOMBIE ||
        (state == PROS_PROCESS_DEAD && exec_state != PROS_EXEC_EMPTY) ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 0u ||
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

/*
 * Serialize quarantine state with exec admission under the process registry
 * lock. If quarantine arrives during an executable load, poison the exec
 * transaction: its partially/fully mapped image must not become runnable.
 */
int process_set_quarantined(struct pros_process *process, int quarantined)
{
    int rc = -1;
#ifndef PROSENJIT_HOST_TEST
    int kick_peers = 0;
#endif
    if (!process || !process_registry_cpu_allowed() ||
        (quarantined != 0 && quarantined != 1))
        return -1;

    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    uint32_t state = __atomic_load_n(&process->state, __ATOMIC_ACQUIRE);
    uint8_t was_quarantined =
        atomic_load_explicit(&process->quarantined, memory_order_acquire);

    if (!process_is_live(process) ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) !=
            PROS_PROCESS_REAP_IDLE ||
        state == PROS_PROCESS_ZOMBIE || state == PROS_PROCESS_DEAD)
        goto out;

    if (quarantined) {
        if (was_quarantined) {
            rc = 0;
#ifndef PROSENJIT_HOST_TEST
            /* A prior send may have been ambiguous; repeated quarantine retries it. */
            kick_peers = 1;
#endif
            goto out;
        }
        if (state != PROS_PROCESS_READY &&
            state != PROS_PROCESS_RUNNING &&
            state != PROS_PROCESS_BLOCKED)
            goto out;

        process->quarantine_previous_state =
            (state == PROS_PROCESS_READY || state == PROS_PROCESS_RUNNING)
                ? (uint8_t)(state + 1u) : 0u;
        atomic_store_explicit(&process->quarantined, 1u,
                              memory_order_release);
        if (state == PROS_PROCESS_READY || state == PROS_PROCESS_RUNNING)
            __atomic_store_n(&process->state, PROS_PROCESS_BLOCKED,
                             __ATOMIC_RELEASE);
        if (process_exec_state(process) == PROS_EXEC_LOADING)
            __atomic_store_n(&process->exec_state, PROS_EXEC_POISONED,
                             __ATOMIC_RELEASE);
#ifndef PROSENJIT_HOST_TEST
        /* Stop remote CPUs from continuing to run a newly quarantined process. */
        kick_peers = 1;
#endif
        rc = 0;
        goto out;
    }

    if (!was_quarantined || state != PROS_PROCESS_BLOCKED)
        goto out;

    uint8_t previous_state = process->quarantine_previous_state;
    if (previous_state != 0u &&
        previous_state != (uint8_t)(PROS_PROCESS_READY + 1u) &&
        previous_state != (uint8_t)(PROS_PROCESS_RUNNING + 1u))
        goto out;

    atomic_store_explicit(&process->quarantined, 0u, memory_order_release);
    process->quarantine_previous_state = 0u;
    if (previous_state != 0u)
        __atomic_store_n(&process->state, (uint32_t)previous_state - 1u,
                         __ATOMIC_RELEASE);
    rc = 0;

out:
    pros_ticket_lock_release(&process_registry_lock, flags);
#ifndef PROSENJIT_HOST_TEST
    /*
     * Send only after dropping process_registry_lock: the reschedule handler
     * rechecks process/thread admission under that same registry path.
     */
    if (kick_peers)
        (void)pros_smp_ipi_kick_online_cpus();
#endif
    return rc;
}

uint32_t process_state(const struct pros_process *process) {
    if (!process_registry_cpu_allowed()) return PROS_PROCESS_DEAD;
    return process_is_live(process) ? process->state : PROS_PROCESS_DEAD;
}

uint64_t process_allowed_capabilities(const struct pros_process *process) {
    if (!process_registry_cpu_allowed()) return 0u;
    return process_is_live(process) ?
        __atomic_load_n(&process->capability_policy, __ATOMIC_ACQUIRE) : 0u;
}

uint64_t process_allowed_syscalls(const struct pros_process *process) {
    if (!process_registry_cpu_allowed()) return 0u;
    return process_is_live(process) ?
        __atomic_load_n(&process->syscall_policy, __ATOMIC_ACQUIRE) : 0u;
}

uint64_t process_allowed_delegable_capabilities(
    const struct pros_process *process)
{
    if (!process_registry_cpu_allowed()) return 0u;
    return process_is_live(process) ?
        __atomic_load_n(&process->delegable_capability_policy, __ATOMIC_ACQUIRE) : 0u;
}

uint64_t process_allowed_delegable_syscalls(const struct pros_process *process)
{
    if (!process_registry_cpu_allowed()) return 0u;
    return process_is_live(process) ?
        __atomic_load_n(&process->delegable_syscall_policy, __ATOMIC_ACQUIRE) : 0u;
}

int process_set_execution_authority(struct pros_process *process,
                                    uint64_t held_capabilities,
                                    uint64_t delegable_capabilities,
                                    uint64_t held_syscalls,
                                    uint64_t delegable_syscalls)
{
    if (!process || !process_registry_cpu_allowed() ||
        (held_capabilities & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        (delegable_capabilities & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        (held_syscalls & ~PROSENJIT_SYSCALL_POLICY_ALL) != 0u ||
        (delegable_syscalls & ~PROSENJIT_SYSCALL_POLICY_ALL) != 0u)
        return -1;

    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    int valid = process_is_registered_locked(process) &&
        process_is_active(process) &&
        atomic_load_explicit(&process->quarantined, memory_order_acquire) == 0u &&
        process->pid == PROS_INIT_SUPERVISOR_PID &&
        process->parent_pid == 1u && process->parent != 0 &&
        process_is_registered_locked(process->parent) &&
        process_is_active(process->parent) &&
        process->parent->pid == 1u &&
        process->security_level == PROS_SECURITY_LIMITED &&
        __atomic_load_n(&process->state, __ATOMIC_ACQUIRE) ==
            PROS_PROCESS_READY &&
        process_exec_state(process) == PROS_EXEC_EMPTY &&
        process->user_entry == 0u && process->user_stack_top == 0u &&
        thread_process_has_live(process) == 0 &&
        __atomic_load_n(&process->execution_authority_valid,
                        __ATOMIC_ACQUIRE) == 0u;
    if (valid) {
        __atomic_store_n(&process->capability_policy, held_capabilities,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&process->delegable_capability_policy,
                         delegable_capabilities, __ATOMIC_RELEASE);
        __atomic_store_n(&process->syscall_policy, held_syscalls,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&process->delegable_syscall_policy,
                         delegable_syscalls, __ATOMIC_RELEASE);
        __atomic_store_n(&process->execution_authority_valid, 1u,
                         __ATOMIC_RELEASE);
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
    return valid ? 0 : -1;
}

int process_set_syscall_policy(struct pros_process *process, uint64_t policy) {
    if (!process || !process_registry_cpu_allowed() ||
        (policy & ~PROSENJIT_SYSCALL_POLICY_ALL) != 0u)
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    int valid = process_is_registered_locked(process) &&
        process_is_active(process) &&
        process->security_level == PROS_SECURITY_SUPER;
    if (valid &&
        __atomic_load_n(&process->execution_authority_valid,
                        __ATOMIC_ACQUIRE) != 0u &&
        (policy & ~__atomic_load_n(&process->syscall_policy, __ATOMIC_ACQUIRE)) != 0u)
        valid = 0; /* Artifact-held syscall rights may only be narrowed. */
    if (valid)
        __atomic_store_n(&process->syscall_policy, policy, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, flags);
    return valid ? 0 : -1;
}

int process_apply_syscall_policy(struct pros_process *actor,
                                 struct pros_process *target,
                                 uint64_t policy) {
    if (!actor || !target || !process_registry_cpu_allowed() ||
        (policy & ~PROSENJIT_SYSCALL_POLICY_ALL) != 0u)
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    int valid = process_is_registered_locked(actor) &&
        process_is_active(actor) &&
        process_is_registered_locked(target) &&
        process_is_active(target) &&
        actor->security_level == PROS_SECURITY_SUPER;
    if (valid &&
        __atomic_load_n(&actor->execution_authority_valid,
                        __ATOMIC_ACQUIRE) != 0u &&
        (policy & ~__atomic_load_n(&actor->delegable_syscall_policy, __ATOMIC_ACQUIRE)) != 0u)
        valid = 0; /* A parent cannot grant beyond its delegable ceiling. */
    if (valid &&
        __atomic_load_n(&target->execution_authority_valid,
                        __ATOMIC_ACQUIRE) != 0u &&
        (policy & ~__atomic_load_n(&target->syscall_policy, __ATOMIC_ACQUIRE)) != 0u)
        valid = 0; /* A target artifact's held ceiling is immutable. */
    if (valid)
        __atomic_store_n(&target->syscall_policy, policy, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, flags);
    return valid ? 0 : -1;
}

int process_grant_handle(struct pros_process *process,
                         struct pros_object *object,
                         uint64_t rights,
                         uint64_t *handle_out) {
    if (!process_registry_cpu_allowed() ||
        !process_is_active(process) || !object || !handle_out || rights == 0 ||
        (rights & ~__atomic_load_n(&process->capability_policy, __ATOMIC_ACQUIRE)) != 0) return -1;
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
        (required_rights & ~__atomic_load_n(&process->capability_policy, __ATOMIC_ACQUIRE)) != 0) return -1;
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
        (required_rights & ~__atomic_load_n(&process->capability_policy, __ATOMIC_ACQUIRE)) != 0u)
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
        (requested_rights & ~__atomic_load_n(&process->capability_policy, __ATOMIC_ACQUIRE)) != 0)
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
        (requested_rights & ~__atomic_load_n(&target->capability_policy, __ATOMIC_ACQUIRE)) != 0)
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
        (requested_rights & ~__atomic_load_n(&target->capability_policy, __ATOMIC_ACQUIRE)) != 0)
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
    struct pros_process staged_child;
    struct pros_process staged_exec_child;
    struct pros_process aborted_child;
    struct pros_thread staged_thread;
#if defined(PROSENJIT_TEST_BOOT)
    struct pros_process partial_release_child;
    struct pros_vfs_mount partial_release_mount;
    struct pros_vfs_vnode partial_release_root;
    struct pros_vfs_vnode partial_release_cwd;
    struct pros_process corrupt_handle_child;
    struct pros_object corrupt_handle_object;
    uint64_t corrupt_handle;
    uint32_t corrupt_handle_slot;
#endif
    int32_t exit_code = 0;

    if (process_manager_init() != 0)
        return -1;

    /*
     * Positive A-3.1 root-authority test. The boot fixture already registered
     * PID 1 before running process_selftest; host-only isolated fixtures may
     * omit it, in which case the ordinary-child denial below still runs.
     */
    struct pros_process supervisor;
    struct pros_process root_fixture;
    struct pros_process *root_process = process_lookup(1u);
    int root_fixture_owned = 0;
    if (!root_process) {
        if (process_create(0, &root_fixture, 1u, PROS_SECURITY_LIMITED) != 0)
            return -34;
        root_process = &root_fixture;
        root_fixture_owned = 1;
    }
    {
        int32_t supervisor_exit = -1;
        const uint64_t held_caps = PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE;
        const uint64_t delegated_caps =
            PROSENJIT_CAP_READ | PROSENJIT_CAP_EXECUTE;
        const uint64_t held_syscalls =
            PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_GET_VERSION);
        const uint64_t delegated_syscalls =
            PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_GET_VERSION) |
            PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_HANDLE_CLOSE);
        if (process_create(root_process, &supervisor,
                PROS_INIT_SUPERVISOR_PID, PROS_SECURITY_LIMITED) != 0)
            return -34;
        if (process_set_execution_authority(
                &supervisor, held_caps, delegated_caps,
                held_syscalls, delegated_syscalls) != 0 ||
            process_allowed_capabilities(&supervisor) != held_caps ||
            process_allowed_delegable_capabilities(&supervisor) !=
                delegated_caps ||
            process_allowed_syscalls(&supervisor) != held_syscalls ||
            process_allowed_delegable_syscalls(&supervisor) !=
                delegated_syscalls ||
            __atomic_load_n(&supervisor.execution_authority_valid,
                            __ATOMIC_ACQUIRE) != 1u)
            return -35;
        if (process_set_execution_authority(
                &supervisor, 0u, 0u, 0u, 0u) == 0)
            return -36; /* One-shot policy cannot be widened/replaced. */
        struct pros_object delegated_only_object = {0};
        uint64_t delegated_only_handle = 0u;
        if (process_grant_handle(&supervisor, &delegated_only_object,
                PROSENJIT_CAP_EXECUTE, &delegated_only_handle) == 0)
            return -40; /* N-25: delegable-only EXECUTE is not held authority. */
        if (process_exit(&supervisor, 0) != 0 ||
            process_wait(root_process, supervisor.pid, &supervisor_exit) != 0 ||
            supervisor_exit != 0)
            return -37;
    }
    if (root_fixture_owned) {
        if (process_exit(root_process, 0) != 0 ||
            process_release_resources(root_process) != 0)
            return -38;
        __atomic_store_n(&root_process->state, PROS_PROCESS_DEAD,
                         __ATOMIC_RELEASE);
        if (process_unregister(root_process) != 0)
            return -39;
    }

    if (process_create(0, &parent, 1001u, PROS_SECURITY_SUPER) != 0)
        return -2;
    if (parent.state != PROS_PROCESS_READY ||
        process_lookup(1001u) != &parent)
        return -3;

#if defined(PROSENJIT_TEST_BOOT)
    /*
     * Partial VFS release is retryable: cwd release succeeds, root release
     * fails once, and a second wait resumes without losing the remaining root
     * reference or the address-space root.
     */
    memset(&partial_release_mount, 0, sizeof(partial_release_mount));
    memset(&partial_release_root, 0, sizeof(partial_release_root));
    memset(&partial_release_cwd, 0, sizeof(partial_release_cwd));
    partial_release_mount.type = PROS_FS_PROSENJIT;
    partial_release_mount.active = 1u;
    partial_release_mount.root = &partial_release_root;
    partial_release_root.mount = &partial_release_mount;
    partial_release_root.ops = &process_test_vnode_ops;
    partial_release_root.type = PROS_VFS_NODE_DIRECTORY;
    partial_release_root.refcount = 1u;
    partial_release_root.initialized = 1u;
    partial_release_cwd.mount = &partial_release_mount;
    partial_release_cwd.parent = &partial_release_root;
    partial_release_cwd.ops = &process_test_vnode_ops;
    partial_release_cwd.type = PROS_VFS_NODE_DIRECTORY;
    partial_release_cwd.refcount = 1u;
    partial_release_cwd.initialized = 1u;
    if (process_create(&parent, &partial_release_child, 1005u,
                       PROS_SECURITY_LIMITED) != 0)
        return -75;
    partial_release_child.root_mount = &partial_release_mount;
    partial_release_child.root_vnode = &partial_release_root;
    partial_release_child.cwd_vnode = &partial_release_cwd;
    if (process_exit(&partial_release_child, 45) != 0)
        return -76;
    process_test_fail_next_root_vnode_put();
    if (process_wait(&parent, partial_release_child.pid, &exit_code) == 0 ||
        process_state(&partial_release_child) != PROS_PROCESS_ZOMBIE ||
        partial_release_child.reaping != PROS_PROCESS_REAP_IDLE ||
        partial_release_child.root_mount != &partial_release_mount ||
        partial_release_child.root_vnode != &partial_release_root ||
        partial_release_child.cwd_vnode != 0 ||
        __atomic_load_n(&partial_release_child.resource_cleanup_state,
                        __ATOMIC_ACQUIRE) !=
            (PROS_PROCESS_RESOURCE_HANDLES_RELEASED |
             PROS_PROCESS_RESOURCE_CWD_RELEASED) ||
        partial_release_root.refcount != 1u ||
        partial_release_cwd.initialized != 0u ||
        partial_release_child.address_space.root == 0)
        return -77;
    __atomic_store_n(&process_test_fail_address_space_destroy, 1u,
                     __ATOMIC_RELEASE);
    if (process_wait(&parent, partial_release_child.pid, &exit_code) == 0 ||
        process_state(&partial_release_child) != PROS_PROCESS_ZOMBIE ||
        partial_release_child.root_mount != 0 ||
        partial_release_child.root_vnode != 0 ||
        partial_release_child.cwd_vnode != 0 ||
        __atomic_load_n(&partial_release_child.resource_cleanup_state,
                        __ATOMIC_ACQUIRE) !=
            (PROS_PROCESS_RESOURCE_HANDLES_RELEASED |
             PROS_PROCESS_RESOURCE_CWD_RELEASED |
             PROS_PROCESS_RESOURCE_ROOT_RELEASED |
             PROS_PROCESS_RESOURCE_MOUNT_RELEASED) ||
        partial_release_child.address_space.root == 0 ||
        partial_release_root.initialized != 0u ||
        partial_release_root.refcount != 0u)
        return -78;
    if (process_wait(&parent, partial_release_child.pid, &exit_code) != 0 ||
        exit_code != 45 ||
        partial_release_child.root_mount != 0 ||
        partial_release_child.root_vnode != 0 ||
        partial_release_child.cwd_vnode != 0 ||
        partial_release_child.address_space.root != 0 ||
        __atomic_load_n(&partial_release_child.resource_cleanup_state,
                        __ATOMIC_ACQUIRE) !=
            PROS_PROCESS_RESOURCE_ALL_RELEASED)
        return -79;
    if (process_create(&parent, &corrupt_handle_child, 1006u,
                       PROS_SECURITY_LIMITED) != 0)
        return -80;
    object_init(&corrupt_handle_object, PROS_OBJECT_FILE);
    corrupt_handle = handle_alloc(&corrupt_handle_child.handles,
                                  &corrupt_handle_object,
                                  PROSENJIT_CAP_READ);
    if (corrupt_handle == PROSENJIT_HANDLE_INVALID ||
        object_release(&corrupt_handle_object) != 0)
        return -81;
    corrupt_handle_slot = (uint32_t)(corrupt_handle & 0xFFu);
    if (corrupt_handle_slot == 0u ||
        process_exit(&corrupt_handle_child, 46) != 0)
        return -82;
    /* Simulate a lost table reference. Preflight must preserve the slot. */
    __atomic_store_n(&corrupt_handle_object.refcount, 0u, __ATOMIC_RELEASE);
    if (process_wait(&parent, corrupt_handle_child.pid, &exit_code) == 0 ||
        process_state(&corrupt_handle_child) != PROS_PROCESS_ZOMBIE ||
        corrupt_handle_child.handles.entries[corrupt_handle_slot].object !=
            &corrupt_handle_object ||
        corrupt_handle_child.address_space.root == 0)
        return -83;
    __atomic_store_n(&corrupt_handle_object.refcount, 1u, __ATOMIC_RELEASE);
    if (process_wait(&parent, corrupt_handle_child.pid, &exit_code) != 0 ||
        exit_code != 46 ||
        corrupt_handle_child.handles.entries[corrupt_handle_slot].object != 0 ||
        __atomic_load_n(&corrupt_handle_object.refcount, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&corrupt_handle_object.type, __ATOMIC_ACQUIRE) !=
            PROS_OBJECT_NONE ||
        corrupt_handle_child.address_space.root != 0)
        return -84;
#endif

    /* Staged child is hidden until its first thread has been prepared. */
    if (process_create_staged(&parent, &staged_child, 1003u,
                              PROS_SECURITY_LIMITED) != 0 ||
        process_state(&staged_child) != PROS_PROCESS_NEW ||
        process_lookup(1003u) != 0 ||
        process_lookup_retain(1003u) != 0)
        return -71;
    if (thread_init(&staged_thread, &staged_child, 0x1003u, 1u) != 0 ||
        process_commit_staged(&staged_child) != 0 ||
        process_state(&staged_child) != PROS_PROCESS_READY ||
        process_lookup(1003u) != &staged_child)
        return -72;
    /*
     * The exit/wait transaction owns the process reaping gate. It terminates
     * the staged thread on exit and performs stack reclamation only from wait,
     * after exclusive zombie-reap admission has closed new thread attachment.
     */
    if (process_exit(&staged_child, 33) != 0 ||
        process_wait(&parent, 1003u, &exit_code) != 0 || exit_code != 33)
        return -73;

    /* Abort releases a hidden PID and its owned resources for safe reuse. */
    if (process_create_staged(&parent, &aborted_child, 1004u,
                              PROS_SECURITY_LIMITED) != 0 ||
        process_lookup(1004u) != 0 ||
        process_abort_staged(&aborted_child) != 0 ||
        process_lookup(1004u) != 0 ||
        aborted_child.address_space.root != 0 ||
        process_create_staged(&parent, &aborted_child, 1004u,
                              PROS_SECURITY_LIMITED) != 0 ||
        process_abort_staged(&aborted_child) != 0)
        return -74;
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
    /* Only the kernel-created /init supervisor may receive artifact authority. */
    if (process_set_execution_authority(&child, 0u, 0u, 0u, 0u) == 0 ||
        __atomic_load_n(&child.execution_authority_valid, __ATOMIC_ACQUIRE) != 0u)
        return -33;
    if (process_set_state(&child, PROS_PROCESS_ZOMBIE) == 0 ||
        process_state(&child) != PROS_PROCESS_READY)
        return -32;
    if (process_create(&parent, &child, 1002u, PROS_SECURITY_LIMITED) == 0 ||
        child.parent != &parent || child.parent_pid != parent.pid ||
        process_lookup(child.pid) != &child ||
        process_state(&child) != PROS_PROCESS_READY ||
        child.address_space.root == 0 ||
        __atomic_load_n(&child.object.refcount, __ATOMIC_ACQUIRE) != 1u)
        return -6;

    /* Exercise the serialized execution lifecycle and its unload gate. */
    if (process_exec_load_begin(&child) != 0 ||
        process_exec_state(&child) != PROS_EXEC_LOADING ||
        process_exit(&child, 41) == 0 ||
        process_set_state(&child, PROS_PROCESS_DEAD) == 0 ||
        process_state(&child) != PROS_PROCESS_READY ||
        process_exec_state(&child) != PROS_EXEC_LOADING ||
        process_exec_load_finish(&child, 0) != 0 ||
        process_exec_state(&child) != PROS_EXEC_EMPTY)
        return -60;
    if (process_exec_load_begin(&child) != 0 ||
        process_exec_load_finish(&child, 1) != 0 ||
        process_exec_state(&child) != PROS_EXEC_AUTHORIZED ||
        process_set_state(&child, PROS_PROCESS_DEAD) == 0)
        return -61;
    /* Ordinary process threads cannot attach before the one-shot claim. */
    if (process_thread_attach_begin(&child) == 0)
        return -63;
    if (process_exec_user_claim(&child) != 0 ||
        process_exec_state(&child) != PROS_EXEC_PUBLISHING ||
        process_set_state(&child, PROS_PROCESS_BLOCKED) == 0 ||
        process_state(&child) != PROS_PROCESS_READY)
        return -64;
    /* PUBLISHING is reserved to the dedicated first-user-thread path. */
    {
        uint64_t attach_flags = 0u;
        int attach_rc = process_thread_attach_begin(&child);
        if (attach_rc == 0) {
            (void)object_release(&child.object);
            return -65;
        }
        attach_rc = process_thread_attach_lock(&child, &attach_flags);
        if (attach_rc == 0) {
            process_thread_attach_unlock(attach_flags);
            return -66;
        }
        if (process_thread_attach_begin_user(&child) != 0)
            return -67;
        if (process_thread_attach_lock_user(&child, &attach_flags) != 0) {
            (void)object_release(&child.object);
            return -68;
        }
        process_thread_attach_unlock(attach_flags);
        if (object_release(&child.object) != 0)
            return -69;
    }
    if (process_exec_user_finish(&child) != 0 ||
        process_exec_state(&child) != PROS_EXEC_SPENT)
        return -70;

    /*
     * A fresh staged child builds its first CPL3 thread while still NEW.
     * The thread remains scheduler-ineligible and hidden from PID lookup until
     * commit. Exercise the user-publication admission reservation without
     * publishing a synthetic thread record.
     */
    if (process_create_staged(&parent, &staged_exec_child, 1005u,
            PROS_SECURITY_LIMITED) != 0 ||
        process_state(&staged_exec_child) != PROS_PROCESS_NEW ||
        process_lookup(1005u) != 0)
        return -71;
    if (process_exec_load_begin(&staged_exec_child) != 0 ||
        process_exec_load_finish(&staged_exec_child, 1) != 0 ||
        process_exec_user_claim(&staged_exec_child) != 0 ||
        process_exec_state(&staged_exec_child) != PROS_EXEC_PUBLISHING ||
        process_thread_attach_begin_user(&staged_exec_child) != 0)
        return -72;
    {
        uint64_t staged_attach_flags = 0u;
        if (process_thread_attach_lock_user(
                &staged_exec_child, &staged_attach_flags) != 0) {
            (void)object_release(&staged_exec_child.object);
            return -73;
        }
        process_thread_attach_unlock(staged_attach_flags);
        if (object_release(&staged_exec_child.object) != 0)
            return -74;
    }
    if (process_exec_user_finish(&staged_exec_child) != 0 ||
        process_exec_state(&staged_exec_child) != PROS_EXEC_SPENT ||
        process_lookup(1005u) != 0 ||
        process_abort_staged(&staged_exec_child) != 0 ||
        process_lookup(1005u) != 0)
        return -75;
    if (process_exec_unload_begin(&child) != 0 ||
        process_exec_state(&child) != PROS_EXEC_UNLOADING ||
        process_set_state(&child, PROS_PROCESS_DEAD) == 0 ||
        process_exec_unload_finish(&child, 1) != 0 ||
        process_exec_state(&child) != PROS_EXEC_EMPTY)
        return -62;

    /* Incomplete rollback is terminal and blocks both retry and process exit. */
    __atomic_store_n(&child.exec_state, PROS_EXEC_EMPTY, __ATOMIC_RELEASE);
    if (process_exec_load_begin(&child) != 0 ||
        process_exec_load_poison(&child) != 0 ||
        process_exec_state(&child) != PROS_EXEC_POISONED ||
        process_set_state(&child, PROS_PROCESS_DEAD) == 0 ||
        process_exec_load_begin(&child) == 0 ||
        process_exec_user_claim(&child) == 0 ||
        process_exit(&child, 43) == 0)
        return -70;
    /* Restore this self-test fixture so the normal exit/reap tests can run. */
    __atomic_store_n(&child.exec_state, PROS_EXEC_SPENT, __ATOMIC_RELEASE);

    /* Quarantine must prevent an ordinary state transition from escaping
     * the security-enforced BLOCKED state. */
    child.quarantined = 1u;
    child.state = PROS_PROCESS_BLOCKED;
    child.quarantine_previous_state = (uint8_t)PROS_PROCESS_READY + 1u;
    __atomic_store_n(&child.exec_state, PROS_EXEC_EMPTY, __ATOMIC_RELEASE);
    if (process_set_state(&child, PROS_PROCESS_READY) == 0 ||
        process_state(&child) != PROS_PROCESS_BLOCKED ||
        process_exec_load_begin(&child) == 0)
        return -113; /* N-13: quarantine closes executable-load admission. */
    __atomic_store_n(&child.exec_state, PROS_EXEC_SPENT, __ATOMIC_RELEASE);
    child.quarantined = 0u;
    child.quarantine_previous_state = 0u;
    child.state = PROS_PROCESS_READY;

    /* Parent cannot exit while it still has a live child. */
    if (process_exit(&parent, 7) == 0)
        return -114; /* Parent cannot exit while its registered child is live. */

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
