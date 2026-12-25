#include "process.h"

_Static_assert(sizeof(_Atomic uint32_t) == sizeof(uint32_t),
               "atomic process state must preserve the process ABI");
#include "../../include/abi/syscall.h"
#include "paging.h"
#include "thread.h"
#include "security_monitor.h"
#include "kernel_cpu.h"
#include "cpu_local.h"
#include "irq_state.h"
#include "ticket_lock.h"

extern int paging_switch_kernel(void);

static int process_is_live(const struct pros_process *process);
static int process_is_active(const struct pros_process *process);
static int process_release_resources(struct pros_process *process);
static int process_has_children(const struct pros_process *process);
static int process_storage_is_registered(const struct pros_process *process);
static struct pros_process *process_list;
static struct pros_ticket_lock process_registry_lock = PROS_TICKET_LOCK_INITIALIZER;
static uint64_t next_pid = 1;

/* Address-space ownership follows the executing CPU, not a global pointer. */
static struct pros_process *process_current_local(void) {
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    return cpu ? (struct pros_process *)(uintptr_t)cpu->current_process : 0;
}

int process_manager_init(void) {
    uint64_t irq_flags = pros_ticket_lock_acquire(&process_registry_lock);
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu) {
        pros_ticket_lock_release(&process_registry_lock, irq_flags);
        return -1;
    }

    /*
     * A manager reset must not discard the software owner while CR3 still
     * names that process. Leave its address space before clearing ownership.
     */
    if (cpu->current_process != 0u) {
        struct pros_process *old =
            (struct pros_process *)(uintptr_t)cpu->current_process;
        if (paging_switch_kernel() != 0) {
            pros_ticket_lock_release(&process_registry_lock, irq_flags);
            return -1;
        }
        if (old)
            (void)address_space_cpu_leave(&old->address_space, cpu->logical_id);
        cpu->current_process = 0u;
    }
    process_list = 0;
    next_pid = 1;
    pros_ticket_lock_release(&process_registry_lock, irq_flags);
    return 0;
}

static struct pros_process * process_lookup_impl(uint64_t pid) {
    for (struct pros_process *p = process_list; p; p = p->next)
        if (p->pid == pid && p->state != PROS_PROCESS_DEAD &&
            !__atomic_load_n(&p->reaping, __ATOMIC_ACQUIRE))
            return p;
    return 0;
}
static int process_lookup_matches(uint64_t pid,
                                  const struct pros_process *expected) {
    struct pros_process *process = process_lookup_retain(pid);
    int matches = process == expected;
    if (process && object_release(&process->object) != 0)
        return 0;
    return matches;
}
struct pros_process *process_lookup_retain(uint64_t pid) {
    uint64_t irq_flags = pros_ticket_lock_acquire(&process_registry_lock);
    struct pros_process *process = process_lookup_impl(pid);
    if (process && object_retain(&process->object) != 0)
        process = 0;
    pros_ticket_lock_release(&process_registry_lock, irq_flags);
    return process;
}

/*
 * Process-owned thread publication is a two-registry transaction. The caller
 * holds this process gate while acquiring thread_registry_lock and publishing
 * the thread. Process exit, state transitions and final unregister use the
 * same gate, so they cannot pass between admission and publication.
 *
 * Lock order is process_registry_lock -> thread_registry_lock ->
 * scheduler_queue_lock. Callers must release in reverse order and must not
 * call back into process management while holding thread_registry_lock alone.
 */
int process_thread_attach_lock(struct pros_process *process,
                               uint64_t *irq_flags_out) {
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!process || !cpu || cpu->is_bsp != 1u || !irq_flags_out)
        return -1;

    uint64_t irq_flags = pros_ticket_lock_acquire(&process_registry_lock);
    struct pros_process *it = process_list;
    while (it && it != process)
        it = it->next;

    if (it != process || !process_is_active(process) ||
        __atomic_load_n(&process->quarantined, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 0u) {
        pros_ticket_lock_release(&process_registry_lock, irq_flags);
        return -1;
    }

    *irq_flags_out = irq_flags;
    return 0; /* Caller now owns process_registry_lock. */
}

void process_thread_attach_unlock(uint64_t irq_flags) {
    pros_ticket_lock_release(&process_registry_lock, irq_flags);
}

static int process_reap_claim(struct pros_process *parent,
                              struct pros_process *child);
static void process_reap_unclaim(struct pros_process *child);

#if defined(PROS_PROCESS_TEST_HOOKS)
uint64_t process_test_registry_lock(void) {
    return pros_ticket_lock_acquire(&process_registry_lock);
}

void process_test_registry_unlock(uint64_t irq_flags) {
    pros_ticket_lock_release(&process_registry_lock, irq_flags);
}

uint32_t process_test_registry_lock_waiters(void) {
    uint32_t next = __atomic_load_n(&process_registry_lock.next, __ATOMIC_ACQUIRE);
    uint32_t owner = __atomic_load_n(&process_registry_lock.owner, __ATOMIC_ACQUIRE);
    return next - owner;
}

/* Test-only access to the exact production claim/unclaim primitives. */
int process_test_reap_claim(struct pros_process *parent,
                            struct pros_process *child) {
    return process_reap_claim(parent, child);
}

void process_test_reap_unclaim(struct pros_process *child) {
    process_reap_unclaim(child);
}
#endif

/*
 * Claim exclusive process reaping while the registry lock still serializes
 * every retained lookup. The registry and this wait operation must be the
 * only references at claim time. A lookup that wins first raises refcount
 * and makes the claim fail; a claim that wins first closes future lookups.
 */
static int process_reap_claim(struct pros_process *parent,
                              struct pros_process *child) {
    if (!parent || !child) return -1;
    uint64_t irq_flags = pros_ticket_lock_acquire(&process_registry_lock);
    struct pros_process *it = process_list;
    while (it && it != child) it = it->next;
    int rc = -1;
    if (it == child && child->parent == parent &&
        child->state == PROS_PROCESS_ZOMBIE &&
        !__atomic_load_n(&child->reaping, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&child->object.refcount, __ATOMIC_ACQUIRE) == 2u) {
        __atomic_store_n(&child->reaping, 1u, __ATOMIC_RELEASE);
        rc = 0;
    }
    pros_ticket_lock_release(&process_registry_lock, irq_flags);
    return rc;
}

/* Release a claim after a retryable failure; partial cleanup is idempotent. */
static void process_reap_unclaim(struct pros_process *child) {
    if (!child) return;
    uint64_t irq_flags = pros_ticket_lock_acquire(&process_registry_lock);
    struct pros_process *it = process_list;
    while (it && it != child) it = it->next;
    if (it == child)
        __atomic_store_n(&child->reaping, 0u, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, irq_flags);
}


static int process_register_impl(struct pros_process *process) {
    if (!process_is_live(process) || process->pid == 0)
        return -1;
    for (struct pros_process *it = process_list; it; it = it->next)
        if (it->pid == process->pid && it->state != PROS_PROCESS_DEAD)
            return -1;
    process->next = process_list;
    process_list = process;
    if (process->pid >= next_pid) {
        if (process->pid == UINT64_MAX)
            next_pid = UINT64_MAX;
        else
            next_pid = process->pid + 1;
    }
    return 0;
}
int process_register(struct pros_process *process) {
    uint64_t irq_flags = pros_ticket_lock_acquire(&process_registry_lock);
    int rc = process_register_impl(process);
    pros_ticket_lock_release(&process_registry_lock, irq_flags);
    return rc;
}


static int process_unregister_internal(struct pros_process *process,
                                       int reap_owner) {
    /*
     * The process list and thread registry are still BSP-owned globals.
     * Keep local scheduling out while validating, reaping, and unlinking so
     * another local thread cannot observe a partially removed lifetime.
     */
    uint64_t irq_flags = pros_ticket_lock_acquire(&process_registry_lock);
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!process || !cpu || cpu->is_bsp != 1u) {
        pros_ticket_lock_release(&process_registry_lock, irq_flags);
        return -1;
    }
    struct pros_process **link = &process_list;
    while (*link && *link != process) link = &(*link)->next;
    if (!*link || process->state != PROS_PROCESS_DEAD ||
        process->address_space.root != 0 || process->object.refcount != 1 ||
        (!reap_owner && __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE)) ||
        thread_process_has_live(process) || thread_process_is_current(process)) {
        pros_ticket_lock_release(&process_registry_lock, irq_flags);
        return -1;
    }

    /*
     * Leave the current CR3 and clear CPU-local ownership before reaping or
     * unlinking the process. If the CR3 transition fails, registry/lifetime
     * state remains untouched and the caller can retry safely.
     */
    if ((struct pros_process *)(uintptr_t)cpu->current_process == process) {
        if (paging_switch_kernel() != 0) {
            pros_ticket_lock_release(&process_registry_lock, irq_flags);
            return -1;
        }
        (void)address_space_cpu_leave(&process->address_space, cpu->logical_id);
        cpu->current_process = 0u;
    }

    if (thread_reap_process(process) != 0) {
        pros_ticket_lock_release(&process_registry_lock, irq_flags);
        return -1;
    }
    *link = process->next;
    process->next = 0;
    pros_ticket_lock_release(&process_registry_lock, irq_flags);

    /*
     * Security telemetry is lifetime-scoped. At final reap, discard
     * the PID's monitor state before the process object disappears,
     * so no historical score/action can leak into a later lifetime.
     */
    (void)pros_security_monitor_clear(process->pid);

    if (object_release(&process->object) != 0)
        return -1;
    return 0;
}

int process_unregister(struct pros_process *process) {
    return process_unregister_internal(process, 0);
}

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
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!process || !cpu || cpu->is_bsp != 1u)
        return -1;

    /*
     * Preflight every fallible resource boundary before dropping capability
     * references. The current process lifecycle is BSP-only; local IRQ
     * exclusion prevents a local scheduler transition between preflight and
     * commit. AP scheduling remains disabled, so this is not an SMP claim.
     */
    uint64_t irq_flags = pros_irq_save_disable();
    if (address_space_can_destroy(&process->address_space) != 0) {
        pros_irq_restore(irq_flags);
        return -11;
    }
    if (handle_table_validate(&process->handles,
                              PROSENJIT_CAP_RIGHTS_ALL) != 0) {
        pros_irq_restore(irq_flags);
        return -12;
    }

    if (handle_table_close_all(&process->handles) != 0) {
        pros_irq_restore(irq_flags);
        return -13;
    }
    if (address_space_destroy(&process->address_space) != 0) {
        pros_irq_restore(irq_flags);
        return -14;
    }
    pros_irq_restore(irq_flags);
    return 0;
}

int process_init(struct pros_process *process,
                 uint64_t pid,
                 uint32_t security_level) {
    if (!process || process_storage_is_registered(process)) return -1;
    if (security_level != PROS_SECURITY_LIMITED &&
        security_level != PROS_SECURITY_SUPER) return -1;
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
    __atomic_store_n(&process->reaping, 0u, __ATOMIC_RELEASE);
    process->exit_code = 0;
    __atomic_store_n(&process->quarantined, 0u, __ATOMIC_RELEASE);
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

static int process_storage_is_registered(const struct pros_process *process) {
    if (!process) return 0;
    uint64_t irq_flags = pros_ticket_lock_acquire(&process_registry_lock);
    int registered = 0;
    for (struct pros_process *it = process_list; it; it = it->next) {
        if (it == process) {
            registered = 1;
            break;
        }
    }
    pros_ticket_lock_release(&process_registry_lock, irq_flags);
    return registered;
}

int process_create(struct pros_process *parent,
                   struct pros_process *child,
                   uint64_t pid,
                   uint32_t security_level) {
    if (!child || pid == 0) return -1;
    if (parent && !process_is_active(parent)) return -1;
    /* process_init() rejects storage already owned by the process registry. */
    if (process_init(child, pid, security_level) != 0) return -1;

    uint64_t irq_flags = pros_irq_save_disable();
    if (parent && !process_is_active(parent)) {
        pros_irq_restore(irq_flags);
        (void)process_release_resources(child);
        return -1;
    }
    child->parent_pid = parent ? parent->pid : 0;
    child->parent = parent;
    child->state = PROS_PROCESS_READY;
    int register_rc = process_register(child);
    pros_irq_restore(irq_flags);
    if (register_rc != 0) {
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
    /*
     * Exit and thread publication share process_registry_lock. The lock order
     * is process registry -> thread registry -> scheduler queue, so an attach
     * either publishes completely before termination inspects the thread
     * registry, or observes the process after it has become ineligible.
     * Local IRQ exclusion is retained for the current-CPU CR3/scheduler state;
     * it is not a substitute for this cross-CPU registry gate.
     */
    uint64_t irq_flags = pros_irq_save_disable();
    uint64_t registry_flags =
        pros_ticket_lock_acquire(&process_registry_lock);
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu || cpu->is_bsp != 1u || !process_is_live(process) ||
        process->state == PROS_PROCESS_DEAD ||
        process->state == PROS_PROCESS_ZOMBIE ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 0u ||
        process_has_children(process)) {
        pros_ticket_lock_release(&process_registry_lock, registry_flags);
        pros_irq_restore(irq_flags);
        return -1;
    }

    if ((struct pros_process *)(uintptr_t)cpu->current_process == process) {
        /*
         * Return to the kernel address space before terminating the current
         * process. A failed CR3 transition leaves process/thread ownership
         * unchanged and keeps exit retryable.
         */
        if (paging_switch_kernel() != 0) {
            pros_ticket_lock_release(&process_registry_lock, registry_flags);
            pros_irq_restore(irq_flags);
            return -1;
        }
        (void)address_space_cpu_leave(&process->address_space, cpu->logical_id);
        cpu->current_process = 0u;
    }

    if (thread_terminate_process(process) != 0) {
        pros_ticket_lock_release(&process_registry_lock, registry_flags);
        pros_irq_restore(irq_flags);
        return -1;
    }

    /* Publish ZOMBIE only after every admitted thread has been terminated. */
    process->exit_code = exit_code;
    __atomic_store_n(&process->quarantined, 0u, __ATOMIC_RELEASE);
    process->quarantine_previous_state = 0u;
    __atomic_store_n(&process->state, PROS_PROCESS_ZOMBIE, __ATOMIC_RELEASE);
    pros_ticket_lock_release(&process_registry_lock, registry_flags);
    pros_irq_restore(irq_flags);
    return 0;
}
static int process_wait_impl(struct pros_process *parent, uint64_t pid, int32_t *exit_code) {
    if (!process_is_active(parent) || !exit_code || pid == 0) return -1;

    /*
     * Keep the registry object alive for the complete wait/reap transaction.
     * The registry owns one reference; this lookup owns the second. A third
     * reference means another external owner still observes the child, so do
     * not begin irreversible teardown.
     */
    struct pros_process *child = process_lookup_retain(pid);
    if (!child) return -1;
    if (child->parent != parent) {
        (void)object_release(&child->object);
        return -1;
    }
    if (process_reap_claim(parent, child) != 0) {
        (void)object_release(&child->object);
        return -31;
    }
    if (!thread_process_reapable(child)) {
        process_reap_unclaim(child);
        (void)object_release(&child->object);
        return -32;
    }
    int32_t child_exit_code = child->exit_code;

    /*
     * Perform the full thread reap before releasing process handles or its
     * address space. thread_reap_process() repeats the read-only checks and
     * additionally validates every owned kernel stack, stack-range arithmetic,
     * active TSS RSP0, and the current RSP before it changes thread ownership.
     * Running that operation first ensures a late stack/TSS preflight failure
     * leaves the ZOMBIE process resources intact and the wait can be retried.
     *
     * If later resource teardown fails, the process remains ZOMBIE with its
     * thread records already detached; a retry is safe because the reap is
     * idempotent for a process with no remaining registered threads.
     */
    if (thread_reap_process(child) != 0) {
        process_reap_unclaim(child);
        (void)object_release(&child->object);
        return -4;
    }
    int resource_release_rc = process_release_resources(child);
    if (resource_release_rc != 0) {
        process_reap_unclaim(child);
        (void)object_release(&child->object);
        return -100 + resource_release_rc;
    }

    child->state = PROS_PROCESS_DEAD;
    /* Drop the temporary wait reference; unregister consumes the registry ref. */
    if (object_release(&child->object) != 0) {
        child->state = PROS_PROCESS_ZOMBIE;
        process_reap_unclaim(child);
        return -5;
    }
    if (process_unregister_internal(child, 1) != 0) {
        /* Keep a fully reaped process visible if final unlinking fails. */
        child->state = PROS_PROCESS_ZOMBIE;
        process_reap_unclaim(child);
        return -52;
    }
    *exit_code = child_exit_code;
    return 0;
}
int process_wait(struct pros_process *parent, uint64_t pid, int32_t *exit_code) {
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    /* Process/thread registry teardown is still BSP-owned. */
    if (!cpu || cpu->is_bsp != 1u)
        return -1;
    uint64_t irq_flags = pros_irq_save_disable();
    int rc = process_wait_impl(parent, pid, exit_code);
    pros_irq_restore(irq_flags);
    return rc;
}


static int process_set_state_impl(struct pros_process *process, uint32_t state) {
    if (!process_is_live(process) || state > PROS_PROCESS_DEAD ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE))
        return -1;

    /* Registered processes are serialized with reap claims by this lock.
     * Unregistered process objects remain usable by isolated admission tests. */
    if (process->state == PROS_PROCESS_DEAD &&
        state != PROS_PROCESS_DEAD) return -1;
    /* A quarantined process must remain scheduler-blocked until the security
     * quarantine is explicitly cleared. */
    if (process->quarantined && state != PROS_PROCESS_BLOCKED)
        return -1;
    process->state = state;
    return 0;
}
int process_set_state(struct pros_process *process, uint32_t state) {
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    /* Process state transitions remain BSP-owned until AP lifecycle locking
     * and remote execution references are implemented. */
    if (!cpu || cpu->is_bsp != 1u)
        return -1;
    uint64_t irq_flags = pros_ticket_lock_acquire(&process_registry_lock);
    int rc = process_set_state_impl(process, state);
    pros_ticket_lock_release(&process_registry_lock, irq_flags);
    return rc;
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

    struct pros_object *object = handle_acquire(
        (struct pros_handle_table *)&process->handles, handle, 0, PROS_OBJECT_NONE);
    if (!object) return -1;
    *type_out = object->type;
    return object_release(object);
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
    return handle_transfer_copy(&source->handles, &target->handles,
                                source_handle, requested_rights);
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

int process_set_current(struct pros_process *process) {
    /*
     * Publish residency before loading a new CR3, then retire the old
     * residency only after the hardware switch succeeds. Destroy therefore
     * cannot reclaim tables in the enter/switch or switch/leave windows.
     */
    uint64_t irq_flags = pros_irq_save_disable();
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu) {
        pros_irq_restore(irq_flags);
        return -1;
    }

    struct pros_process *old =
        (struct pros_process *)(uintptr_t)cpu->current_process;
    struct pros_process *next = process_is_active(process) ? process : 0;
    if (old == next) {
        pros_irq_restore(irq_flags);
        return 0;
    }

    if (next) {
        if (address_space_cpu_enter(&next->address_space,
                                    cpu->logical_id) != 0) {
            pros_irq_restore(irq_flags);
            return -1;
        }
        if (address_space_switch(&next->address_space) != 0) {
            (void)address_space_cpu_leave(&next->address_space,
                                          cpu->logical_id);
            pros_irq_restore(irq_flags);
            return -1;
        }
        cpu->current_process = (uint64_t)(uintptr_t)next;
    } else {
        if (paging_switch_kernel() != 0) {
            pros_irq_restore(irq_flags);
            return -1;
        }
        cpu->current_process = 0u;
    }

    if (old)
        (void)address_space_cpu_leave(&old->address_space, cpu->logical_id);

    pros_irq_restore(irq_flags);
    return 0;
}

struct pros_process *process_current(void) {
    return process_current_local();
}

/*
 * Retain the CPU's current process while holding the registry lock. The lock
 * serializes this acquisition with process_unregister(), so the object cannot
 * be reclaimed between reading current_process and incrementing its refcount.
 */
struct pros_process *process_current_retain(void) {
    uint64_t irq_flags = pros_ticket_lock_acquire(&process_registry_lock);
    struct pros_process *process = process_current_local();
    if (process && object_retain(&process->object) != 0)
        process = 0;
    pros_ticket_lock_release(&process_registry_lock, irq_flags);
    return process;
}

int process_selftest(void)
{
    struct pros_process parent;
    struct pros_process child;
    struct pros_process attach_child;
    struct pros_process unregistered_attach_child;
    struct pros_process *saved_current = process_current();
    struct pros_process *registered_init = saved_current;
    int32_t exit_code = 0;

    /*
     * This is an in-place lifecycle self-test, not a manager reset. Preserve
     * the boot process registry and current address-space owner.
     */
    if (!registered_init || saved_current != registered_init ||
        !process_lookup_matches(1u, registered_init))
        return -1;

    /*
     * Exercise manager reset while a process address space is active, but
     * preserve the live boot registry around this destructive reset API.
     */
    struct pros_process *saved_list = process_list;
    uint64_t saved_next_pid = next_pid;
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu)
        return -17;
    uint64_t irq_flags = pros_irq_save_disable();
    if (process_manager_init() != 0) {
        process_list = saved_list;
        next_pid = saved_next_pid;
        pros_irq_restore(irq_flags);
        return -18;
    }
    uint64_t active_cr3 = 0u;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(active_cr3));
    if (cpu->current_process != 0u ||
        (active_cr3 & ~0xFFFULL) !=
            ((uint64_t)(uintptr_t)paging_kernel_root() & ~0xFFFULL)) {
        process_list = saved_list;
        next_pid = saved_next_pid;
        if (saved_current)
            (void)process_set_current(saved_current);
        pros_irq_restore(irq_flags);
        return -19;
    }
    process_list = saved_list;
    next_pid = saved_next_pid;
    if (process_set_current(saved_current) != 0 ||
        process_current() != saved_current) {
        pros_irq_restore(irq_flags);
        return -20;
    }
    pros_irq_restore(irq_flags);

    if (!process_lookup_matches(registered_init->pid, registered_init))
        return -21;
    if (process_create(0, &parent, 1001u, PROS_SECURITY_SUPER) != 0)
        return -2;
    if (parent.state != PROS_PROCESS_READY ||
        !process_lookup_matches(1001u, &parent))
        return -3;

    /* Retained lookup must pin the object until the caller releases it. */
    struct pros_process *retained_parent = process_lookup_retain(parent.pid);
    if (retained_parent != &parent || parent.object.refcount != 2u ||
        object_release(&retained_parent->object) != 0 ||
        parent.object.refcount != 1u)
        return -35;

    if (process_create(&parent, &child, 1002u, PROS_SECURITY_LIMITED) != 0)
        return -4;

    /* BSP-only lifecycle entry points must fail closed on an AP identity. */
    uint32_t saved_is_bsp = cpu->is_bsp;
    cpu->is_bsp = 0u;
    int ap_exit_rejected = process_exit(&child, 99) != 0;
    child.state = PROS_PROCESS_READY; /* Restore if a guard regresses. */
    int ap_terminate_rejected = thread_terminate_process(&child) != 0;
    int ap_reap_rejected = thread_reap_process(&child) != 0;
    uint64_t *child_root_before_ap_release = child.address_space.root;
    int ap_resource_release_rejected =
        process_release_resources(&child) != 0 &&
        child.address_space.root == child_root_before_ap_release;
    int ap_wait_rejected =
        process_wait(&parent, child.pid, &exit_code) == -1;
    cpu->is_bsp = saved_is_bsp;
    if (!ap_exit_rejected || !ap_terminate_rejected ||
        !ap_reap_rejected || !ap_resource_release_rejected ||
        !ap_wait_rejected ||
        child.state != PROS_PROCESS_READY)
        return -37;
    if (parent.uid != 0u || parent.gid != 0u ||
        child.uid != 1002u || child.gid != 1002u)
        return -30;
    if (!parent.fs_identity_valid || parent.fs_uid != 1001u ||
        parent.fs_gid != 1001u || !child.fs_identity_valid ||
        child.fs_uid != 1002u || child.fs_gid != 1002u)
        return -31;
    if (child.parent != &parent || child.parent_pid != parent.pid)
        return -5;
    /* Reusing registered storage must be rejected before process_init() can
     * overwrite the live address-space root or handle table. */
    uint64_t *child_root_before_duplicate = child.address_space.root;
    if (process_create(&parent, &child, 1002u, PROS_SECURITY_LIMITED) == 0 ||
        child.address_space.root != child_root_before_duplicate)
        return -6;

    /* Current-process publication must follow a successful CR3 transition. */
    if (process_set_current(&parent) != 0 ||
        process_current() != &parent)
        return -32;

    /* Current-process retention must pin the object across concurrent reap. */
    struct pros_process *retained_current = process_current_retain();
    int current_retain_valid =
        retained_current == &parent && parent.object.refcount == 2u;
    if (retained_current &&
        object_release(&retained_current->object) != 0)
        return -36;
    if (!current_retain_valid || parent.object.refcount != 1u)
        return -36;

    if (process_set_current(0) != 0 || process_current() != 0)
        return -33;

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

    /*
     * Deterministic lookup-vs-reap admission checks. A lookup reference that
     * wins first prevents the exclusive claim; a claim that wins first makes
     * retained registry lookup rejects the zombie until the claim is released.
     */
    struct pros_process *waiter_ref = process_lookup_retain(child.pid);
    struct pros_process *racing_lookup = process_lookup_retain(child.pid);
    if (waiter_ref != &child || racing_lookup != &child ||
        __atomic_load_n(&child.object.refcount, __ATOMIC_ACQUIRE) != 3u ||
        process_reap_claim(&parent, &child) == 0 ||
        object_release(&racing_lookup->object) != 0)
        return -38;
    if (process_reap_claim(&parent, &child) != 0 ||
        process_reap_claim(&parent, &child) == 0 ||
        !process_lookup_matches(child.pid, 0) ||
        process_lookup_retain(child.pid) != 0) {
        process_reap_unclaim(&child);
        (void)object_release(&waiter_ref->object);
        return -39;
    }
    if (object_release(&waiter_ref->object) != 0) {
        process_reap_unclaim(&child);
        return -40;
    }
    process_reap_unclaim(&child);
    if (!process_lookup_matches(child.pid, &child))
        return -41;

    int reap_wait_rc = process_wait(&parent, child.pid, &exit_code);
    if (reap_wait_rc != 0) return -100 + reap_wait_rc;
    if (exit_code != 42 || !process_lookup_matches(child.pid, 0))
        return -9;

    /* A zombie process must never become the current address-space owner. */
    if (process_set_current(&child) != 0 || process_current() != 0)
        return -34;

    /*
     * In-place admission checks. The barrier-controlled concurrent test in
     * tests/process_attach_race_test.c exercises this same lock API against
     * process state transition and final unregister on host threads.
     */
    uint64_t attach_flags = 0u;
    if (process_create(&parent, &attach_child, 1003u,
                       PROS_SECURITY_LIMITED) != 0 ||
        process_thread_attach_lock(&attach_child, &attach_flags) != 0)
        return -42;
    process_thread_attach_unlock(attach_flags);
    if (process_set_state(&attach_child, PROS_PROCESS_DEAD) != 0 ||
        process_release_resources(&attach_child) != 0 ||
        process_unregister(&attach_child) != 0 ||
        process_thread_attach_lock(&attach_child, &attach_flags) == 0)
        return -43;

    if (process_create(&parent, &unregistered_attach_child, 1004u,
                       PROS_SECURITY_LIMITED) != 0 ||
        process_set_state(&unregistered_attach_child, PROS_PROCESS_DEAD) != 0 ||
        process_release_resources(&unregistered_attach_child) != 0 ||
        process_unregister(&unregistered_attach_child) != 0 ||
        process_thread_attach_lock(&unregistered_attach_child,
                                   &attach_flags) == 0)
        return -46;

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
    if (!process_lookup_matches(registered_init->pid, registered_init))
        return -15;
    if (process_set_current(saved_current) != 0 ||
        process_current() != saved_current)
        return -16;
    return 0;
}
