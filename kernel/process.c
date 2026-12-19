#include "process.h"
#include "vfs.h"
#include "../../include/abi/syscall.h"
#include "paging.h"
#include "thread.h"
#include "security_monitor.h"
#include "device_broker.h"

extern int paging_switch_kernel(void);

static struct pros_process *current_process;
static int process_is_live(const struct pros_process *process);
static int process_is_active(const struct pros_process *process);
static int process_release_resources(struct pros_process *process);
static int process_has_children(const struct pros_process *process);
static struct pros_process *process_list;
static uint64_t next_pid = 1;
/* Serializes authorization pins against the final process unregister path. */
static volatile uint32_t process_lifetime_lock;

static void process_lifetime_lock_acquire(void) {
    while (__atomic_exchange_n(&process_lifetime_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        while (__atomic_load_n(&process_lifetime_lock, __ATOMIC_RELAXED) != 0u) { }
    }
}
static void process_lifetime_lock_release(void) {
    __atomic_store_n(&process_lifetime_lock, 0u, __ATOMIC_RELEASE);
}

int process_manager_init(void) {
    __atomic_store_n(&process_lifetime_lock, 0u, __ATOMIC_RELAXED);
    process_list = 0;
    current_process = 0;
    next_pid = 1;
    return 0;
}

struct pros_process *process_lookup(uint64_t pid) {
    for (struct pros_process *p = process_list; p; p = p->next)
        if (p->pid == pid && p->state != PROS_PROCESS_DEAD)
            return p;
    return 0;
}

/*
 * Resolve and pin a runnable process while holding the list/reap gate.
 * Unlike process_lookup(), the returned pointer owns a reference and must
 * be released with object_release() by the caller.
 */
struct pros_process *process_lookup_retain(uint64_t pid) {
    struct pros_process *result = 0;
    if (pid == 0u)
        return 0;

    process_lifetime_lock_acquire();
    for (struct pros_process *p = process_list; p; p = p->next) {
        if (p->pid != pid || p->object.type != PROS_OBJECT_PROCESS ||
            (p->state != PROS_PROCESS_READY &&
             p->state != PROS_PROCESS_RUNNING) ||
            p->quarantined || p->reaping)
            continue;
        if (object_retain(&p->object) == 0)
            result = p;
        break;
    }
    process_lifetime_lock_release();
    return result;
}

int process_register(struct pros_process *process) {
    if (!process_is_live(process) || process->pid == 0 ||
        process->reaping)
        return -1;

    process_lifetime_lock_acquire();
    for (struct pros_process *it = process_list; it; it = it->next) {
        if (it->pid == process->pid && it->state != PROS_PROCESS_DEAD) {
            process_lifetime_lock_release();
            return -1;
        }
    }
    process->next = process_list;
    process_list = process;
    if (process->pid >= next_pid) {
        if (process->pid == UINT64_MAX)
            next_pid = UINT64_MAX;
        else
            next_pid = process->pid + 1;
    }
    process_lifetime_lock_release();
    return 0;
}

static int process_unregister_claimed(struct pros_process *process) {
    if (!process) return -1;

    process_lifetime_lock_acquire();
    struct pros_process **link = &process_list;
    while (*link && *link != process) link = &(*link)->next;
    if (!*link || process->state != PROS_PROCESS_DEAD || !process->reaping ||
        process->address_space.root != 0 ||
        __atomic_load_n(&process->object.refcount, __ATOMIC_ACQUIRE) != 1u ||
        thread_process_has_live(process) || thread_process_is_current(process)) {
        process_lifetime_lock_release();
        return -1;
    }
    process_lifetime_lock_release();

    if (thread_reap_process(process) != 0)
        return -1;

    process_lifetime_lock_acquire();
    link = &process_list;
    while (*link && *link != process) link = &(*link)->next;
    if (!*link || process->state != PROS_PROCESS_DEAD || !process->reaping ||
        __atomic_load_n(&process->object.refcount, __ATOMIC_ACQUIRE) != 1u) {
        process_lifetime_lock_release();
        return -1;
    }
    *link = process->next;
    process->next = 0;
    if (current_process == process) {
        current_process = 0;
        (void)paging_switch_kernel();
    }
    process_lifetime_lock_release();

    (void)pros_security_monitor_clear(process->pid);
    return object_release(&process->object);
}

int process_unregister(struct pros_process *process) {
    if (!process) return -1;

    process_lifetime_lock_acquire();
    struct pros_process **link = &process_list;
    while (*link && *link != process) link = &(*link)->next;
    if (!*link || process->state != PROS_PROCESS_DEAD || process->reaping ||
        process->address_space.root != 0 ||
        __atomic_load_n(&process->object.refcount, __ATOMIC_ACQUIRE) != 1u ||
        thread_process_has_live(process) || thread_process_is_current(process)) {
        process_lifetime_lock_release();
        return -1;
    }
    process->reaping = 1u;
    process_lifetime_lock_release();

    if (process_unregister_claimed(process) != 0) {
        process_lifetime_lock_acquire();
        if (process->state == PROS_PROCESS_DEAD)
            process->reaping = 0u;
        process_lifetime_lock_release();
        return -1;
    }
    return 0;
}

int process_authorization_retain(struct pros_process *process) {
    if (!process) return -1;
    process_lifetime_lock_acquire();
    int rc = -1;
    if (process->object.type == PROS_OBJECT_PROCESS &&
        (process->state == PROS_PROCESS_READY ||
         process->state == PROS_PROCESS_RUNNING) &&
        !process->quarantined && !process->reaping &&
        object_retain(&process->object) == 0)
        rc = 0;
    process_lifetime_lock_release();
    return rc;
}


static int process_is_live(const struct pros_process *process) {
    return process && process->object.type == PROS_OBJECT_PROCESS &&
           __atomic_load_n(&process->object.refcount, __ATOMIC_ACQUIRE) != 0u;
}

static int process_is_active(const struct pros_process *process) {
    return process_is_live(process) && !process->reaping &&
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
    if (!process ||
        handle_table_validate(&process->handles, PROSENJIT_CAP_RIGHTS_ALL) != 0 ||
        address_space_can_destroy(&process->address_space) != 0 ||
        (process->root_vnode &&
         (!process->root_vnode->initialized || !process->root_vnode->ops ||
          __atomic_load_n(&process->root_vnode->refcount, __ATOMIC_ACQUIRE) == 0u)))
        return -1;

    if (handle_table_close_all(&process->handles) != 0) return -1;
    if (address_space_destroy(&process->address_space) != 0) return -1;
    if (process->root_vnode) {
        if (vfs_vnode_put(process->root_vnode) != PROS_VFS_OK) return -1;
        process->root_vnode = 0;
    }
    return 0;
}

int process_init(struct pros_process *process,
                 uint64_t pid,
                 uint32_t security_level) {
    if (!process) return -1;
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
    process->exit_code = 0;
    process->quarantined = 0;
    process->quarantine_previous_state = 0;
    process->reaping = 0u;
    process->exec_authorized = 0u;
    process->root_vnode = 0;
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

    /*
     * Validate all ownership edges before the CR3 transition. This ensures
     * known termination failures cannot leave the process running in the
     * kernel address space with its process state still published as current.
     */
    if (thread_process_termination_preflight(process) != 0)
        return -1;

    if (current_process == process) {
        if (paging_switch_kernel() != 0)
            return -1;
    }

    if (thread_terminate_process(process) != 0) {
        /*
         * The termination routine repeats its preflight. If an unexpected
         * change is observed after switching CR3, restore the process address
         * space before returning a retryable failure.
         */
        if (current_process == process &&
            address_space_switch(&process->address_space) != 0)
            return -2;
        return -1;
    }

    if (current_process == process)
        current_process = 0;

    /*
     * Device grants are process-lifetime authority. Revoke them only after
     * thread termination has irreversibly succeeded, so a retryable exit
     * failure never strips authority from a still-live process.
     */
    if (process->pid <= UINT32_MAX)
        pros_device_broker_drop_process((uint32_t)process->pid);

    /* Publish the exit result only after the irreversible thread transition
     * has succeeded, keeping failed exits observationally non-destructive. */
    process->exit_code = exit_code;
    /* A pending initial-user launch token cannot survive process exit. */
    process->exec_authorized = 0u;
    process->quarantined = 0u;
    process->quarantine_previous_state = 0u;
    process->state = PROS_PROCESS_ZOMBIE;
    return 0;
}
int process_wait(struct pros_process *parent, uint64_t pid, int32_t *exit_code) {
    if (!process_is_active(parent) || !exit_code || pid == 0u)
        return -1;

    /*
     * Find and claim the zombie under the same gate used by process lookup
     * pins and final unregister. A raw process_lookup() result is not a
     * lifetime reference and must never escape this critical section.
     */
    struct pros_process *child = 0;
    process_lifetime_lock_acquire();
    for (struct pros_process *it = process_list; it; it = it->next) {
        if (it->pid != pid || it->parent != parent)
            continue;
        child = it;
        break;
    }
    if (!child || child->state != PROS_PROCESS_ZOMBIE || child->reaping ||
        __atomic_load_n(&child->object.refcount, __ATOMIC_ACQUIRE) != 1u) {
        process_lifetime_lock_release();
        return child ? -3 : -1;
    }
    child->reaping = 1u;
    int32_t child_exit_code = child->exit_code;
    process_lifetime_lock_release();

    /*
     * Complete all fallible ownership checks before releasing the first
     * process resource. The reaping claim blocks new process-owned activity.
     */
    if (!thread_process_reapable(child) ||
        handle_table_validate(&child->handles, PROSENJIT_CAP_RIGHTS_ALL) != 0 ||
        address_space_can_destroy(&child->address_space) != 0 ||
        (child->root_vnode &&
         (!child->root_vnode->initialized || !child->root_vnode->ops ||
          __atomic_load_n(&child->root_vnode->refcount, __ATOMIC_ACQUIRE) == 0u))) {
        process_lifetime_lock_acquire();
        child->reaping = 0u;
        process_lifetime_lock_release();
        return -3;
    }

    /*
     * thread_reap_process() performs the full stack-slot, mapping, physical
     * page, TSS RSP0, and current-RSP preflight before unlinking any thread.
     * Reap threads before handles/address space so a rejected stack check
     * leaves all process resources intact.
     */
    if (thread_reap_process(child) != 0) {
        process_lifetime_lock_acquire();
        child->reaping = 0u;
        process_lifetime_lock_release();
        return -3;
    }
    if (process_release_resources(child) != 0)
        return -4; /* Unexpected post-preflight corruption: retain claim for diagnosis. */

    process_lifetime_lock_acquire();
    child->state = PROS_PROCESS_DEAD;
    process_lifetime_lock_release();
    if (process_unregister_claimed(child) != 0)
        return -5;

    *exit_code = child_exit_code;
    return 0;
}

int process_set_state(struct pros_process *process, uint32_t state) {
    if (!process_is_live(process) || state > PROS_PROCESS_DEAD ||
        process->reaping) return -1;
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

int process_handle_type(const struct pros_process *process,uint64_t handle,uint16_t *type_out) {
    struct pros_object *object=0;
    if (!process_is_active(process) || !type_out || handle==PROSENJIT_HANDLE_INVALID ||
        handle_acquire((struct pros_handle_table *)&process->handles,handle,0,PROS_OBJECT_NONE,&object,0)!=0) return -1;
    *type_out=object->type; return object_release(object);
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

uint64_t process_transfer_handle_copy(struct pros_process *source,struct pros_process *target,uint64_t source_handle,uint64_t requested_rights) {
    if (!process_is_active(source) || !process_is_active(target) || source==target || requested_rights==0 ||
        (requested_rights & ~target->capability_policy)!=0) return PROSENJIT_HANDLE_INVALID;
    return handle_transfer_copy(&source->handles,&target->handles,source_handle,requested_rights);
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

int process_set_root(struct pros_process *process, struct pros_vfs_mount *mount)
{
    struct pros_vfs_vnode *new_root = 0;
    struct pros_vfs_vnode *old_root;

    if (!process_is_active(process) || !mount || !mount->active || !mount->root)
        return -1;

    /*
     * Use the VFS lookup admission protocol rather than taking a raw vnode
     * reference. This atomically participates in mount draining: a successful
     * lookup pins the root vnode, so unmount cannot reclaim it while a process
     * owns it.
     */
    if (vfs_kernel_path_lookup(mount, "/", &new_root) != PROS_VFS_OK)
        return -1;
    if (!new_root || new_root != mount->root) {
        if (new_root) (void)vfs_vnode_put(new_root);
        return -1;
    }

    old_root = process->root_vnode;
    process->root_vnode = new_root;
    if (old_root && vfs_vnode_put(old_root) != PROS_VFS_OK) {
        /* Preserve a valid root even if releasing the old reference fails. */
        process->root_vnode = old_root;
        (void)vfs_vnode_put(new_root);
        return -1;
    }
    return 0;
}

struct pros_vfs_mount *process_root_mount(const struct pros_process *process)
{
    if (!process_is_active(process) || !process->root_vnode)
        return 0;
    return process->root_vnode->mount;
}

/*
 * Process-scoped VFS entry points. They deliberately accept no mount
 * argument: callers cannot select a different filesystem root. Requiring
 * the actor to be the current process also keeps VFS credentials bound to
 * the same kernel-owned process identity used by the VFS permission checks.
 */
int process_vfs_path_lookup(struct pros_process *process, const char *path,
                            struct pros_vfs_vnode **result)
{
    struct pros_vfs_mount *mount;

    /*
     * Match the VFS lookup ownership contract: every failed lookup leaves
     * the caller with no output reference. Clear a supplied output before
     * validating process identity so EPERM/ESTALE cannot expose stale data.
     */
    if (result)
        *result = 0;
    if (!process_is_active(process) || process_current() != process ||
        !path || !result)
        return PROS_VFS_EPERM;
    mount = process_root_mount(process);
    if (!mount || !mount->active)
        return PROS_VFS_ESTALE;
    return vfs_path_lookup(mount, path, result);
}

int process_vfs_file_open(struct pros_process *process, const char *path,
                          uint32_t flags, struct pros_vfs_file *file)
{
    struct pros_vfs_mount *mount;
    if (!process_is_active(process) || process_current() != process ||
        !path || !file)
        return PROS_VFS_EPERM;
    mount = process_root_mount(process);
    if (!mount || !mount->active)
        return PROS_VFS_ESTALE;
    return vfs_file_open(mount, path, flags, file);
}

int process_vfs_dir_open(struct pros_process *process, const char *path,
                          struct pros_vfs_dir *directory)
{
    struct pros_vfs_mount *mount;
    if (!process_is_active(process) || process_current() != process ||
        !path || !directory)
        return PROS_VFS_EPERM;
    mount = process_root_mount(process);
    if (!mount || !mount->active)
        return PROS_VFS_ESTALE;
    return vfs_dir_open(mount, path, directory);
}



/*
 * Exercise process-owned root lifetime against a real provider mount.
 * The caller performs the successful provider unmount/remount after this
 * helper proves that releasing the process reference removes the VFS pin.
 */
int process_root_lifetime_selftest(struct pros_vfs_mount *mount)
{
    struct pros_process process;

    if (!mount || !mount->active || !mount->provider || !mount->root)
        return -1;
    if (process_init(&process, UINT64_MAX - 1u, PROS_SECURITY_LIMITED) != 0)
        return -2;
    process.state = PROS_PROCESS_READY;

    if (process_set_root(&process, mount) != 0 ||
        process_root_mount(&process) != mount) {
        (void)process_release_resources(&process);
        process.state = PROS_PROCESS_DEAD;
        (void)object_release(&process.object);
        return -3;
    }

    /*
     * The root may be pinned by a process before it is scheduled, but the
     * process-scoped VFS entry points must not let another execution context
     * exercise that process's filesystem authority. During this boot-time
     * selftest the probe process is deliberately not current.
     */
    if (process_current() == &process) {
        (void)process_release_resources(&process);
        process.state = PROS_PROCESS_DEAD;
        (void)object_release(&process.object);
        return -4;
    }
    struct pros_vfs_vnode *lookup_result =
        (struct pros_vfs_vnode *)(uintptr_t)1u;
    struct pros_vfs_file unopened_file;
    struct pros_vfs_dir unopened_directory;
    if (process_vfs_path_lookup(&process, "/", &lookup_result) !=
            PROS_VFS_EPERM || lookup_result != 0 ||
        process_vfs_file_open(&process, "/etc/prosenjitos-boot-handoff.txt",
                              PROS_VFS_O_READ, &unopened_file) !=
            PROS_VFS_EPERM ||
        process_vfs_dir_open(&process, "/etc", &unopened_directory) !=
            PROS_VFS_EPERM) {
        (void)process_release_resources(&process);
        process.state = PROS_PROCESS_DEAD;
        (void)object_release(&process.object);
        return -5;
    }

    /* Provider-aware deactivation must see the owned root vnode and refuse. */
    if (vfs_mount_deactivate_provider(mount, mount->provider) !=
        PROS_VFS_EBUSY) {
        (void)process_release_resources(&process);
        process.state = PROS_PROCESS_DEAD;
        (void)object_release(&process.object);
        return -4;
    }

    if (process_release_resources(&process) != 0)
        return -5;
    if (process.root_vnode != 0)
        return -6;
    if (process_root_mount(&process) != 0)
        return -7;
    process.state = PROS_PROCESS_DEAD;
    if (object_release(&process.object) != 0)
        return -8;
    return 0;
}

void process_set_current(struct pros_process *process) {
    struct pros_process *next = process_is_active(process) ? process : 0;
    if (next == current_process) return;
    if (next) {
        if (address_space_switch(&next->address_space) != 0) return;
        current_process = next;
    } else {
        if (paging_switch_kernel() != 0) return;
        current_process = 0;
    }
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

    /*
     * A BLOCK decision prefers process termination. The parent has a live
     * child, so process_exit() must refuse; enforcement must then quarantine
     * only the parent and leave the child's lifecycle untouched.
     */
    {
        const struct pros_security_event block_event = {
            .pid = parent.pid,
            .timestamp = 1u,
            .type = PROS_SECURITY_EVENT_PROCESS_INJECTION,
            .severity = 1u
        };
        struct pros_security_monitor_state block_state;
        if (pros_security_monitor_enforce(&parent, &block_event,
                                          &block_state) !=
                PROS_SECURITY_MONITOR_QUARANTINE ||
            block_state.action != PROS_SECURITY_MONITOR_BLOCK ||
            !parent.quarantined ||
            process_state(&parent) != PROS_PROCESS_BLOCKED ||
            child.quarantined ||
            process_state(&child) != PROS_PROCESS_READY)
            return -41;
    }
    struct pros_process *lookup_pin = process_lookup_retain(child.pid);
    if (lookup_pin != &child ||
        __atomic_load_n(&child.object.refcount, __ATOMIC_ACQUIRE) != 2u) {
        if (lookup_pin)
            (void)object_release(&lookup_pin->object);
        return -32;
    }
    if (object_release(&lookup_pin->object) != 0 ||
        __atomic_load_n(&child.object.refcount, __ATOMIC_ACQUIRE) != 1u)
        return -33;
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

    /*
     * Thread creation must not publish a process-owned thread while final
     * reap has claimed the process or while security quarantine is active.
     * Both checks happen before stack allocation/registry insertion.
     */
    struct pros_thread rejected_thread = {0};
    child.reaping = 1u;
    if (thread_init(&rejected_thread, &child, 9001u, 1u) == 0 ||
        process_apply_syscall_policy(&parent, &child,
                                     PROSENJIT_SYSCALL_POLICY_ALL) == 0)
        return -36;
    child.reaping = 0u;

    /* Quarantine must prevent an ordinary state transition from escaping
     * the security-enforced BLOCKED state, and must reject new threads. */
    child.quarantined = 1u;
    child.state = PROS_PROCESS_BLOCKED;
    if (thread_init(&rejected_thread, &child, 9002u, 1u) == 0)
        return -37;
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

    /*
     * An outstanding init authorization pins the process object. Final wait
     * must not reclaim its storage until the one-shot authorization releases
     * that reference, even after the process has become a zombie.
     */
    /* Authorization pins are forbidden for blocked or quarantined targets. */
    child.quarantined = 1u;
    if (process_authorization_retain(&child) == 0) {
        (void)object_release(&child.object);
        return -8;
    }
    child.quarantined = 0u;
    child.state = PROS_PROCESS_BLOCKED;
    if (process_authorization_retain(&child) == 0) {
        (void)object_release(&child.object);
        return -8;
    }
    child.state = PROS_PROCESS_READY;

    if (process_authorization_retain(&child) != 0 ||
        __atomic_load_n(&child.object.refcount, __ATOMIC_ACQUIRE) != 2u)
        return -8;

    /*
     * A corrupt blocked-object reference must reject termination before the
     * process changes address spaces or any registered thread is mutated.
     * This synthetic dead-thread fixture intentionally has no IPC waiter
     * registration; after proving the zero-refcount rejection, detach the
     * synthetic pointer so later lifecycle tests start from valid metadata.
     * The dedicated IPC teardown regression exercises retained-pin cleanup.
     */
    struct pros_thread blocked_ref_test_thread = {0};
    struct pros_object blocked_ref_test_object;
    if (thread_init(&blocked_ref_test_thread, &child, 9003u, 1u) != 0)
        return -38;
    blocked_ref_test_thread.state = PROS_THREAD_DEAD;
    object_init(&blocked_ref_test_object, PROS_OBJECT_IPC);
    blocked_ref_test_thread.blocked_object = &blocked_ref_test_object;
    __atomic_store_n(&blocked_ref_test_object.refcount, 0u, __ATOMIC_RELEASE);
    int blocked_ref_preflight_rc =
        thread_process_termination_preflight(&child);
    __atomic_store_n(&blocked_ref_test_object.refcount, 1u, __ATOMIC_RELEASE);
    if (blocked_ref_preflight_rc == 0 ||
        blocked_ref_test_thread.process != &child ||
        blocked_ref_test_thread.state != PROS_THREAD_DEAD ||
        blocked_ref_test_thread.blocked_object != &blocked_ref_test_object ||
        !thread_process_reapable(&child))
        return -39;
    blocked_ref_test_thread.blocked_object = 0;

    /* Security quarantine metadata must be cleared when a process exits. */
    child.quarantined = 1u;
    child.quarantine_previous_state = (uint8_t)PROS_PROCESS_READY + 1u;
    child.exec_authorized = 1u;
    if (process_exit(&child, 42) != 0 ||
        process_state(&child) != PROS_PROCESS_ZOMBIE ||
        child.exec_authorized ||
        child.quarantined ||
        child.quarantine_previous_state != 0u)
        return -9;
    if (process_wait(&parent, child.pid, &exit_code) != -3)
        return -11;
    if (object_release(&child.object) != 0)
        return -12;

    /* A reap claim freezes state transitions until the owner completes or
     * abandons teardown. This prevents a zombie becoming runnable mid-reap. */
    child.reaping = 1u;
    if (process_set_state(&child, PROS_PROCESS_READY) == 0 ||
        child.state != PROS_PROCESS_ZOMBIE)
        return -34;
    child.reaping = 0u;

    /* An active CR3 must reject wait before any thread/handle/root teardown.
     * The same zombie must remain retryable after returning to kernel CR3. */
    uint64_t child_root = (uint64_t)(uintptr_t)child.address_space.root;
    if (address_space_switch(&child.address_space) != 0)
        return -35;
    int32_t active_cr3_wait_rc = process_wait(&parent, child.pid, &exit_code);
    int kernel_cr3_rc = paging_switch_kernel();
    if (active_cr3_wait_rc != -3 || kernel_cr3_rc != 0 ||
        child.state != PROS_PROCESS_ZOMBIE ||
        (uint64_t)(uintptr_t)child.address_space.root != child_root ||
        __atomic_load_n(&child.object.refcount, __ATOMIC_ACQUIRE) != 1u)
        return -35;

    /* A root vnode without provider operations must fail before thread reap. */
    static struct pros_vfs_vnode invalid_root_vnode;
    invalid_root_vnode.initialized = 1u;
    invalid_root_vnode.refcount = 1u;
    invalid_root_vnode.ops = 0;
    child.root_vnode = &invalid_root_vnode;
    int invalid_root_wait_rc = process_wait(&parent, child.pid, &exit_code);
    if (invalid_root_wait_rc != -3 || child.reaping ||
        child.root_vnode != &invalid_root_vnode ||
        blocked_ref_test_thread.process != &child ||
        !blocked_ref_test_thread.kernel_stack_base)
        return -40;
    child.root_vnode = 0;
    invalid_root_vnode.initialized = 0u;
    invalid_root_vnode.refcount = 0u;

    if (process_wait(&parent, child.pid, &exit_code) != 0 ||
        exit_code != 42 ||
        process_lookup(child.pid) != 0)
        return -13;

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
