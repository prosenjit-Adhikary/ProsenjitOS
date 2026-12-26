#include "process.h"
#include <string.h>
#include "../../include/abi/syscall.h"
#include "paging.h"
#include "thread.h"
#include "security_monitor.h"
#include "ticket_lock.h"
#ifndef PROSENJIT_HOST_TEST
#include "kernel_cpu.h"
#include "cpu_local.h"
#endif

extern int paging_switch_kernel(void);

static struct pros_process *current_process;
static int process_is_live(const struct pros_process *process);
static int process_is_active(const struct pros_process *process);
static int process_release_resources(struct pros_process *process);
static int process_has_children(const struct pros_process *process);
static struct pros_process *process_list;
static uint64_t next_pid = 1;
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
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    return cpu && cpu->is_bsp == 1u;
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
            __atomic_load_n(&it->state, __ATOMIC_ACQUIRE) != PROS_PROCESS_DEAD &&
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
        process->address_space.root != 0u ||
        __atomic_load_n(&process->object.refcount, __ATOMIC_ACQUIRE) != expected_refs ||
        (reap_owner
             ? __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 1u
             : __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 0u) ||
        thread_process_has_live(process) || thread_process_is_current(process) ||
        (struct pros_process *)(uintptr_t)0 == process) {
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
        process->address_space.root != 0u ||
        __atomic_load_n(&process->object.refcount, __ATOMIC_ACQUIRE) != expected_refs ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 1u ||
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
    struct pros_process *old_current = current_process;
    process_list = 0;
    current_process = 0;
    next_pid = 1u;
#ifndef PROSENJIT_HOST_TEST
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
    return process_unregister_internal(process, 0);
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
#endif

static int process_is_live(const struct pros_process *process) {
    return process && process->object.type == PROS_OBJECT_PROCESS &&
           process->object.refcount != 0;
}

static int process_is_active(const struct pros_process *process) {
    return process_is_live(process) &&
           process->state != PROS_PROCESS_ZOMBIE &&
           process->state != PROS_PROCESS_DEAD;
}

static int process_has_children(const struct pros_process *process) {
    if (!process) return 0;
    for (struct pros_process *child = process_list; child; child = child->next)
        if (child->parent == process && child->state != PROS_PROCESS_DEAD)
            return 1;
    return 0;
}

static int process_release_resources(struct pros_process *process) {
    if (!process) return -1;
    if (handle_table_close_all(&process->handles) != 0) return -1;
    return address_space_destroy(&process->address_space);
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
    process->state = PROS_PROCESS_NEW;
    process->exit_code = 0;
    process->quarantined = 0;
    process->quarantine_previous_state = 0;
    process->user_entry = 0;
    process->user_stack_top = 0;
    process->parent = 0;
    process->next = 0;
    process->capability_policy = (security_level == PROS_SECURITY_SUPER)
        ? PROSENJIT_CAP_RIGHTS_ALL
        : (PROSENJIT_CAP_RIGHTS_ALL & ~PROSENJIT_CAP_ADMIN);
    process->syscall_policy = PROSENJIT_SYSCALL_POLICY_ALL;
    handle_table_init(&process->handles);
    return 0;
}

int process_create(struct pros_process *parent,
                   struct pros_process *child,
                   uint64_t pid,
                   uint32_t security_level) {
    if (!child || pid == 0) return -1;
    if (parent && !process_is_active(parent)) return -1;
    if (process_lookup(pid) != 0) return -1;
    if (process_init(child, pid, security_level) != 0) return -1;

    child->parent_pid = parent ? parent->pid : 0;
    child->parent = parent;
    child->state = PROS_PROCESS_READY;
    if (process_register(child) != 0) {
        (void)process_release_resources(child);
        return -1;
    }

    /*
     * Security-monitor state is keyed by PID. A PID may be reused only
     * after the previous process has been fully reaped, so discard any
     * historical monitor score before the new lifetime becomes observable.
     * This prevents inherited quarantine/block scores across PID reuse.
     */
    (void)pros_security_monitor_clear(child->pid);
    return 0;
}

int process_exit(struct pros_process *process, int32_t exit_code) {
    if (!process_is_live(process) ||
        process->state == PROS_PROCESS_DEAD ||
        process->state == PROS_PROCESS_ZOMBIE ||
        process_has_children(process))
        return -1;
#ifndef PROSENJIT_HOST_TEST
    {
        uint64_t flags;
        __asm__ volatile ("pushfq; popq %0" : "=r"(flags));
        if (flags & (1ULL << 9))
            return -1;
    }
#endif

    if (current_process == process) {
        /*
         * Return to the kernel address space before terminating the current
         * process. process_set_current also publishes the CPU-local process
         * mirror; a failed CR3 transition leaves both states untouched.
         */
        process_set_current(0);
        if (current_process == process)
            return -1;
    }

    if (thread_terminate_process(process) != 0)
        return -1;

    /* Publish the exit result only after the irreversible thread transition
     * has succeeded, keeping failed exits observationally non-destructive. */
    process->exit_code = exit_code;
    process->quarantined = 0u;
    process->quarantine_previous_state = 0u;
    process->state = PROS_PROCESS_ZOMBIE;
    return 0;
}
int process_wait(struct pros_process *parent, uint64_t pid, int32_t *exit_code) {
    if (!process_is_active(parent) || !exit_code || pid == 0) return -1;
    struct pros_process *child = process_lookup(pid);
    if (!child || child->parent != parent) return -1;
    if (child->state != PROS_PROCESS_ZOMBIE) return -2;
    if (child->object.refcount != 1 || !thread_process_reapable(child)) return -3;
    int32_t child_exit_code = child->exit_code;
    if (process_release_resources(child) != 0) return -4;
    child->state = PROS_PROCESS_DEAD;
    if (process_unregister(child) != 0) {
        /* Keep a fully reaped process visible if final unlinking fails. */
        child->state = PROS_PROCESS_ZOMBIE;
        return -5;
    }
    *exit_code = child_exit_code;
    return 0;
}

int process_set_state(struct pros_process *process, uint32_t state) {
    if (!process_is_live(process) || state > PROS_PROCESS_DEAD) return -1;
    if (process->state == PROS_PROCESS_DEAD &&
        state != PROS_PROCESS_DEAD) return -1;
    /* A quarantined process must remain scheduler-blocked until the security
     * quarantine is explicitly cleared. */
    if (process->quarantined && state != PROS_PROCESS_BLOCKED)
        return -1;
    process->state = state;
    return 0;
}

uint32_t process_state(const struct pros_process *process) {
    return process_is_live(process) ? process->state : PROS_PROCESS_DEAD;
}

uint64_t process_allowed_capabilities(const struct pros_process *process) {
    return process_is_live(process) ? process->capability_policy : 0;
}

uint64_t process_allowed_syscalls(const struct pros_process *process) {
    return process_is_live(process) ? process->syscall_policy : 0;
}

int process_set_syscall_policy(struct pros_process *process, uint64_t policy) {
    if (!process_is_active(process) ||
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
    if (!process_is_active(actor) || !process_is_active(target) ||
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
    if (!process_is_active(process) || !object || !handle_out || rights == 0 ||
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
    if (!process_is_active(process) ||
        (required_rights & ~process->capability_policy) != 0) return -1;
    return handle_check(&process->handles, handle, required_rights,
                        expected_type);
}

int process_handle_type(const struct pros_process *process,
                        uint64_t handle,
                        uint16_t *type_out) {
    if (!process_is_active(process) || !type_out || handle == PROSENJIT_HANDLE_INVALID)
        return -1;

    uint32_t slot = (uint32_t)(handle & 0xFFULL);
    uint16_t generation = (uint16_t)(handle >> 8);
    if (slot == 0 || slot >= PROSENJIT_HANDLE_MAX || generation == 0)
        return -1;

    const struct pros_handle_entry *entry = &process->handles.entries[slot];
    if (!entry->object || entry->generation != generation ||
        entry->object->refcount == 0)
        return -1;

    *type_out = entry->object->type;
    return 0;
}

int process_close_handle(struct pros_process *process, uint64_t handle) {
    if (!process_is_active(process)) return -1;
    return handle_close(&process->handles, handle);
}

uint64_t process_duplicate_handle(struct pros_process *process,
                                  uint64_t source_handle,
                                  uint64_t requested_rights) {
    if (!process_is_active(process) || requested_rights == 0 ||
        (requested_rights & ~process->capability_policy) != 0)
        return PROSENJIT_HANDLE_INVALID;
    return handle_duplicate(&process->handles, source_handle, requested_rights);
}

uint64_t process_transfer_handle_copy(struct pros_process *source,
                                      struct pros_process *target,
                                      uint64_t source_handle,
                                      uint64_t requested_rights) {
    if (!process_is_active(source) || !process_is_active(target) ||
        source == target || requested_rights == 0 ||
        (requested_rights & ~target->capability_policy) != 0)
        return PROSENJIT_HANDLE_INVALID;

    /*
     * Transfer is an explicit authority: the source handle must carry
     * TRANSFER, while the new handle may only retain rights already held
     * by that source handle. The source handle itself remains valid.
     */
    if (handle_check(&source->handles, source_handle,
                     PROSENJIT_CAP_TRANSFER, PROS_OBJECT_NONE) != 0)
        return PROSENJIT_HANDLE_INVALID;

    uint32_t slot = (uint32_t)(source_handle & 0xFFULL);
    uint16_t generation = (uint16_t)(source_handle >> 8);
    if (slot == 0 || slot >= PROSENJIT_HANDLE_MAX || generation == 0)
        return PROSENJIT_HANDLE_INVALID;

    struct pros_handle_entry *entry = &source->handles.entries[slot];
    if (!entry->object || entry->generation != generation ||
        (requested_rights & ~entry->rights) != 0)
        return PROSENJIT_HANDLE_INVALID;

    return handle_alloc(&target->handles, entry->object, requested_rights);
}


uint64_t process_transfer_handle_move(struct pros_process *source,
                                      struct pros_process *target,
                                      uint64_t source_handle,
                                      uint64_t requested_rights) {
    if (!process_is_active(source) || !process_is_active(target) ||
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

void process_set_current(struct pros_process *process) {
#ifndef PROSENJIT_HOST_TEST
    uint64_t irq_flags = process_irq_save_disable();
#endif
    struct pros_process *old = current_process;
    struct pros_process *next = process_is_active(process) ? process : 0;
#ifdef PROSENJIT_HOST_TEST
    /* Host fixtures do not execute privileged CR3 or GS_BASE operations. */
    current_process = next;
#else
    if (next != old) {
        struct pros_cpu_local *cpu = kernel_cpu_current_local();
        if (!cpu || cpu->logical_id >= 64u) {
            process_irq_restore(irq_flags);
            return;
        }

        if (next) {
            if (address_space_cpu_enter(&next->address_space,
                                        cpu->logical_id) != 0) {
                process_irq_restore(irq_flags);
                return;
            }
            if (address_space_switch(&next->address_space) != 0) {
                (void)address_space_cpu_leave(&next->address_space,
                                              cpu->logical_id);
                process_irq_restore(irq_flags);
                return;
            }
            current_process = next;
        } else {
            if (paging_switch_kernel() != 0) {
                process_irq_restore(irq_flags);
                return;
            }
            current_process = 0;
        }

        /* Old residency is retired only after CR3 has changed on this CPU. */
        if (old &&
            (!next || old->address_space.root != next->address_space.root))
            (void)address_space_cpu_leave(&old->address_space,
                                          cpu->logical_id);
    }
    kernel_cpu_set_current_process(current_process);
#endif
#ifndef PROSENJIT_HOST_TEST
    process_irq_restore(irq_flags);
#endif
}

struct pros_process *process_current(void) {
    return current_process;
}

int process_selftest(void)
{
    struct pros_process parent;
    struct pros_process child;
    int32_t exit_code = 0;

    if (process_manager_init() != 0)
        return -1;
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
    if (process_create(&parent, &child, 1002u, PROS_SECURITY_LIMITED) == 0)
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
    if (process_wait(&parent, child.pid, &exit_code) != 0 ||
        exit_code != 42 ||
        process_lookup(child.pid) != 0)
        return -9;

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
