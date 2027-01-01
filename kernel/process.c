#include "process.h"
#include <string.h>
#include "../../include/abi/syscall.h"
#include "../../include/abi/process.h"
#include "paging.h"
#include "thread.h"
#include "intent.h"
#include "timer.h"
#include "security_monitor.h"
#include "ticket_lock.h"
#include "scheduler_cpu_admission.h"
#include "rootfs.h"
#include "vfs.h"
#include "elf_loader.h"
#include "application_manifest.h"
#include "heap.h"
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
static int process_spawn_staged(const struct pros_process *process);
static int process_release_resources(struct pros_process *process);
static int process_reap_resources_valid(struct pros_process *child);
static int process_has_children(const struct pros_process *process);
static struct pros_process *process_list;
static uint64_t next_pid = 1;

#define PROS_PROCESS_SPAWN_SLOT_COUNT 8u
#define PROS_PROCESS_SPAWN_CLEANUP_TOKEN_BASE 0x50524F5300000000ULL
struct pros_process_spawn_slot {
    struct pros_process process;
    struct pros_thread thread;
    struct pros_vfs_file image_file;
    struct pros_vfs_file manifest_file;
    struct pros_vfs_vnode *context_root;
    struct pros_vfs_vnode *context_cwd;
    struct pros_vfs_exec_snapshot image_snapshot;
    uint8_t manifest_bytes[PROS_APP_MANIFEST_BYTES + 1u];
    uint32_t manifest_length;
    uint64_t owner_pid;
    uint64_t pid;
    uint64_t cleanup_token;
    uint8_t used;
    uint8_t process_initialized;
    uint8_t process_registered;
    uint8_t thread_initialized;
    uint8_t image_open;
    uint8_t manifest_open;
    uint8_t cleanup_pending;
    uint8_t cleanup_busy;
    uint8_t cleanup_mode;
};
static struct pros_process_spawn_slot process_spawn_slots[
    PROS_PROCESS_SPAWN_SLOT_COUNT];
static uint64_t process_spawn_next_token = 1u;

#define PROS_PROCESS_EXIT_QUEUE_CAPACITY 16u
struct pros_process_exit_job {
    struct pros_process *process;
    int32_t exit_code;
};
static struct pros_process_exit_job process_exit_queue[
    PROS_PROCESS_EXIT_QUEUE_CAPACITY];
static uint32_t process_exit_queue_head;
static uint32_t process_exit_queue_tail;
static uint32_t process_exit_queue_count;
static struct pros_ticket_lock process_exit_queue_lock =
    PROS_TICKET_LOCK_INITIALIZER;
static struct pros_thread process_exit_worker_thread;
static uint8_t process_exit_worker_initialized;

static void process_exit_worker_entry(void);
static struct pros_ticket_lock process_registry_lock =
    PROS_TICKET_LOCK_INITIALIZER;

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
        /*
         * NEW processes reserve their PID while the image and initial CPL3
         * thread are constructed. Do not expose those incomplete processes
         * through borrowed or retained PID lookup.
         */
        if (it->pid == pid && state != PROS_PROCESS_NEW &&
            state != PROS_PROCESS_DEAD &&
            __atomic_load_n(&it->spawn_staged, __ATOMIC_ACQUIRE) == 0u &&
            __atomic_load_n(&it->reaping, __ATOMIC_ACQUIRE) == 0u)
            return it;
    }
    return 0;
}

static int process_register_locked(struct pros_process *process)
{
    if (!process_is_live(process) || process->pid == 0 ||
        process_is_registered_locked(process))
        return -1;

    /* A PID remains reserved until its old registry node is actually unlinked. */
    for (struct pros_process *it = process_list; it; it = it->next)
        if (it->pid == process->pid)
            return -1;
    for (uint32_t i = 0u; i < PROS_PROCESS_SPAWN_SLOT_COUNT; ++i) {
        struct pros_process_spawn_slot *slot = &process_spawn_slots[i];
        if (slot->used && slot->pid == process->pid &&
            &slot->process != process)
            return -1;
    }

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
    if (!process || !process_registry_cpu_allowed())
        return -1;

    /*
     * Authorization targets may be an unpublished staged spawn. Do not use
     * PID lookup here: it intentionally hides staged processes. Prove exact
     * registry membership and either active or staged lifecycle under the
     * registry lock, then retain the exact object before releasing the lock.
     */
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    int eligible = process_is_registered_locked(process) &&
        (process_is_active(process) || process_spawn_staged(process)) &&
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) == 0u;
    if (!eligible || object_retain(&process->object) != 0) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
    return 0;
}

int process_register(struct pros_process *process)
{
    int rc;
    if (!process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    rc = process_register_locked(process);
    pros_ticket_lock_release(&process_registry_lock, flags);
    return rc;
}

int process_unregister(struct pros_process *process)
{
    if (!process_registry_cpu_allowed()) return -1;
    return process_unregister_internal(process, 0);
}

int process_thread_attach_begin(struct pros_process *process)
{
    int rc = -1;
    if (!process || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (process_is_registered_locked(process) &&
        (process_is_active(process) || process_spawn_staged(process)) &&
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&process->quarantined, __ATOMIC_ACQUIRE) == 0u &&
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
    if (!process_is_registered_locked(process) ||
        (!process_is_active(process) && !process_spawn_staged(process)) ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&process->quarantined, __ATOMIC_ACQUIRE) != 0u) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    *irq_flags_out = flags;
    return 0; /* Caller owns process_registry_lock until attach_unlock(). */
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
    if (!process_is_live(process) ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 0u)
        return 0;
    state = __atomic_load_n(&process->state, __ATOMIC_ACQUIRE);
    return state == PROS_PROCESS_READY || state == PROS_PROCESS_RUNNING ||
           state == PROS_PROCESS_BLOCKED;
}

static int process_spawn_staged(const struct pros_process *process)
{
    uint32_t state;
    if (!process_is_live(process) ||
        __atomic_load_n(&process->spawn_staged, __ATOMIC_ACQUIRE) != 1u ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 0u)
        return 0;
    state = __atomic_load_n(&process->state, __ATOMIC_ACQUIRE);
    return state != PROS_PROCESS_ZOMBIE && state != PROS_PROCESS_DEAD;
}

static int process_has_children(const struct pros_process *process) {
    if (!process) return 0;
    for (struct pros_process *child = process_list; child; child = child->next)
        if (child->parent == process && child->state != PROS_PROCESS_DEAD)
            return 1;
    /* A reserved or retryable spawn slot is also a live child-lifecycle owner. */
    for (uint32_t i = 0u; i < PROS_PROCESS_SPAWN_SLOT_COUNT; ++i)
        if (process_spawn_slots[i].used &&
            process_spawn_slots[i].owner_pid == process->pid)
            return 1;
    return 0;
}

static int process_release_resources(struct pros_process *process) {
    struct pros_vfs_vnode *vnode;
    if (!process) return -1;
    if (__atomic_load_n(&process->reap_resources_released,
                        __ATOMIC_ACQUIRE) == 1u)
        return 0;
    if (process_reap_resources_valid(process) != 0)
        return -1;
    /*
     * process_wait() reserves before releasing anything. Private construction
     * rollback and the in-kernel lifecycle selftest also use this helper while
     * the process is unpublished and exclusively owned, so acquire the same
     * reservation here when no caller has already done so.
     */
    if (__atomic_load_n(&process->address_space_reap_reserved,
                        __ATOMIC_ACQUIRE) == 0u) {
        if (address_space_destroy_reserve(&process->address_space) != 0)
            return -1;
        __atomic_store_n(&process->address_space_reap_reserved, 1u,
                         __ATOMIC_RELEASE);
    }
    if (handle_table_close_all(&process->handles) != 0) return -1;

    /* Reap admission is exclusive here; drop each owned reference once. */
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
    if (address_space_destroy_reserved(&process->address_space) != 0)
        return -1;
    __atomic_store_n(&process->reap_resources_released, 1u,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&process->address_space_reap_reserved, 0u,
                     __ATOMIC_RELEASE);
    return 0;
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
    atomic_init(&process->address_space_reap_reserved, 0u);
    atomic_init(&process->reap_resources_released, 0u);
    process->exit_code = 0;
    atomic_init(&process->quarantined, 0u);
    process->quarantine_previous_state = 0;
    process->exec_authorized = 0u;
    process->application_exec_authorized = 0u;
    atomic_init(&process->spawn_staged, 0u);
    process->termination_requested = 0u;
    process->exit_work_queued = 0u;
    process->waiter_thread = 0;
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
    if (!child || pid == 0 || !process_registry_cpu_allowed())
        return -1;

    /*
     * Reject an already-published storage address or reserved PID before
     * process_init() clears caller memory. In particular, a duplicate-PID
     * attempt must never memset the live registry node it is trying to reject.
     */
    uint64_t admission_flags =
        pros_ticket_lock_acquire(&process_registry_lock);
    int storage_registered = process_is_registered_locked(child);
    int pid_reserved = 0;
    for (struct pros_process *it = process_list; it; it = it->next) {
        if (it->pid == pid) {
            pid_reserved = 1;
            break;
        }
    }
    for (uint32_t i = 0u; i < PROS_PROCESS_SPAWN_SLOT_COUNT && !pid_reserved; ++i) {
        if (process_spawn_slots[i].used && process_spawn_slots[i].pid == pid)
            pid_reserved = 1;
    }
    pros_ticket_lock_release(&process_registry_lock, admission_flags);
    if (storage_registered || pid_reserved)
        return -1;

    if (process_init(child, pid, security_level) != 0)
        return -1;

    child->parent_pid = 0u;
    child->parent = 0;
    __atomic_store_n(&child->state, PROS_PROCESS_READY, __ATOMIC_RELEASE);

    /*
     * Parent admission and child publication share one registry transaction.
     * Read parent metadata only after the registry proves its lifetime.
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
            rc = process_register_locked(child);
    }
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

static int process_exit_internal(struct pros_process *process, int32_t exit_code,
                                 uint8_t terminate_owner)
{
    uint64_t flags;
    struct pros_thread *waiter_to_wake = 0;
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
        (reap_state != PROS_PROCESS_REAP_IDLE &&
         reap_state != PROS_PROCESS_REAP_RETRYABLE) ||
        (__atomic_load_n(&process->termination_requested, __ATOMIC_ACQUIRE) != 0u &&
         terminate_owner == 0u) ||
        (terminate_owner != 0u &&
         __atomic_load_n(&process->termination_requested, __ATOMIC_ACQUIRE) == 0u) ||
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
    process->exec_authorized = 0u;
    atomic_store_explicit(&process->quarantined, 0u, memory_order_release);
    process->quarantine_previous_state = 0u;
    __atomic_store_n(&process->state, PROS_PROCESS_ZOMBIE, __ATOMIC_RELEASE);
    __atomic_store_n(&process->exit_work_queued, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&process->reaping, PROS_PROCESS_REAP_IDLE, __ATOMIC_RELEASE);
    waiter_to_wake = process->waiter_thread;
    pros_ticket_lock_release(&process_registry_lock, flags);
    if (waiter_to_wake)
        (void)thread_wake(waiter_to_wake);
    (void)object_release(&process->object);
    return 0;

retryable:
    process_exit_mark_retryable(process);
    (void)object_release(&process->object);
    return -2;
}

int process_exit(struct pros_process *process, int32_t exit_code)
{
    return process_exit_internal(process, exit_code, 0u);
}

int process_terminate_child(struct pros_process *parent,
                            uint64_t pid, int32_t exit_code)
{
    struct pros_process *child;
    if (!parent || pid == 0u || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(parent) || !process_is_active(parent) ||
        __atomic_load_n(&parent->reaping, __ATOMIC_ACQUIRE) != 0u) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    child = 0;
    for (struct pros_process *candidate = process_list; candidate;
         candidate = candidate->next) {
        if (candidate->pid == pid && candidate->parent == parent) {
            child = candidate;
            break;
        }
    }
    uint32_t child_state = child
        ? __atomic_load_n(&child->state, __ATOMIC_ACQUIRE) : PROS_PROCESS_DEAD;
    uint32_t reap_state = child
        ? __atomic_load_n(&child->reaping, __ATOMIC_ACQUIRE) :
          PROS_PROCESS_REAP_ACTIVE;
    if (!child || child == parent) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    if (process_spawn_staged(child) ||
        (child_state != PROS_PROCESS_READY &&
         child_state != PROS_PROCESS_RUNNING &&
         child_state != PROS_PROCESS_BLOCKED) ||
        process_has_children(child) ||
        (reap_state != PROS_PROCESS_REAP_IDLE &&
         reap_state != PROS_PROCESS_REAP_RETRYABLE)) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -2;
    }
    __atomic_store_n(&child->termination_requested, 1u, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, flags);
    return process_exit_internal(child, exit_code, 1u);
}

int process_loader_worker_init(void)
{
    if (process_exit_worker_initialized)
        return 0;
    if (thread_init_kernel(&process_exit_worker_thread,
            0x50524F5300000001ULL,
            (uint64_t)(uintptr_t)process_exit_worker_entry) != 0)
        return -1;
#ifndef PROSENJIT_HOST_TEST
    struct pros_cpu_local *worker_cpu = kernel_cpu_current_local();
    if (!worker_cpu || worker_cpu->logical_id >= 64u) {
        (void)thread_set_state(&process_exit_worker_thread, PROS_THREAD_DEAD);
        (void)thread_reap_kernel(&process_exit_worker_thread);
        return -1;
    }
    /* Keep the reaper on BSP so the legacy PIT path can always wake its HLT. */
    process_exit_worker_thread.cpu_affinity_mask =
        1ULL << worker_cpu->logical_id;
#endif
    if (thread_enqueue(&process_exit_worker_thread) != 0) {
        (void)thread_set_state(&process_exit_worker_thread, PROS_THREAD_DEAD);
        (void)thread_reap_kernel(&process_exit_worker_thread);
        return -1;
    }
    process_exit_worker_initialized = 1u;
    return 0;
}

static void process_exit_worker_entry(void)
{
    for (;;) {
        struct pros_process_exit_job job = {0};
        uint64_t flags = pros_ticket_lock_acquire(&process_exit_queue_lock);
        if (process_exit_queue_count == 0u) {
            /*
             * Keep the kernel worker as the current RUNNING kernel thread
             * while idle. The interrupt scheduler, not cooperative C context
             * switching, is the only path that may select a CPL3 thread.
             * Enqueuers publish the job before sending a reschedule IPI.
             */
            pros_ticket_lock_release(&process_exit_queue_lock, flags);
            __asm__ volatile ("sti; hlt; cli" ::: "memory");
            continue;
        }
        job = process_exit_queue[process_exit_queue_head];
        process_exit_queue[process_exit_queue_head] =
            (struct pros_process_exit_job){0};
        process_exit_queue_head =
            (process_exit_queue_head + 1u) % PROS_PROCESS_EXIT_QUEUE_CAPACITY;
        --process_exit_queue_count;
        pros_ticket_lock_release(&process_exit_queue_lock, flags);

        if (!job.process)
            continue;
        for (;;) {
            int rc;
            __asm__ volatile ("cli" ::: "memory");
            rc = process_exit(job.process, job.exit_code);
            __asm__ volatile ("sti" ::: "memory");
            if (rc == 0 ||
                __atomic_load_n(&job.process->state, __ATOMIC_ACQUIRE) ==
                    PROS_PROCESS_ZOMBIE)
                break;
            /*
             * A CPU/TLB quiescence timeout is retryable. Run other work and
             * retry from this kernel-owned stack; never return to the dead
             * CPL3 thread or release its stack while it is still active.
             */
            __asm__ volatile ("sti; hlt; cli" ::: "memory");
        }
    }
}

int process_request_user_exit(struct pros_process *process, int32_t exit_code)
{
    struct pros_thread *current;
    uint64_t registry_flags, queue_flags;
    if (!process || !process_exit_worker_initialized ||
        !process_registry_cpu_allowed())
        return -1;
    current = thread_current();
    if (!current || current->process != process ||
        current->state != PROS_THREAD_RUNNING)
        return -1;

    registry_flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(process) ||
        process_current_local() != process ||
        !process_is_active(process) ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) !=
            PROS_PROCESS_REAP_IDLE ||
        __atomic_load_n(&process->state, __ATOMIC_ACQUIRE) ==
            PROS_PROCESS_EXITING ||
        process_has_children(process) ||
        __atomic_load_n(&process->exit_work_queued, __ATOMIC_ACQUIRE) != 0u) {
        pros_ticket_lock_release(&process_registry_lock, registry_flags);
        return -1;
    }

    queue_flags = pros_ticket_lock_acquire(&process_exit_queue_lock);
    if (process_exit_queue_count >= PROS_PROCESS_EXIT_QUEUE_CAPACITY) {
        pros_ticket_lock_release(&process_exit_queue_lock, queue_flags);
        pros_ticket_lock_release(&process_registry_lock, registry_flags);
        return -2;
    }

    process->exit_code = exit_code;
    __atomic_store_n(&process->state, PROS_PROCESS_EXITING, __ATOMIC_RELEASE);
    __atomic_store_n(&process->exit_work_queued, 1u, __ATOMIC_RELEASE);
    if (thread_set_state(current, PROS_THREAD_DEAD) != 0) {
        __atomic_store_n(&process->exit_work_queued, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&process->state, PROS_PROCESS_READY, __ATOMIC_RELEASE);
        pros_ticket_lock_release(&process_exit_queue_lock, queue_flags);
        pros_ticket_lock_release(&process_registry_lock, registry_flags);
        return -3;
    }

    process_exit_queue[process_exit_queue_tail].process = process;
    process_exit_queue[process_exit_queue_tail].exit_code = exit_code;
    process_exit_queue_tail =
        (process_exit_queue_tail + 1u) % PROS_PROCESS_EXIT_QUEUE_CAPACITY;
    ++process_exit_queue_count;
    pros_ticket_lock_release(&process_exit_queue_lock, queue_flags);
    pros_ticket_lock_release(&process_registry_lock, registry_flags);
#ifndef PROSENJIT_HOST_TEST
    (void)pros_smp_ipi_kick_online_cpus();
#endif
    return 0;
}

static int process_reap_resources_valid(struct pros_process *child)
{
    uint8_t reserved;
    uint8_t released;

    if (!child ||
        handle_table_validate(&child->handles, PROSENJIT_CAP_RIGHTS_ALL) != 0)
        return -1;

    reserved = __atomic_load_n(&child->address_space_reap_reserved,
                               __ATOMIC_ACQUIRE);
    released = __atomic_load_n(&child->reap_resources_released,
                               __ATOMIC_ACQUIRE);

    if (reserved > 1u || released > 1u)
        return -1;
    if (released == 1u) {
        return (reserved == 0u && !child->address_space.root &&
                !child->root_mount && !child->root_vnode &&
                !child->cwd_vnode) ? 0 : -1;
    }

    if (reserved == 0u) {
        if (address_space_can_reserve_destroy(&child->address_space) != 0)
            return -1;
        if ((child->root_vnode == NULL) != (child->cwd_vnode == NULL) ||
            (child->root_mount == NULL) != (child->root_vnode == NULL))
            return -1;
    } else if (!child->address_space.root ||
               __atomic_load_n(&child->address_space.destroying,
                               __ATOMIC_ACQUIRE) == 0u) {
        return -1;
    }

    /*
     * A shared root/cwd vnode represents two independently owned references.
     * Validate the combined minimum before the first put, otherwise the cwd
     * put could destroy the vnode and make the root put permanently unretryable.
     */
    if (child->root_vnode && child->root_vnode == child->cwd_vnode &&
        __atomic_load_n(&child->root_vnode->refcount, __ATOMIC_ACQUIRE) < 2u)
        return -1;

    if (child->root_vnode &&
        (!child->root_vnode->initialized || !child->root_vnode->ops ||
         child->root_vnode->mount != child->root_mount ||
         __atomic_load_n(&child->root_vnode->refcount, __ATOMIC_ACQUIRE) == 0u))
        return -1;

    if (child->cwd_vnode &&
        (!child->cwd_vnode->initialized || !child->cwd_vnode->ops ||
         child->cwd_vnode->mount != child->root_mount ||
         __atomic_load_n(&child->cwd_vnode->refcount, __ATOMIC_ACQUIRE) == 0u))
        return -1;

    return 0;
}


int process_wait_block_current(struct pros_process *parent, uint64_t pid,
                               struct pros_thread *thread,
                               int32_t *exit_code, uint8_t *blocked_out)
{
    struct pros_process *child;
    uint64_t flags;
    if (!parent || !thread || !exit_code || !blocked_out || pid == 0u ||
        thread_current() != thread || !process_registry_cpu_allowed())
        return -1;
    *blocked_out = 0u;
    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(parent) || !process_is_active(parent) ||
        __atomic_load_n(&parent->reaping, __ATOMIC_ACQUIRE) != 0u) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    child = process_lookup_locked(pid);
    if (!child || child == parent || child->parent != parent ||
        __atomic_load_n(&child->termination_requested, __ATOMIC_ACQUIRE) > 1u) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    if (__atomic_load_n(&child->state, __ATOMIC_ACQUIRE) == PROS_PROCESS_ZOMBIE) {
        if (child->waiter_thread && child->waiter_thread != thread) {
            pros_ticket_lock_release(&process_registry_lock, flags);
            return -2;
        }
        pros_ticket_lock_release(&process_registry_lock, flags);
        return process_wait(parent, pid, exit_code);
    }
    if (!process_is_active(child) ||
        (child->waiter_thread && child->waiter_thread != thread) ||
        thread->state != PROS_THREAD_RUNNING || thread->wait_channel ||
        thread->blocked_syscall != 0u ||
        __atomic_load_n(&thread->blocked_object, __ATOMIC_ACQUIRE) != 0 ||
        atomic_load_explicit(&thread->blocked_wait_kind, memory_order_acquire) !=
            PROS_THREAD_WAIT_NONE) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -2;
    }

    /*
     * Publish the exclusive child waiter and BLOCKED state under the same
     * process-registry admission lock used by process_exit(). Child exit can
     * therefore only happen before this check (seen as ZOMBIE) or after the
     * wait channel and scheduler block are fully published.
     */
    child->waiter_thread = thread;
    thread->blocked_syscall = PROSENJIT_SYS_PROCESS_WAIT;
    atomic_store_explicit(&thread->blocked_wait_kind, PROS_THREAD_WAIT_CHILD,
                          memory_order_release);
    if (thread_block(child) != 0) {
        child->waiter_thread = 0;
        thread->blocked_syscall = 0u;
        atomic_store_explicit(&thread->blocked_wait_kind, PROS_THREAD_WAIT_NONE,
                              memory_order_release);
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -2;
    }
    *blocked_out = 1u;
    pros_ticket_lock_release(&process_registry_lock, flags);
    return 0;
}

static uint32_t process_spawn_string_length(const char *value, uint32_t maximum)
{
    if (!value) return UINT32_MAX;
    for (uint32_t i = 0u; i <= maximum; ++i)
        if (value[i] == '\0') return i;
    return UINT32_MAX;
}

/* Caller holds process_registry_lock. */
static int process_spawn_pid_in_use_locked(uint64_t pid)
{
    for (struct pros_process *it = process_list; it; it = it->next)
        if (it->pid == pid) return 1;
    for (uint32_t i = 0u; i < PROS_PROCESS_SPAWN_SLOT_COUNT; ++i)
        if (process_spawn_slots[i].used && process_spawn_slots[i].pid == pid)
            return 1;
    return 0;
}

static int process_spawn_slot_reserve(struct pros_process *parent,
                                      struct pros_process_spawn_slot **slot_out)
{
    struct pros_process_spawn_slot *slot = 0;
    uint64_t flags;
    if (!parent || !slot_out) return -1;
    *slot_out = 0;
    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(parent) || !process_is_active(parent) ||
        __atomic_load_n(&parent->reaping, __ATOMIC_ACQUIRE) != 0u ||
        parent != process_current()) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    for (uint32_t i = 0u; i < PROS_PROCESS_SPAWN_SLOT_COUNT; ++i)
        if (!process_spawn_slots[i].used) { slot = &process_spawn_slots[i]; break; }
    if (!slot || next_pid == 0u ||
        next_pid >= 0x8000000000000000ULL) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    uint64_t pid = next_pid;
    while (process_spawn_pid_in_use_locked(pid)) {
        if (pid >= 0x7FFFFFFFFFFFFFFFULL) {
            pros_ticket_lock_release(&process_registry_lock, flags);
            return -1;
        }
        ++pid;
    }
    if (pid >= 0x7FFFFFFFFFFFFFFFULL) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    memset(slot, 0, sizeof(*slot));
    slot->used = 1u;
    slot->owner_pid = parent->pid;
    slot->pid = pid;
    next_pid = pid + 1u;
    *slot_out = slot;
    pros_ticket_lock_release(&process_registry_lock, flags);
    return 0;
}

static int process_spawn_close_files(struct pros_process_spawn_slot *slot)
{
    int first_error = 0;
    if (!slot) return -1;
    if (slot->manifest_open) {
        int rc = vfs_file_close(&slot->manifest_file);
        if (rc == PROS_VFS_OK) slot->manifest_open = 0u;
        else first_error = rc;
    }
    if (slot->image_open) {
        int rc = vfs_file_close(&slot->image_file);
        if (rc == PROS_VFS_OK) slot->image_open = 0u;
        else if (!first_error) first_error = rc;
    }
    if (slot->context_cwd) {
        int rc = vfs_vnode_put(slot->context_cwd);
        if (rc == PROS_VFS_OK) slot->context_cwd = 0;
        else if (!first_error) first_error = rc;
    }
    if (slot->context_root) {
        int rc = vfs_vnode_put(slot->context_root);
        if (rc == PROS_VFS_OK) slot->context_root = 0;
        else if (!first_error) first_error = rc;
    }
    return first_error;
}

static void process_spawn_slot_reaped(struct pros_process *child)
{
    struct pros_process_spawn_slot *slot = 0;
    uint64_t flags;
    if (!child)
        return;
    flags = pros_ticket_lock_acquire(&process_registry_lock);
    for (uint32_t i = 0u; i < PROS_PROCESS_SPAWN_SLOT_COUNT; ++i) {
        if (process_spawn_slots[i].used &&
            &process_spawn_slots[i].process == child) {
            slot = &process_spawn_slots[i];
            break;
        }
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
    if (!slot)
        return;

    /*
     * The child is unlinked and its final object reference has been released.
     * Drop any pre-publication rollback snapshot before making the bounded
     * slot reusable; successful spawns already released it at publication.
     */
    vfs_exec_snapshot_release(&slot->image_snapshot);
    volatile uint8_t *manifest = slot->manifest_bytes;
    for (uint32_t i = 0u; i < sizeof(slot->manifest_bytes); ++i)
        manifest[i] = 0u;
    __asm__ volatile ("" : : "r"(slot) : "memory");

    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (slot->used && &slot->process == child) {
        slot->process_registered = 0u;
        slot->process_initialized = 0u;
        if (!slot->cleanup_busy)
            memset(slot, 0, sizeof(*slot));
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
}

static void process_spawn_slot_clear(struct pros_process_spawn_slot *slot)
{
    if (!slot) return;
    vfs_exec_snapshot_release(&slot->image_snapshot);
    volatile uint8_t *manifest = slot->manifest_bytes;
    for (uint32_t i = 0u; i < sizeof(slot->manifest_bytes); ++i)
        manifest[i] = 0u;
    __asm__ volatile ("" : : "r"(slot) : "memory");
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!slot->process_registered && !slot->process_initialized &&
        !slot->cleanup_busy)
        memset(slot, 0, sizeof(*slot));
    pros_ticket_lock_release(&process_registry_lock, flags);
}

static int process_spawn_cleanup_defer(struct pros_process_spawn_slot *slot,
                                       uint64_t *token_out, uint8_t cleanup_mode)
{
    uint64_t flags;
    if (!slot || !token_out) return -1;
    *token_out = 0u;
    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!slot->used || slot->cleanup_pending || slot->cleanup_busy ||
        process_spawn_next_token == 0u || process_spawn_next_token >= 0xFFFFFFFFULL) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }
    slot->cleanup_token = PROS_PROCESS_SPAWN_CLEANUP_TOKEN_BASE |
                          process_spawn_next_token++;
    slot->cleanup_pending = 1u;
    slot->cleanup_mode = cleanup_mode;
    *token_out = slot->cleanup_token;
    pros_ticket_lock_release(&process_registry_lock, flags);
    return 0;
}

int process_spawn_cleanup_retry(struct pros_process *parent, uint64_t token)
{
    struct pros_process_spawn_slot *slot = 0;
    uint64_t flags;
    int rc;
    if (!parent || !token || !process_registry_cpu_allowed() ||
        process_authorization_retain(parent) != 0) return -1;
    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (parent != process_current()) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        (void)object_release(&parent->object);
        return -1;
    }
    for (uint32_t i = 0u; i < PROS_PROCESS_SPAWN_SLOT_COUNT; ++i) {
        struct pros_process_spawn_slot *candidate = &process_spawn_slots[i];
        if (candidate->used && candidate->cleanup_pending &&
            candidate->cleanup_token == token && candidate->owner_pid == parent->pid) {
            if (candidate->cleanup_busy) {
                pros_ticket_lock_release(&process_registry_lock, flags);
                (void)object_release(&parent->object);
                return -2;
            }
            candidate->cleanup_busy = 1u;
            slot = candidate;
            break;
        }
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
    if (!slot) {
        (void)object_release(&parent->object);
        return -1;
    }
    uint8_t cleanup_mode = slot->cleanup_mode;
    if (cleanup_mode == 2u && slot->process_registered) {
        if (process_state(&slot->process) != PROS_PROCESS_ZOMBIE) {
            rc = process_exit(&slot->process, -1);
            if (rc != 0 && process_state(&slot->process) != PROS_PROCESS_ZOMBIE) {
                flags = pros_ticket_lock_acquire(&process_registry_lock);
                slot->cleanup_busy = 0u;
                pros_ticket_lock_release(&process_registry_lock, flags);
                (void)object_release(&parent->object);
                return -2;
            }
        }
        int32_t ignored = 0;
        rc = process_wait(parent, slot->pid, &ignored);
        flags = pros_ticket_lock_acquire(&process_registry_lock);
        if (rc == 0 ||
            (slot->used && !slot->process_registered &&
             !slot->process_initialized)) {
            if (slot->used)
                memset(slot, 0, sizeof(*slot));
            rc = 0;
        } else {
            slot->cleanup_busy = 0u;
        }
        pros_ticket_lock_release(&process_registry_lock, flags);
        (void)object_release(&parent->object);
        return rc == 0 ? 0 : -2;
    }
    if (cleanup_mode == 3u && slot->process_initialized &&
        !slot->process_registered) {
        rc = process_spawn_close_files(slot);
        if (rc == 0)
            rc = process_release_resources(&slot->process);
        if (rc == 0) {
            /*
             * This pre-registration child can no longer be observed by a
             * loader. Keep the slot exclusively claimed while dropping its
             * snapshot, wiping manifest bytes and finalizing the process,
             * all outside process_registry_lock.
             */
            pros_ticket_lock_release(&process_registry_lock, flags);
            vfs_exec_snapshot_release(&slot->image_snapshot);
            volatile uint8_t *manifest = slot->manifest_bytes;
            for (uint32_t i = 0u; i < sizeof(slot->manifest_bytes); ++i)
                manifest[i] = 0u;
            __asm__ volatile ("" : : "r"(slot) : "memory");
            rc = object_release(&slot->process.object);
            flags = pros_ticket_lock_acquire(&process_registry_lock);
        }
        if (rc == 0 && slot->used && slot->cleanup_busy &&
            slot->cleanup_token == token && !slot->process_registered) {
            slot->process_initialized = 0u;
            memset(slot, 0, sizeof(*slot));
        } else {
            slot->cleanup_busy = 0u;
            if (rc == 0)
                rc = -1;
        }
        pros_ticket_lock_release(&process_registry_lock, flags);
        (void)object_release(&parent->object);
        return rc == 0 ? 0 : -2;
    }
    rc = process_spawn_close_files(slot);
    if (rc == 0) {
        vfs_exec_snapshot_release(&slot->image_snapshot);
        volatile uint8_t *bytes = slot->manifest_bytes;
        for (uint32_t i = 0u; i < sizeof(slot->manifest_bytes); ++i) bytes[i] = 0u;
    }
    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (rc == 0) memset(slot, 0, sizeof(*slot));
    else slot->cleanup_busy = 0u;
    pros_ticket_lock_release(&process_registry_lock, flags);
    (void)object_release(&parent->object);
    return rc == 0 ? 0 : -2;
}

static int process_spawn_register_staged(struct pros_process_spawn_slot *slot,
                                         struct pros_process *parent)
{
    struct pros_process *child;
    struct pros_vfs_vnode *undo_root = 0;
    struct pros_vfs_vnode *undo_cwd = 0;
    uint64_t flags;
    int rc = -1;
    if (!slot || !parent || !slot->used || !slot->pid) return -1;
    child = &slot->process;
    if (process_init(child, slot->pid, PROS_SECURITY_LIMITED) != 0) return -1;
    slot->process_initialized = 1u;
    child->uid = parent->uid;
    child->gid = parent->gid;
    child->fs_uid = parent->fs_uid;
    child->fs_gid = parent->fs_gid;
    child->fs_identity_valid = parent->fs_identity_valid;
    child->parent = parent;
    child->parent_pid = parent->pid;
    atomic_store_explicit(&child->spawn_staged, 1u, memory_order_release);
    /*
     * The staged child is not yet authorized to execute. The manifest-bound
     * one-shot token gates ELF loading; do not pre-mark this state as granted.
     */
    child->application_exec_authorized = 0u;

    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(parent) || !process_is_active(parent) ||
        __atomic_load_n(&parent->reaping, __ATOMIC_ACQUIRE) != 0u ||
        !parent->root_mount || !parent->root_mount->active ||
        !parent->root_vnode || !parent->cwd_vnode ||
        parent->root_vnode->mount != parent->root_mount ||
        parent->cwd_vnode->mount != parent->root_mount ||
        parent->root_vnode->type != PROS_VFS_NODE_DIRECTORY ||
        parent->cwd_vnode->type != PROS_VFS_NODE_DIRECTORY ||
        vfs_vnode_get(parent->root_vnode) != PROS_VFS_OK) {
        rc = -1;
    } else if (vfs_vnode_get(parent->cwd_vnode) != PROS_VFS_OK) {
        undo_root = parent->root_vnode;
        rc = -1;
    } else {
        child->root_mount = parent->root_mount;
        child->root_vnode = parent->root_vnode;
        child->cwd_vnode = parent->cwd_vnode;
        rc = process_register_locked(child);
        if (rc == 0) {
            slot->process_registered = 1u;
        } else {
            child->root_mount = 0;
            child->root_vnode = 0;
            child->cwd_vnode = 0;
            undo_root = parent->root_vnode;
            undo_cwd = parent->cwd_vnode;
        }
    }
    pros_ticket_lock_release(&process_registry_lock, flags);

    /*
     * A failed registration must return both inherited references. If either
     * put fails, keep the exact reference in the slot so cleanup retry owns it.
     */
    if (undo_cwd) {
        if (vfs_vnode_put(undo_cwd) == PROS_VFS_OK)
            undo_cwd = 0;
        else
            slot->context_cwd = undo_cwd;
    }
    if (undo_root) {
        if (vfs_vnode_put(undo_root) == PROS_VFS_OK)
            undo_root = 0;
        else
            slot->context_root = undo_root;
    }

    if (rc != 0) {
        if (process_spawn_close_files(slot) == 0 &&
            process_release_resources(child) == 0) {
            (void)object_release(&child->object);
            slot->process_initialized = 0u;
        }
        return -1;
    }
    return 0;
}

int process_spawn_path(struct pros_process *parent,
                       const char *image_path, const char *manifest_path,
                       const char *const *argv, uint32_t argc,
                       const char *const *envp, uint32_t envc,
                       uint64_t *pid_out, uint64_t *cleanup_token_out)
{
    struct pros_process_spawn_slot *slot = 0;
    struct pros_vfs_mount *mount = 0;
    struct pros_vfs_vnode *root = 0, *cwd = 0;
    struct pros_app_manifest manifest;
    struct pros_app_authorization app_authorization = {0};
    struct pros_elf_load_result load_result;
    uint32_t image_path_length, manifest_path_length;
    uint64_t aggregate;
    int rc = -1;
    if (!parent || !pid_out || !cleanup_token_out ||
        (argc && !argv) || (envc && !envp) ||
        argc > PROSENJIT_PROCESS_SPAWN_MAX_ARGS ||
        envc > PROSENJIT_PROCESS_SPAWN_MAX_ENVS)
        return -1;
    *pid_out = 0u;
    *cleanup_token_out = 0u;
    image_path_length = process_spawn_string_length(image_path, PROS_VFS_PATH_MAX);
    manifest_path_length = process_spawn_string_length(manifest_path, PROS_VFS_PATH_MAX);
    if (image_path_length == 0u || image_path_length == UINT32_MAX ||
        manifest_path_length == 0u || manifest_path_length == UINT32_MAX)
        return -1;
    aggregate = (uint64_t)image_path_length + manifest_path_length + 2u;
    for (uint32_t i = 0u; i < argc; ++i) {
        uint32_t n = process_spawn_string_length(argv[i],
            PROSENJIT_PROCESS_SPAWN_MAX_STRING);
        if (n == UINT32_MAX || aggregate + (uint64_t)n + 1u >
                PROSENJIT_PROCESS_SPAWN_REQUEST_MAX)
            return -1;
        aggregate += (uint64_t)n + 1u;
    }
    for (uint32_t i = 0u; i < envc; ++i) {
        uint32_t n = process_spawn_string_length(envp[i],
            PROSENJIT_PROCESS_SPAWN_MAX_STRING);
        if (n == UINT32_MAX || aggregate + (uint64_t)n + 1u >
                PROSENJIT_PROCESS_SPAWN_REQUEST_MAX)
            return -1;
        aggregate += (uint64_t)n + 1u;
    }
    if (process_authorization_retain(parent) != 0)
        return -1;
    if (process_spawn_slot_reserve(parent, &slot) != 0) {
        (void)object_release(&parent->object);
        return -2;
    }

    if (process_vfs_context_acquire(parent, &mount, &root, &cwd) != 0) {
        rc = -3;
        goto spawn_finish;
    }
    slot->context_root = root;
    slot->context_cwd = cwd;
    root = 0;
    cwd = 0;
    rc = vfs_process_exec_open(mount, slot->context_root,
                               slot->context_cwd, image_path, &slot->image_file);
    if (rc != PROS_VFS_OK)
        goto spawn_finish;
    slot->image_open = 1u;
    rc = vfs_file_exec_snapshot(&slot->image_file,
        PROS_APP_MANIFEST_MAX_IMAGE_BYTES, &slot->image_snapshot);
    if (rc != PROS_VFS_OK)
        goto spawn_finish;

    rc = vfs_process_file_open(mount, slot->context_root,
                               slot->context_cwd, manifest_path,
                               &slot->manifest_file);
    if (rc != PROS_VFS_OK)
        goto spawn_finish;
    slot->manifest_open = 1u;
    /*
     * The detached application manifest is a canonical fixed-size object.
     * Reject both truncation and trailing bytes at the VFS boundary rather
     * than reading only the prefix and accidentally authenticating a
     * non-canonical file whose suffix was ignored.
     */
    if (!slot->manifest_file.vnode ||
        slot->manifest_file.vnode->type != PROS_VFS_NODE_FILE ||
        slot->manifest_file.vnode->size != PROS_APP_MANIFEST_BYTES) {
        rc = PROS_VFS_EIO;
        goto spawn_finish;
    }
    {
        uint32_t total = 0u;
        while (total < sizeof(slot->manifest_bytes)) {
            uint32_t got = 0u;
            rc = vfs_file_read(&slot->manifest_file,
                slot->manifest_bytes + total,
                (uint32_t)sizeof(slot->manifest_bytes) - total, &got);
            if (rc != PROS_VFS_OK)
                goto spawn_finish;
            if (got == 0u)
                break;
            if (got > sizeof(slot->manifest_bytes) - total) {
                rc = PROS_VFS_EIO;
                goto spawn_finish;
            }
            total += got;
        }
        slot->manifest_length = total;
    }

spawn_finish:
    if (cwd) {
        int put_rc = vfs_vnode_put(cwd);
        cwd = 0;
        if (put_rc != PROS_VFS_OK && rc == PROS_VFS_OK) rc = put_rc;
    }
    if (root) {
        int put_rc = vfs_vnode_put(root);
        root = 0;
        if (put_rc != PROS_VFS_OK && rc == PROS_VFS_OK) rc = put_rc;
    }
    if (rc != PROS_VFS_OK) {
        int close_rc = process_spawn_close_files(slot);
        if (close_rc != 0) {
            if (process_spawn_cleanup_defer(slot, cleanup_token_out, 1u) != 0) {
                (void)object_release(&parent->object);
                return -4;
            }
            (void)object_release(&parent->object);
            return -5;
        }
        process_spawn_slot_clear(slot);
        (void)object_release(&parent->object);
        return rc;
    }

    if (process_spawn_close_files(slot) != 0) {
        if (process_spawn_cleanup_defer(slot, cleanup_token_out, 1u) != 0) {
            (void)object_release(&parent->object);
            return -4;
        }
        (void)object_release(&parent->object);
        return -5;
    }
    rc = pros_app_manifest_parse(slot->manifest_bytes, slot->manifest_length,
                                 &manifest);
    if (rc == PROS_APP_MANIFEST_OK)
        rc = pros_app_manifest_verify(&manifest, slot->image_snapshot.data,
                                      slot->image_snapshot.size);
    if (rc != PROS_APP_MANIFEST_OK) {
        process_spawn_slot_clear(slot);
        (void)object_release(&parent->object);
        return rc;
    }

    /* Only a trusted exact image/manifest pair may reserve a child PID. */
    if (process_spawn_register_staged(slot, parent) != 0) {
        if (slot->process_initialized) {
            if (process_spawn_cleanup_defer(slot, cleanup_token_out, 3u) != 0) {
                (void)object_release(&parent->object);
                return -12;
            }
            (void)object_release(&parent->object);
            return -13;
        }
        process_spawn_slot_clear(slot);
        (void)object_release(&parent->object);
        return -6;
    }
    rc = pros_app_manifest_authorize(&manifest, &slot->process,
        slot->image_snapshot.data, slot->image_snapshot.size,
        &app_authorization);
    if (rc != PROS_APP_MANIFEST_OK) {
        rc = -7;
        goto rollback_spawn;
    }
    if (pros_elf_load_app_authorized_with_args(&slot->process,
            slot->image_snapshot.data, slot->image_snapshot.size,
            &app_authorization, argv, argc, envp, envc,
            &load_result) != PROS_ELF_OK) {
        rc = -8;
        goto rollback_spawn;
    }
    if (thread_init_user(&slot->thread, &slot->process,
            0x8000000000000000ULL | slot->pid) != 0) {
        rc = -8;
        goto rollback_spawn;
    }
    slot->thread_initialized = 1u;

    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(&slot->process) ||
        !process_spawn_staged(&slot->process) || !process_is_active(parent) ||
        slot->process.application_exec_authorized != 0u) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        rc = -9;
        goto rollback_spawn;
    }
    /* Security admission needs a schedulable state, but the staged bit keeps
     * the process and PID hidden until admission and queue insertion finish. */
    __atomic_store_n(&slot->process.state, PROS_PROCESS_READY, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, flags);

    uint64_t quarantine_id = 0u;
    rc = pros_app_manifest_admit(&manifest, slot->image_snapshot.data,
        slot->image_snapshot.size, &slot->process, timer_ticks(), &quarantine_id);
    if (rc != PROS_APP_MANIFEST_OK) {
        rc = rc == PROS_APP_MANIFEST_EQUARANTINED ? -14 : -15;
        goto rollback_spawn;
    }

    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(&slot->process) ||
        !process_spawn_staged(&slot->process) ||
        process_state(&slot->process) != PROS_PROCESS_READY ||
        security_is_quarantined(&slot->process) ||
        !process_is_active(parent)) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        rc = -16;
        goto rollback_spawn;
    }
    /*
     * The process becomes PID-visible only in the same transaction that
     * successfully publishes its initial CPL3 thread to the shared run queue.
     */
    atomic_store_explicit(&slot->process.spawn_staged, 0u, memory_order_release);
    if (thread_enqueue(&slot->thread) != 0) {
        atomic_store_explicit(&slot->process.spawn_staged, 1u, memory_order_release);
        __atomic_store_n(&slot->process.state, PROS_PROCESS_NEW, __ATOMIC_RELEASE);
        pros_ticket_lock_release(&process_registry_lock, flags);
        rc = -10;
        goto rollback_spawn;
    }
    pros_ticket_lock_release(&process_registry_lock, flags);

    *pid_out = slot->pid;
    pros_app_authorization_clear(&app_authorization);
    vfs_exec_snapshot_release(&slot->image_snapshot);
    (void)object_release(&parent->object);
    return 0;

rollback_spawn:
    pros_app_authorization_clear(&app_authorization);
    if (slot->process_registered) {
        if (process_exit(&slot->process, -1) == 0) {
            int32_t ignored_status = 0;
            if (process_wait(parent, slot->pid, &ignored_status) == 0) {
                (void)object_release(&parent->object);
                return rc;
            }
        }
        /* Preserve any still-owned child state for an explicit cleanup retry. */
        if (process_spawn_cleanup_defer(slot, cleanup_token_out, 2u) == 0) {
            (void)object_release(&parent->object);
            return -11;
        }
        (void)object_release(&parent->object);
        return -12;
    }
    if (slot->process_initialized &&
        process_release_resources(&slot->process) == 0) {
        (void)object_release(&slot->process.object);
        slot->process_initialized = 0u;
    }
    if (slot->process_initialized &&
        process_spawn_cleanup_defer(slot, cleanup_token_out, 3u) == 0) {
        (void)object_release(&parent->object);
        return -11;
    }
    process_spawn_slot_clear(slot);
    (void)object_release(&parent->object);
    return rc;
}

int process_loader_selftest(void)
{
    if (pros_app_manifest_selftest() != 0)
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    for (uint32_t i = 0u; i < PROS_PROCESS_SPAWN_SLOT_COUNT; ++i) {
        if (process_spawn_slots[i].used) {
            pros_ticket_lock_release(&process_registry_lock, flags);
            return -2;
        }
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
    return 0;
}

void process_cancel_child_wait(struct pros_thread *thread)
{
    if (!thread || !process_registry_cpu_allowed())
        return;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    for (struct pros_process *child = process_list; child; child = child->next) {
        if (child->waiter_thread == thread) {
            child->waiter_thread = 0;
            break;
        }
    }
    pros_ticket_lock_release(&process_registry_lock, flags);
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
    child = 0;
    /*
     * A failed, unpublished spawn remains hidden from general PID lookup,
     * but its direct parent must still be able to reap its zombie during
     * rollback/cleanup-token retry.
     */
    for (struct pros_process *candidate = process_list; candidate;
         candidate = candidate->next) {
        if (candidate->pid == pid && candidate->parent == parent) {
            child = candidate;
            break;
        }
    }
    if (!child || child == parent ||
        (child->waiter_thread && child->waiter_thread != thread_current()) ||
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
     * Reaping blocks new process activity; the reservation preflight proves
     * no CPU, user-range pin, or current CR3 still references the address
     * space. Existing pending TLB unmaps are drained after reservation.
     */
    if (process_reap_resources_valid(child) != 0){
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

    /*
     * Thread stack teardown must run before the address-space gate is closed,
     * because it unmaps the owned kernel stacks. Once every thread is gone,
     * reserve destruction before the first handle/VFS release. A failed later
     * cleanup keeps this reservation for the next wait/reap attempt.
     */
    if (__atomic_load_n(&child->reap_resources_released,
                        __ATOMIC_ACQUIRE) == 0u) {
        if (__atomic_load_n(&child->address_space_reap_reserved,
                            __ATOMIC_ACQUIRE) == 0u) {
            if (address_space_destroy_reserve(&child->address_space) != 0) {
                process_reap_unclaim(child);
                (void)object_release(&child->object);
                (void)object_release(&parent->object);
                return -3;
            }
            __atomic_store_n(&child->address_space_reap_reserved, 1u,
                             __ATOMIC_RELEASE);
        }

        /* Stack teardown precedes address-space destruction and runs outside locks. */
        if (process_release_resources(child) != 0) {
            process_reap_unclaim(child);
            (void)object_release(&child->object);
            (void)object_release(&parent->object);
            return -4;
        }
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
    child->waiter_thread = 0;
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
    process_spawn_slot_reaped(child);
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
    if (!process || state > PROS_PROCESS_DEAD || !process_registry_cpu_allowed())
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_live(process) ||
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

int process_grant_handle_staged(struct pros_process *process,
                                struct pros_object *object,
                                uint64_t rights,
                                uint64_t *handle_out)
{
    uint64_t handle;
    uint64_t flags;

    if (!handle_out)
        return -1;
    *handle_out = PROSENJIT_HANDLE_INVALID;
    if (!process_registry_cpu_allowed() || !process || !object || rights == 0u ||
        (rights & ~process->capability_policy) != 0u)
        return -1;

    /*
     * Staged grants are limited to the hidden bootstrap state. Hold registry
     * ownership across handle installation so publication/reaping cannot race
     * the grant. Normal callers must continue using process_grant_handle().
     */
    flags = pros_ticket_lock_acquire(&process_registry_lock);
    if (!process_is_registered_locked(process) || process->pid != 1u ||
        process->parent != 0 ||
        __atomic_load_n(&process->state, __ATOMIC_ACQUIRE) != PROS_PROCESS_NEW ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&process->quarantined, __ATOMIC_ACQUIRE) != 0u) {
        pros_ticket_lock_release(&process_registry_lock, flags);
        return -1;
    }

    handle = handle_alloc(&process->handles, object, rights);
    pros_ticket_lock_release(&process_registry_lock, flags);
    if (handle == PROSENJIT_HANDLE_INVALID)
        return -1;
    *handle_out = handle;
    return 0;
}

int process_grant_handle(struct pros_process *process,
                         struct pros_object *object,
                         uint64_t rights,
                         uint64_t *handle_out) {
    if (handle_out)
        *handle_out = PROSENJIT_HANDLE_INVALID;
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
    struct pros_process staged;
    struct pros_process duplicate_candidate;
    struct pros_process parent;
    struct pros_process child;
    int32_t exit_code = 0;
    int staged_registered = 0;
    int duplicate_created = 0;
    int staged_error = 0;

    if (process_manager_init() != 0)
        return -1;

    /*
     * A staged NEW process reserves its PID but is not visible to normal
     * lookup callers. Exercise borrowed and retained lookup, then attempt a
     * duplicate process_create. Its PID preflight must reject before it
     * initializes (and therefore overwrites) the caller's candidate storage.
     */
    if (process_init(&staged, 1000u, PROS_SECURITY_LIMITED) != 0)
        return -20;
    if (process_register(&staged) != 0) {
        (void)process_release_resources(&staged);
        return -20;
    }
    staged_registered = 1;
    /* Mirror the hidden NEW state used by process_spawn_register_staged(). */
    atomic_store_explicit(&staged.spawn_staged, 1u, memory_order_release);
    if (process_state(&staged) != PROS_PROCESS_NEW ||
        process_lookup(staged.pid) != 0 ||
        process_lookup_retain(staged.pid) != 0) {
        staged_error = -21;
        goto staged_cleanup;
    }
    /*
     * Internal authorization may retain the exact unpublished staged child,
     * while ordinary PID lookup must continue to hide it.
     */
    if (process_authorization_retain(&staged) != 0) {
        staged_error = -251;
        goto staged_cleanup;
    }
    if (__atomic_load_n(&staged.object.refcount, __ATOMIC_ACQUIRE) != 2u) {
        (void)object_release(&staged.object);
        staged_error = -252;
        goto staged_cleanup;
    }
    if (object_release(&staged.object) != 0 ||
        __atomic_load_n(&staged.object.refcount, __ATOMIC_ACQUIRE) != 1u) {
        staged_error = -26;
        goto staged_cleanup;
    }
    atomic_store_explicit(&staged.spawn_staged, 0u, memory_order_release);

    /* process_create() must reject the reserved PID before process_init()
     * can clear caller-owned storage. A return-code-only assertion would miss
     * an implementation that initializes the candidate and rejects it later. */
    memset(&duplicate_candidate, 0xA5, sizeof(duplicate_candidate));
    int duplicate_rc = process_create(0, &duplicate_candidate, staged.pid,
                                      PROS_SECURITY_LIMITED);
    if (duplicate_rc == 0)
        duplicate_created = 1;
    for (size_t i = 0; i < sizeof(duplicate_candidate); ++i) {
        if (((const unsigned char *)&duplicate_candidate)[i] != 0xA5u) {
            staged_error = -24;
            goto staged_cleanup;
        }
    }
    if (duplicate_created) {
        staged_error = -23;
        goto staged_cleanup;
    }
    if (process_state(&staged) != PROS_PROCESS_NEW ||
        process_lookup(staged.pid) != 0 ||
        staged.address_space.root == 0) {
        staged_error = -23;
        goto staged_cleanup;
    }

    staged.state = PROS_PROCESS_DEAD;
    if (process_release_resources(&staged) != 0 ||
        process_unregister(&staged) != 0) {
        staged_error = -22;
        goto staged_cleanup;
    }
    staged_registered = 0;
    goto staged_complete;

staged_cleanup:
    atomic_store_explicit(&staged.spawn_staged, 0u, memory_order_release);
    if (duplicate_created) {
        duplicate_candidate.state = PROS_PROCESS_DEAD;
        if (process_release_resources(&duplicate_candidate) == 0)
            (void)process_unregister(&duplicate_candidate);
    }
    if (staged_registered) {
        staged.state = PROS_PROCESS_DEAD;
        if (process_release_resources(&staged) == 0)
            (void)process_unregister(&staged);
    }
    return staged_error;

staged_complete:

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
