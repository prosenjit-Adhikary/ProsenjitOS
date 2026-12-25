#include "process.h"
#include "ipc.h"
#include <stddef.h>
#include "heap.h"
#include "../../include/abi/syscall.h"
#include "../../include/abi/process.h"
#include "usercopy.h"
#include "paging.h"
#include "thread.h"
#include "security_monitor.h"
#include "security_exec.h"
#include "elf_loader.h"
#include "vfs.h"
#include "linux_vfs_fd.h"

static uint64_t process_irq_depth;

static uint64_t process_irq_save(void) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    if (process_irq_depth != UINT64_MAX)
        ++process_irq_depth;
    return flags;
}

static void process_irq_restore(uint64_t flags) {
    if (process_irq_depth != 0u)
        --process_irq_depth;
    __asm__ volatile ("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
}

/*
 * Provider callbacks may temporarily enable interrupts only when no
 * process-registry/lifecycle IRQ critical section is active on this CPU.
 * This check preserves the caller's IF state and is intentionally UP-only.
 */
int process_vfs_callback_context_safe(void) {
    uint64_t flags;
    int safe;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    safe = process_irq_depth == 0u;
    __asm__ volatile ("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
    return safe;
}


extern int paging_switch_kernel(void);

static struct pros_process *current_process;
static int process_is_live(const struct pros_process *process);
static int process_is_active(const struct pros_process *process);
static int process_release_resources(struct pros_process *process);
static int process_has_children(const struct pros_process *process);
static struct pros_process *process_list;
static uint64_t next_pid = 1;

static enum pros_process_spawn_test_failpoint process_spawn_failpoint;
static uint8_t process_test_fail_register;

/*
 * Bounded kernel-owned descriptor pairs. The pool is UP-only and is released
 * only after successful rollback or final process unregister.
 */
#define PROS_PROCESS_OWNED_SLOT_COUNT 16u
static struct pros_process process_owned_slots[PROS_PROCESS_OWNED_SLOT_COUNT];
static struct pros_thread process_owned_threads[PROS_PROCESS_OWNED_SLOT_COUNT];
static uint8_t process_owned_slot_used[PROS_PROCESS_OWNED_SLOT_COUNT];
static uint64_t process_next_owned_tid = 0x8000000000000000ULL;

#define PROS_PROCESS_EXEC_STAGE_SLOT_COUNT 2u
#define PROCESS_EXEC_STAGE_FREE 0u
#define PROCESS_EXEC_STAGE_ACTIVE 1u
#define PROCESS_EXEC_STAGE_PENDING_CLOSE 2u
#define PROCESS_EXEC_STAGE_RETRYING 3u
#define PROCESS_EXEC_STAGE_PENDING_RELEASE 4u

struct process_exec_stage_slot {
    struct pros_vfs_file file;
    struct pros_vfs_mount *mount;
    uint8_t *image;
    uint64_t token;
    uint64_t owner_pid;
    uint8_t state;
};

static struct process_exec_stage_slot
    process_exec_stage_slots[PROS_PROCESS_EXEC_STAGE_SLOT_COUNT];
static uint64_t process_exec_next_cleanup_token = 1u;

static int process_owned_slot_index(const struct pros_process *process)
{
    if (!process)
        return -1;
    for (uint32_t i = 0u; i < PROS_PROCESS_OWNED_SLOT_COUNT; ++i)
        if (&process_owned_slots[i] == process)
            return (int)i;
    return -1;
}

static void process_owned_slot_release(const struct pros_process *process)
{
    int index = process_owned_slot_index(process);
    if (index >= 0)
        process_owned_slot_used[(uint32_t)index] = 0u;
}

/*
 * Called only after the file has been closed. On mount-release failure the
 * slot retains its mount pointer/token so the caller can retry cleanup.
 */
static int process_exec_stage_release(uint32_t index)
{
    struct process_exec_stage_slot *slot;
    uint64_t irq_flags;
    int rc;
    if (index >= PROS_PROCESS_EXEC_STAGE_SLOT_COUNT)
        return PROS_VFS_EINVAL;
    slot = &process_exec_stage_slots[index];
    if (slot->file.open)
        return PROS_VFS_EBUSY;
    if (slot->image) {
        kfree(slot->image);
        slot->image = 0;
    }
    if (slot->mount) {
        rc = vfs_mount_release(slot->mount);
        if (rc != PROS_VFS_OK)
            return rc;
        slot->mount = 0;
    }
    irq_flags = process_irq_save();
    slot->file = (struct pros_vfs_file){0};
    slot->token = 0u;
    slot->owner_pid = 0u;
    slot->state = PROCESS_EXEC_STAGE_FREE;
    process_irq_restore(irq_flags);
    return PROS_VFS_OK;
}

static int process_exec_stage_close(struct process_exec_stage_slot *slot)
{
    if (!slot)
        return PROS_VFS_EINVAL;
    if (!slot->file.open)
        return PROS_VFS_OK;
    return vfs_file_close(&slot->file);
}

static int process_exec_stage_fail(uint32_t index, int primary_rc,
                                   uint64_t *cleanup_token_out)
{
    struct process_exec_stage_slot *slot;
    uint64_t irq_flags;
    int close_rc, release_rc;
    if (cleanup_token_out)
        *cleanup_token_out = 0u;
    if (index >= PROS_PROCESS_EXEC_STAGE_SLOT_COUNT)
        return primary_rc;
    slot = &process_exec_stage_slots[index];
    close_rc = process_exec_stage_close(slot);
    if (close_rc != PROS_VFS_OK) {
        if (slot->image) {
            kfree(slot->image);
            slot->image = 0;
        }
        irq_flags = process_irq_save();
        slot->state = PROCESS_EXEC_STAGE_PENDING_CLOSE;
        if (cleanup_token_out)
            *cleanup_token_out = slot->token;
        process_irq_restore(irq_flags);
        return close_rc;
    }
    release_rc = process_exec_stage_release(index);
    if (release_rc != PROS_VFS_OK) {
        irq_flags = process_irq_save();
        slot->state = PROCESS_EXEC_STAGE_PENDING_RELEASE;
        if (cleanup_token_out)
            *cleanup_token_out = slot->token;
        process_irq_restore(irq_flags);
        return release_rc;
    }
    return primary_rc;
}

void process_register_test_fail_once(void) {
    process_test_fail_register = 1u;
}

void process_spawn_test_fail_once(
    enum pros_process_spawn_test_failpoint failpoint) {
    process_spawn_failpoint = failpoint;
}

static int process_spawn_test_should_fail(
    enum pros_process_spawn_test_failpoint failpoint) {
    if (process_spawn_failpoint != failpoint)
        return 0;
    process_spawn_failpoint = PROS_PROCESS_SPAWN_FAIL_NONE;
    return 1;
}

int process_manager_init(void) {
    for (uint32_t i = 0u; i < PROS_PROCESS_EXEC_STAGE_SLOT_COUNT; ++i)
        if (process_exec_stage_slots[i].state != PROCESS_EXEC_STAGE_FREE ||
            process_exec_stage_slots[i].owner_pid != 0u)
            return -1;
    for (uint32_t i = 0u; i < PROS_PROCESS_OWNED_SLOT_COUNT; ++i)
        if (process_owned_slot_used[i])
            return -1;

    process_list = 0;
    current_process = 0;
    next_pid = 1u;
    process_next_owned_tid = 0x8000000000000000ULL;
    process_exec_next_cleanup_token = 1u;
    for (uint32_t i = 0u; i < PROS_PROCESS_EXEC_STAGE_SLOT_COUNT; ++i) {
        process_exec_stage_slots[i].file = (struct pros_vfs_file){0};
        process_exec_stage_slots[i].mount = 0;
        process_exec_stage_slots[i].image = 0;
        process_exec_stage_slots[i].token = 0u;
        process_exec_stage_slots[i].owner_pid = 0u;
        process_exec_stage_slots[i].state = PROCESS_EXEC_STAGE_FREE;
    }
    return 0;
}

struct pros_process *process_lookup(uint64_t pid) {
    for (struct pros_process *p = process_list; p; p = p->next)
        if (p->pid == pid && p->state != PROS_PROCESS_DEAD)
            return p;
    return 0;
}

static int process_registry_has_pid(uint64_t pid) {
    if (pid == 0u) return 0;
    for (const struct pros_process *entry = process_list; entry;
         entry = entry->next)
        if (entry->pid == pid) return 1;
    return 0;
}

static int process_handle_table_empty(const struct pros_process *process) {
    if (!process || handle_table_can_close_all(&process->handles) != 0)
        return 0;
    for (uint32_t i = 0; i < PROSENJIT_HANDLE_MAX; ++i) {
        const struct pros_handle_entry *entry = &process->handles.entries[i];
        if (entry->object || entry->rights != 0u)
            return 0;
    }
    return 1;
}

int process_register(struct pros_process *process) {
    uint64_t irq_flags = process_irq_save();
    if (process_test_fail_register) {
        process_test_fail_register = 0u;
        process_irq_restore(irq_flags);
        return -1;
    }
    if (!process_is_live(process) || process->pid == 0 ||
        process_registry_has_pid(process->pid)) {
        process_irq_restore(irq_flags);
        return -1;
    }
    process->next = process_list;
    process_list = process;
    if (process->pid >= next_pid) {
        if (process->pid == UINT64_MAX)
            next_pid = UINT64_MAX;
        else
            next_pid = process->pid + 1;
    }
    process_irq_restore(irq_flags);
    return 0;
}

int process_unregister(struct pros_process *process) {
    uint64_t irq_flags = process_irq_save();
    if (!process) {
        process_irq_restore(irq_flags);
        return -1;
    }

    struct pros_process **link = &process_list;
    while (*link && *link != process) link = &(*link)->next;
    if (!*link || process->teardown_busy ||
        process->state != PROS_PROCESS_DEAD ||
        process->object.type != PROS_OBJECT_PROCESS ||
        (process->object.flags & ~PROS_OBJECT_FLAGS_ALL) != 0u || process->object.refcount != 1u ||
        process->address_space.root != 0 ||
        process->address_space.owned_pages != 0 ||
        !process_handle_table_empty(process) ||
        (process->windows_handles &&
         pros_win_handle_table_empty(process->windows_handles) != 0) ||
        (process->linux_fds &&
         pros_linux_fd_table_empty(process->linux_fds) != 0) ||
        process->root_mount != 0 ||
        process_has_children(process) ||
        thread_process_has_live(process) || thread_process_is_current(process)) {
        process_irq_restore(irq_flags);
        return -1;
    }

    /* All externally owned resources must already be gone before unlink. */
    if (thread_reap_process(process) != 0) {
        process_irq_restore(irq_flags);
        return -1;
    }

    *link = process->next;
    process->next = 0;
    if (current_process == process) {
        if (paging_switch_kernel() != 0) {
            /* The root is already empty; keep registry ownership if switch fails. */
            process->next = *link;
            *link = process;
            process_irq_restore(irq_flags);
            return -1;
        }
        current_process = 0;
    }

    /*
     * Security telemetry is lifetime-scoped. At final reap, discard
     * the PID's monitor state before the process object disappears,
     * so no historical score/action can leak into a later lifetime.
     */
    (void)pros_security_monitor_clear(process->pid);

    /* Empty guest namespaces may be reclaimed here even when a caller
     * performed the address-space teardown directly before unregister. */
    if (process->windows_handles) {
        kfree(process->windows_handles);
        process->windows_handles = 0;
    }
    if (process->linux_fds) {
        kfree(process->linux_fds);
        process->linux_fds = 0;
    }

    /* Owner release refuses to invalidate process storage with live handles. */
    int rc = object_release_owner(&process->object);
    if (rc == 0)
        process_owned_slot_release(process);
    process_irq_restore(irq_flags);
    return rc == 0 ? 0 : -1;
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
    /*
     * A DEAD child remains a live registry object until final unregister.
     * Its parent pointer must not outlive the parent storage, even if the
     * child's PID is already hidden from ordinary process_lookup().
     */
    for (struct pros_process *child = process_list; child; child = child->next)
        if (child->parent == process)
            return 1;
    return 0;
}

static int process_release_resources(struct pros_process *process) {
    if (!process || handle_table_close_all(&process->handles) != 0)
        return -1;
    /*
     * Typed VFS final-close callbacks require an interruptible context.
     * Never let this general cleanup helper enter them from a process
     * registry/lifecycle IRQ critical section.
     */
    if (process->linux_fds &&
        pros_linux_fd_table_empty(process->linux_fds) != 0 &&
        !process_vfs_callback_context_safe())
        return -1;
    if (process->windows_handles &&
        pros_win_handle_table_close_all(process->windows_handles) != 0)
        return -1;
    if (process->linux_fds &&
        pros_linux_fd_table_close_all(process->linux_fds) != 0)
        return -1;
    /* Drop namespace ownership before page-table teardown; a failed later
     * address-space destroy can be retried without double-releasing the mount. */
    if (process->root_mount) {
        if (vfs_mount_release(process->root_mount) != PROS_VFS_OK)
            return -2;
        process->root_mount = 0;
    }
    /*
     * Keep empty namespace tables allocated until address-space destruction
     * succeeds. If page-table teardown fails, a later wait must still have a
     * valid zombie/table owner from which to resume cleanup.
     */
    int rc = address_space_destroy(&process->address_space);
    if (rc != 0)
        return rc;
    if (process->windows_handles) {
        kfree(process->windows_handles);
        process->windows_handles = 0;
    }
    if (process->linux_fds) {
        kfree(process->linux_fds);
        process->linux_fds = 0;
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
    process->root_mount = 0;
    process->windows_handles = 0;
    process->linux_fds = 0;
    process->state = PROS_PROCESS_NEW;
    process->exit_code = 0;
    process->quarantined = 0;
    process->quarantine_previous_state = 0;
    process->teardown_busy = 0u;
    process->termination_reserved = 0u;
    for (uint32_t i = 0u; i < sizeof(process->lifecycle_reserved); ++i)
        process->lifecycle_reserved[i] = 0u;
    process->user_entry = 0;
    process->user_stack_top = 0;
    process->parent = 0;
    process->next = 0;
    process->capability_policy = (security_level == PROS_SECURITY_SUPER)
        ? PROSENJIT_CAP_RIGHTS_ALL
        : (PROSENJIT_CAP_RIGHTS_ALL & ~PROSENJIT_CAP_ADMIN);
    process->syscall_policy = PROSENJIT_SYSCALL_POLICY_ALL;
    handle_table_init(&process->handles);
    process->windows_handles = (struct pros_win_handle_table *)
        kmalloc(sizeof(*process->windows_handles));
    if (!process->windows_handles) {
        (void)address_space_destroy(&process->address_space);
        (void)object_release_owner(&process->object);
        process->state = PROS_PROCESS_DEAD;
        return -1;
    }
    process->linux_fds = (struct pros_linux_fd_table *)
        kmalloc(sizeof(*process->linux_fds));
    if (!process->linux_fds) {
        kfree(process->windows_handles);
        process->windows_handles = 0;
        (void)address_space_destroy(&process->address_space);
        (void)object_release_owner(&process->object);
        process->state = PROS_PROCESS_DEAD;
        return -1;
    }
    pros_win_handle_table_init(process->windows_handles);
    pros_linux_fd_table_init(process->linux_fds);
    return 0;
}

int process_create(struct pros_process *parent,
                   struct pros_process *child,
                   uint64_t pid,
                   uint32_t security_level) {
    if (!child || pid == 0) return -1;
    if (parent && !process_is_active(parent)) return -1;
    if (process_registry_has_pid(pid)) return -1;
    if (process_init(child, pid, security_level) != 0) return -1;
    if (parent && parent->root_mount &&
        process_set_root_mount(child, parent->root_mount) != 0) {
        int abort_rc = process_spawn_abort(child, 0);
        return abort_rc == 0 ? -1 : -2;
    }
    /*
     * The lightweight process_create() path follows the same inheritance
     * contract as ELF spawn. Do this before registry publication so a partial
     * namespace copy is always reclaimed by the existing abort transaction.
     */
    if (parent && process_inherit_guest_namespaces(parent, child) != 0) {
        int abort_rc = process_spawn_abort(child, 0);
        return abort_rc == 0 ? -3 : -2;
    }

    child->parent_pid = parent ? parent->pid : 0;
    child->parent = parent;
    child->state = PROS_PROCESS_READY;
    if (process_register(child) != 0) {
        int abort_rc = process_spawn_abort(child, 0);
        return abort_rc == 0 ? -1 : -2;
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

int process_inherit_guest_namespaces(struct pros_process *parent,
                                     struct pros_process *child) {
    uint64_t irq_flags = process_irq_save();
    int rc = -1;
    if (!process_is_active(parent) || !process_is_live(child) ||
        !parent->windows_handles || !parent->linux_fds ||
        !child->windows_handles || !child->linux_fds ||
        parent == child || child->state == PROS_PROCESS_ZOMBIE ||
        child->state == PROS_PROCESS_DEAD)
        goto out;
    if (pros_win_handle_table_inherit(parent->windows_handles,
                                      child->windows_handles) != 0)
        goto out;
    if (pros_linux_fd_table_inherit(parent->linux_fds,
                                    child->linux_fds) != 0) {
        (void)pros_win_handle_table_close_all(child->windows_handles);
        goto out;
    }
    rc = 0;
out:
    process_irq_restore(irq_flags);
    return rc;
}

static int process_pointer_registered(const struct pros_process *process);

uint64_t process_duplicate_guest_handle(
    struct pros_process *caller, uint64_t target_process_handle,
    uint64_t source_handle, uint32_t desired_access,
    uint8_t inheritable, uint8_t close_source) {
    uint64_t irq_flags = process_irq_save();
    uint64_t result = PROS_WIN_HANDLE_INVALID;
    struct pros_object *target_object = 0;
    uint64_t target_native_rights = 0u;

    if (!process_is_active(caller) || !process_pointer_registered(caller) ||
        !caller->windows_handles ||
        desired_access == 0u || (desired_access & ~PROS_WIN_ACCESS_ALL) != 0u ||
        inheritable > 1u || close_source > 1u)
        goto out;

    /*
     * The target must be named by a live process object HANDLE carrying the
     * dedicated DUP_HANDLE access right. A PID or raw process pointer supplied
     * by the guest is never accepted as authority.
     */
    if (pros_win_handle_acquire(caller->windows_handles,
            target_process_handle, PROS_WIN_ACCESS_DUP_HANDLE,
            PROS_OBJECT_PROCESS, &target_object,
            &target_native_rights) != 0)
        goto out;

    struct pros_process *target = (struct pros_process *)target_object;
    if ((target_native_rights & PROSENJIT_CAP_TRANSFER) != 0u &&
        process_pointer_registered(target) && process_is_active(target) &&
        target != caller &&
        target->windows_handles) {
        result = pros_win_handle_transfer(
            caller->windows_handles, target->windows_handles,
            source_handle, desired_access, inheritable, close_source);
    }

    if (object_release(target_object) != 0)
        result = PROS_WIN_HANDLE_INVALID;
out:
    process_irq_restore(irq_flags);
    return result;
}

/* Caller holds process IRQ exclusion when using this registry membership test. */
static int process_pointer_registered(const struct pros_process *process) {
    for (struct pros_process *it = process_list; it; it = it->next)
        if (it == process)
            return 1;
    return 0;
}

/*
 * General native ELF spawn transaction:
 *   NEW process -> load ELF/argv/envp -> prepare stable CPL3 thread frame
 *   -> enqueue thread -> publish process registry entry.
 *
 * The final publication is protected by the current UP interrupt exclusion.
 * This is not an SMP lock; the API must be upgraded before SMP is enabled.
 */
static int process_spawn_internal(
                  struct pros_process *parent,
                  struct pros_process *child,
                  struct pros_thread *thread,
                  uint64_t pid, uint64_t tid, uint32_t security_level,
                  const uint8_t *image, uint64_t image_size,
                  const struct pros_file_admission_record *admission,
                  const char *const *argv, uint32_t argc,
                  const char *const *envp, uint32_t envc,
                  uint64_t control_to_child_handle,
                  uint64_t control_from_child_handle) {
    if (!child || !thread || !image || image_size == 0u ||
        ((control_to_child_handle != 0u ||
          control_from_child_handle != 0u) && !parent) ||
        ((control_to_child_handle == 0u) !=
         (control_from_child_handle == 0u)) ||
        (control_to_child_handle != 0u &&
         control_to_child_handle == control_from_child_handle) ||
        image_size > 0x02000000ULL || !admission ||
        pid == 0u || tid == 0u)
        return -1;

    /*
     * Bind the caller's VFS/security admission result to these exact bytes.
     * The record is kernel-produced; recomputing the digest prevents a
     * previously admitted image record from being reused for different data.
     */
    uint8_t image_digest[PROS_FILE_SHA256_BYTES];
    uint8_t digest_difference = 0u;
    pros_sha256(image, image_size, image_digest);
    for (uint32_t i = 0u; i < PROS_FILE_SHA256_BYTES; ++i)
        digest_difference |= (uint8_t)(image_digest[i] ^ admission->sha256[i]);
    if (digest_difference != 0u)
        return -24;

    uint64_t irq_flags = process_irq_save();
    if (process_pointer_registered(child) || process_lookup(pid) != 0) {
        process_irq_restore(irq_flags);
        return -2;
    }
    if (parent && !process_pointer_registered(parent)) {
        process_irq_restore(irq_flags);
        return -20;
    }
    if (parent && !process_is_active(parent)) {
        process_irq_restore(irq_flags);
        return -21;
    }
    if (parent && security_level > parent->security_level) {
        process_irq_restore(irq_flags);
        return -22;
    }
    if (parent && !(parent->capability_policy & PROSENJIT_CAP_EXECUTE)) {
        process_irq_restore(irq_flags);
        return -23;
    }

    if (process_init(child, pid, security_level) != 0) {
        process_irq_restore(irq_flags);
        return -3;
    }
    int failure_code = -7;
    child->parent = parent;
    if (parent && parent->root_mount &&
        process_set_root_mount(child, parent->root_mount) != 0) {
        int abort_rc = process_spawn_abort(child, thread);
        process_irq_restore(irq_flags);
        return abort_rc == 0 ? -24 : -4000 + abort_rc;
    }
    if (process_spawn_test_should_fail(PROS_PROCESS_SPAWN_FAIL_AFTER_INIT)) {
        failure_code = -5001;
        goto rollback_process;
    }
    child->parent_pid = parent ? parent->pid : 0u;
    if (!child->fs_identity_valid) {
        int abort_rc = process_spawn_abort(child, thread);
        process_irq_restore(irq_flags);
        return abort_rc == 0 ? -4 : -4000 + abort_rc;
    }
    /* A child starts with no inherited handles and cannot exceed its parent
     * capability or syscall policy, even when a kernel caller requests it. */
    if (parent) {
        child->capability_policy &= parent->capability_policy;
        child->syscall_policy &= parent->syscall_policy;
    }

    /*
     * Executable admission is mandatory for every native spawn. The caller
     * obtains this record from the VFS admission broker (or another explicit
     * kernel trust source); this boundary verifies the bytes and enforces
     * ALLOW/BLOCK/QUARANTINE before ELF mapping begins.
     */
    if (pros_security_exec_admit(child, admission, 0u, 0) !=
        PROS_SECURITY_EXEC_ALLOW) {
        int abort_rc = process_spawn_abort(child, thread);
        process_irq_restore(irq_flags);
        return abort_rc == 0 ? -8 : -4000 + abort_rc;
    }

    /*
     * Native process creation inherits guest namespaces as part of the same
     * unpublished spawn transaction. Windows copies only inheritable HANDLEs;
     * Linux copies all open descriptors while preserving shared open-file
     * description identity. Any partial failure is rolled back by
     * process_spawn_abort() before the child can be scheduled or published.
     */
    if (parent && process_inherit_guest_namespaces(parent, child) != 0) {
        failure_code = -5008;
        goto rollback_process;
    }

    uint64_t initial_user_argument = 0u;
    uint64_t initial_user_argument1 = 0u;
    if (control_to_child_handle != 0u) {
        const uint64_t parent_rights =
            PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE;
        struct pros_object *to_child_object = 0;
        struct pros_object *from_child_object = 0;
        if (process_acquire_handle(parent, control_to_child_handle,
                parent_rights, PROS_OBJECT_IPC, &to_child_object) != 0) {
            failure_code = -5009;
            goto rollback_process;
        }
        if (process_acquire_handle(parent, control_from_child_handle,
                parent_rights, PROS_OBJECT_IPC, &from_child_object) != 0) {
            (void)object_release(to_child_object);
            failure_code = -5009;
            goto rollback_process;
        }
        if (to_child_object == from_child_object) {
            (void)object_release(from_child_object);
            (void)object_release(to_child_object);
            failure_code = -5009;
            goto rollback_process;
        }
        /*
         * Pin both distinct objects while copying. The child receives from
         * the parent->child queue and sends on the independent child->parent
         * queue, so neither endpoint can consume its own outgoing STOP.
         */
        initial_user_argument = handle_transfer_copy(
            &parent->handles, &child->handles,
            control_to_child_handle, PROSENJIT_CAP_READ);
        if (initial_user_argument == PROSENJIT_HANDLE_INVALID) {
            (void)object_release(from_child_object);
            (void)object_release(to_child_object);
            failure_code = -5010;
            goto rollback_process;
        }
        initial_user_argument1 = handle_transfer_copy(
            &parent->handles, &child->handles,
            control_from_child_handle, PROSENJIT_CAP_WRITE);
        (void)object_release(from_child_object);
        (void)object_release(to_child_object);
        if (initial_user_argument1 == PROSENJIT_HANDLE_INVALID) {
            failure_code = -5011;
            goto rollback_process;
        }
    }

    if (process_spawn_test_should_fail(PROS_PROCESS_SPAWN_FAIL_AFTER_ADMISSION)) {
        failure_code = -5002;
        goto rollback_process;
    }

    struct pros_elf_load_result loaded;
    int loader_rc = pros_elf_load_with_args(child, image, image_size,
                                             argv, argc, envp, envc,
                                             &loaded);
    if (loader_rc != PROS_ELF_OK) {
        failure_code = -1000 + loader_rc;
        goto rollback_process;
    }
    if (process_spawn_test_should_fail(PROS_PROCESS_SPAWN_FAIL_AFTER_ELF_LOAD)) {
        failure_code = -5003;
        goto rollback_process;
    }

    child->user_entry = loaded.entry;
    child->user_stack_top = loaded.stack_top;

    if (thread_init(thread, child, tid, loaded.entry) != 0) {
        failure_code = -2001;
        goto rollback_process;
    }
    if (process_spawn_test_should_fail(
            PROS_PROCESS_SPAWN_FAIL_AFTER_THREAD_INIT)) {
        failure_code = -5004;
        goto rollback_process;
    }
    if (thread_build_initial_user_frame(thread, loaded.entry,
                                        loaded.stack_top,
                                        initial_user_argument) != 0) {
        failure_code = -2002;
        goto rollback_process;
    }
    thread->user_interrupt_frame_storage.rsi = initial_user_argument1;
    if (process_spawn_test_should_fail(
            PROS_PROCESS_SPAWN_FAIL_AFTER_USER_FRAME)) {
        failure_code = -5005;
        goto rollback_process;
    }

    /*
     * READY is an internal prepared state here. Interrupts remain disabled,
     * so neither lookup nor scheduling can observe the child until both
     * queue admission and process registration have succeeded.
     */
    child->state = PROS_PROCESS_READY;
    if (process_spawn_test_should_fail(
            PROS_PROCESS_SPAWN_FAIL_BEFORE_ENQUEUE)) {
        failure_code = -3003;
        goto rollback_process;
    }
    if (thread_enqueue(thread) != 0) {
        failure_code = -3001;
        goto rollback_thread;
    }

    if (process_spawn_test_should_fail(
            PROS_PROCESS_SPAWN_FAIL_AFTER_ENQUEUE)) {
        failure_code = -5007;
        goto rollback_thread;
    }

    if (process_register(child) != 0) {
        failure_code = -3002;
        goto rollback_thread;
    }

    (void)pros_security_monitor_clear(child->pid);
    process_irq_restore(irq_flags);
    return 0;

rollback_thread:
rollback_process:
    {
        int abort_rc = process_spawn_abort(child, thread);
        process_irq_restore(irq_flags);
        return abort_rc == 0 ? failure_code : -4000 + abort_rc;
    }
}

int process_spawn(struct pros_process *parent,
                  struct pros_process *child,
                  struct pros_thread *thread,
                  uint64_t pid, uint64_t tid, uint32_t security_level,
                  const uint8_t *image, uint64_t image_size,
                  const struct pros_file_admission_record *admission,
                  const char *const *argv, uint32_t argc,
                  const char *const *envp, uint32_t envc)
{
    return process_spawn_internal(parent, child, thread, pid, tid,
        security_level, image, image_size, admission, argv, argc,
        envp, envc, 0u, 0u);
}

int process_spawn_with_control_channel(
    struct pros_process *parent, struct pros_process *child,
    struct pros_thread *thread, uint64_t pid, uint64_t tid,
    uint32_t security_level, const uint8_t *image, uint64_t image_size,
    const struct pros_file_admission_record *admission,
    const char *const *argv, uint32_t argc,
    const char *const *envp, uint32_t envc,
    uint64_t control_to_child_handle,
    uint64_t control_from_child_handle)
{
    if (control_to_child_handle == 0u || control_from_child_handle == 0u ||
        control_to_child_handle == control_from_child_handle)
        return -1;
    return process_spawn_internal(parent, child, thread, pid, tid,
        security_level, image, image_size, admission, argv, argc,
        envp, envc, control_to_child_handle, control_from_child_handle);
}

int process_spawn_abort(struct pros_process *child,
                        struct pros_thread *thread) {
    if (!child)
        return -1;
    (void)thread; /* Registry membership, not this hint, owns rollback. */
    uint64_t irq_flags = process_irq_save();
    if (process_pointer_registered(child)) {
        process_irq_restore(irq_flags);
        return -2;
    }
    /*
     * The process object must have exactly its creator reference before any
     * destructive cleanup. Otherwise teardown could destroy the address space
     * and handles, then discover an outstanding external reference too late.
     */
    if (child->object.type != PROS_OBJECT_PROCESS ||
        child->object.refcount != 1u) {
        if (child->object.type == PROS_OBJECT_PROCESS &&
            child->object.refcount != 0u) {
            child->quarantined = 1u;
            child->quarantine_previous_state =
                (uint8_t)(child->state + 1u);
            child->state = PROS_PROCESS_BLOCKED;
        }
        process_irq_restore(irq_flags);
        return -5;
    }

    /*
     * Abort is retryable: if a preflight rejects, quarantine the unpublished
     * process so a queued thread cannot execute. A later call may retry after
     * the integrity problem has been repaired.
     */
    /* The supplied thread pointer is only a hint; the registry below is
     * authoritative. Never touch or reject an unrelated caller-owned thread. */

    /*
     * Never trust the caller's thread pointer as the complete ownership set.
     * The registry is authoritative: terminate every live child thread, then
     * preflight/reap every matching record even when the supplied pointer is
     * NULL or the caller passed a thread that was already detached.
     */
    if ((thread_process_has_live(child) &&
         thread_terminate_process(child) != 0) ||
        !thread_process_reapable(child) ||
        thread_reap_process(child) != 0) {
        child->quarantined = 1u;
        child->quarantine_previous_state =
            (uint8_t)(child->state + 1u);
        child->state = PROS_PROCESS_BLOCKED;
        process_irq_restore(irq_flags);
        return -3;
    }

    if ((child->address_space.root || child->root_mount) &&
        process_release_resources(child) != 0) {
        child->quarantined = 1u;
        child->quarantine_previous_state =
            (uint8_t)(child->state + 1u);
        child->state = PROS_PROCESS_BLOCKED;
        process_irq_restore(irq_flags);
        return -4;
    }

    child->quarantined = 0u;
    child->quarantine_previous_state = 0u;
    child->parent = 0;
    child->parent_pid = 0u;
    child->next = 0;
    child->user_entry = 0u;
    child->user_stack_top = 0u;
    child->state = PROS_PROCESS_DEAD;
    if (object_release_owner(&child->object) != 0) {
        /* Keep the descriptor quarantined if the final reference cannot drop. */
        child->quarantined = 1u;
        child->quarantine_previous_state =
            (uint8_t)(child->state + 1u);
        child->state = PROS_PROCESS_BLOCKED;
        process_irq_restore(irq_flags);
        return -5;
    }
    process_owned_slot_release(child);
    process_irq_restore(irq_flags);
    return 0;
}



/* Replace a process namespace binding without losing the old mount on failure. */
int process_set_root_mount(struct pros_process *process,
                           struct pros_vfs_mount *mount) {
    uint64_t irq_flags = process_irq_save();
    if (!process_is_active(process) || process->quarantined) {
        process_irq_restore(irq_flags);
        return -1;
    }
    if (process->root_mount == mount) {
        process_irq_restore(irq_flags);
        return 0;
    }
    if (mount && vfs_mount_retain(mount) != PROS_VFS_OK) {
        process_irq_restore(irq_flags);
        return -2;
    }
    struct pros_vfs_mount *previous = process->root_mount;
    if (previous && vfs_mount_release(previous) != PROS_VFS_OK) {
        /* The just-acquired reference is still ours; release it on rollback. */
        if (mount && vfs_mount_release(mount) != PROS_VFS_OK) {
            process->quarantined = 1u;
            process->quarantine_previous_state = (uint8_t)(process->state + 1u);
            process->state = PROS_PROCESS_BLOCKED;
        }
        process_irq_restore(irq_flags);
        return -3;
    }
    process->root_mount = mount;
    process_irq_restore(irq_flags);
    return 0;
}

/*
 * Reserve stable kernel-owned process/thread descriptors and delegate all
 * admission, ELF mapping, frame construction and publication to process_spawn.
 */
static int process_spawn_owned_internal(
                        struct pros_process *parent, uint32_t security_level,
                        const uint8_t *image, uint64_t image_size,
                        const struct pros_file_admission_record *admission,
                        const char *const *argv, uint32_t argc,
                        const char *const *envp, uint32_t envc,
                        uint64_t control_to_child_handle,
                        uint64_t control_from_child_handle,
                        uint64_t *pid_out)
{
    uint64_t irq_flags;
    uint32_t slot = PROS_PROCESS_OWNED_SLOT_COUNT;
    uint64_t pid, tid;
    struct pros_process *child;
    struct pros_thread *thread;
    int rc;

    if (pid_out)
        *pid_out = 0u;
    if (!pid_out || !image || image_size == 0u || !admission)
        return PROS_VFS_EINVAL;

    irq_flags = process_irq_save();
    for (uint32_t i = 0u; i < PROS_PROCESS_OWNED_SLOT_COUNT; ++i) {
        if (!process_owned_slot_used[i]) {
            slot = i;
            break;
        }
    }
    if (slot == PROS_PROCESS_OWNED_SLOT_COUNT ||
        next_pid == 0u || next_pid == UINT64_MAX ||
        process_next_owned_tid == 0u ||
        process_next_owned_tid == UINT64_MAX) {
        process_irq_restore(irq_flags);
        return PROS_VFS_EBUSY;
    }

    pid = next_pid++;
    tid = process_next_owned_tid++;
    child = &process_owned_slots[slot];
    thread = &process_owned_threads[slot];
    process_owned_slot_used[slot] = 1u;
    *pid_out = pid;
    process_irq_restore(irq_flags);

    rc = control_to_child_handle != 0u
        ? process_spawn_with_control_channel(parent, child, thread, pid, tid,
              security_level, image, image_size, admission, argv, argc,
              envp, envc, control_to_child_handle, control_from_child_handle)
        : process_spawn(parent, child, thread, pid, tid, security_level,
              image, image_size, admission, argv, argc, envp, envc);
    if (rc != 0) {
        irq_flags = process_irq_save();
        /*
         * Successful rollback releases the slot in process_spawn_abort.
         * Early validation failures occur before process_init; release only
         * those reservations that do not contain a live/quarantined object.
         */
        if (child->object.type != PROS_OBJECT_PROCESS ||
            child->object.refcount == 0u)
            process_owned_slot_release(child);
        process_irq_restore(irq_flags);
        return rc;
    }
    return PROS_VFS_OK;
}

int process_spawn_owned(struct pros_process *parent, uint32_t security_level,
                        const uint8_t *image, uint64_t image_size,
                        const struct pros_file_admission_record *admission,
                        const char *const *argv, uint32_t argc,
                        const char *const *envp, uint32_t envc,
                        uint64_t *pid_out)
{
    return process_spawn_owned_internal(parent, security_level, image,
        image_size, admission, argv, argc, envp, envc, 0u, 0u, pid_out);
}

int process_spawn_owned_with_control_channel(
                        struct pros_process *parent, uint32_t security_level,
                        const uint8_t *image, uint64_t image_size,
                        const struct pros_file_admission_record *admission,
                        const char *const *argv, uint32_t argc,
                        const char *const *envp, uint32_t envc,
                        uint64_t control_to_child_handle,
                        uint64_t control_from_child_handle,
                        uint64_t *pid_out)
{
    if (control_to_child_handle == 0u || control_from_child_handle == 0u ||
        control_to_child_handle == control_from_child_handle)
        return PROS_VFS_EINVAL;
    return process_spawn_owned_internal(parent, security_level, image,
        image_size, admission, argv, argc, envp, envc,
        control_to_child_handle, control_from_child_handle, pid_out);
}

int process_spawn_owned_retry_abort(uint64_t pid)
{
    if (pid == 0u)
        return PROS_VFS_EINVAL;
    uint64_t irq_flags = process_irq_save();
    for (uint32_t i = 0u; i < PROS_PROCESS_OWNED_SLOT_COUNT; ++i) {
        struct pros_process *child = &process_owned_slots[i];
        if (process_owned_slot_used[i] && child->pid == pid &&
            child->object.type == PROS_OBJECT_PROCESS &&
            child->object.refcount != 0u) {
            int rc = process_spawn_abort(child, &process_owned_threads[i]);
            process_irq_restore(irq_flags);
            return rc;
        }
    }
    process_irq_restore(irq_flags);
    return PROS_VFS_ENOENT;
}

uint32_t process_owned_slots_in_use(void)
{
    uint64_t irq_flags = process_irq_save();
    uint32_t count = 0u;
    for (uint32_t i = 0u; i < PROS_PROCESS_OWNED_SLOT_COUNT; ++i)
        if (process_owned_slot_used[i])
            ++count;
    process_irq_restore(irq_flags);
    return count;
}

/*
 * Test-only UP fixture snapshot. Interrupts stay masked while the process
 * registry and per-process handle tables are traversed; the IPC slot counter
 * takes its own short IRQ-save lock. Do not treat this as an SMP-safe API.
 */
int process_test_resource_snapshot(
    struct pros_process_test_resource_snapshot *snapshot)
{
    if (!snapshot)
        return -1;

    struct pros_process_test_resource_snapshot value = {0};
    uint64_t irq_flags = process_irq_save();
    for (struct pros_process *process = process_list; process;
         process = process->next) {
        if (value.registered_processes != UINT32_MAX)
            ++value.registered_processes;
        for (uint32_t i = 0u; i < PROSENJIT_HANDLE_MAX; ++i) {
            if (process->handles.entries[i].object &&
                value.native_handles != UINT32_MAX)
                ++value.native_handles;
        }
    }
    for (uint32_t i = 0u; i < PROS_PROCESS_OWNED_SLOT_COUNT; ++i)
        if (process_owned_slot_used[i] &&
            value.owned_process_slots != UINT32_MAX)
            ++value.owned_process_slots;
    value.owned_ipc_channels = ipc_owned_channel_slots_in_use();
    process_irq_restore(irq_flags);
    *snapshot = value;
    return 0;
}

/*
 * Return the stable thread descriptor paired with a published owned PID.
 * IRQ exclusion keeps slot publication/reap atomic on the current UP kernel.
 * The pointer is borrowed: callers must not retain it past process teardown.
 */
struct pros_thread *process_owned_thread_lookup(uint64_t pid)
{
    struct pros_thread *found = 0;
    uint64_t irq_flags;

    if (pid == 0u)
        return 0;

    irq_flags = process_irq_save();
    for (uint32_t i = 0u; i < PROS_PROCESS_OWNED_SLOT_COUNT; ++i) {
        struct pros_process *child = &process_owned_slots[i];
        struct pros_thread *thread = &process_owned_threads[i];

        if (!process_owned_slot_used[i] || child->pid != pid ||
            child->object.type != PROS_OBJECT_PROCESS ||
            child->object.refcount == 0u || !process_is_active(child) ||
            child->state == PROS_PROCESS_DEAD ||
            thread->process != child ||
            thread->owner_kind != PROS_THREAD_OWNER_PROCESS ||
            thread->state == PROS_THREAD_DEAD)
            continue;

        found = thread;
        break;
    }
    process_irq_restore(irq_flags);
    return found;
}

/*
 * Resolve, authorize, snapshot and stage an ELF from the current parent's
 * retained root mount. Publication happens only after exact-byte admission
 * and successful provider close. Close/mount-release failures retain a
 * kernel-owned cleanup slot and token for retry.
 */
static int process_spawn_path_owned_internal(
                             struct pros_process *parent, const char *path,
                             const char *const *argv, uint32_t argc,
                             const char *const *envp, uint32_t envc,
                             uint64_t control_to_child_handle,
                             uint64_t control_from_child_handle,
                             uint64_t *pid_out,
                             uint64_t *cleanup_token_out)
{
    uint64_t irq_flags;
    uint64_t image_size = 0u;
    struct pros_vfs_mount *mount;
    uint32_t slot_index = PROS_PROCESS_EXEC_STAGE_SLOT_COUNT;
    uint32_t bytes_read = 0u;
    struct pros_file_security_metadata security_metadata = {0};
    struct pros_file_admission_record admission = {0};
    struct process_exec_stage_slot *slot;
    int rc, release_rc;

    if (pid_out)
        *pid_out = 0u;
    if (cleanup_token_out)
        *cleanup_token_out = 0u;
    if (!parent || !path || path[0] != '/' || !pid_out ||
        !cleanup_token_out || (argc != 0u && !argv) ||
        (envc != 0u && !envp))
        return PROS_VFS_EINVAL;

    irq_flags = process_irq_save();
    if (process_current() != parent || !process_is_active(parent) ||
        (parent->capability_policy & PROSENJIT_CAP_EXECUTE) == 0u ||
        !parent->root_mount || !parent->root_mount->active) {
        process_irq_restore(irq_flags);
        return PROS_VFS_EPERM;
    }
    mount = parent->root_mount;
    for (uint32_t i = 0u; i < PROS_PROCESS_EXEC_STAGE_SLOT_COUNT; ++i) {
        if (process_exec_stage_slots[i].state == PROCESS_EXEC_STAGE_FREE) {
            slot_index = i;
            break;
        }
    }
    if (slot_index == PROS_PROCESS_EXEC_STAGE_SLOT_COUNT ||
        process_exec_next_cleanup_token == 0u ||
        process_exec_next_cleanup_token == UINT64_MAX) {
        process_irq_restore(irq_flags);
        return PROS_VFS_EBUSY;
    }
    slot = &process_exec_stage_slots[slot_index];
    if (vfs_mount_retain(mount) != PROS_VFS_OK) {
        process_irq_restore(irq_flags);
        return PROS_VFS_ESTALE;
    }
    slot->file = (struct pros_vfs_file){0};
    slot->mount = mount;
    slot->image = 0;
    slot->token = process_exec_next_cleanup_token++;
    slot->owner_pid = parent->pid;
    slot->state = PROCESS_EXEC_STAGE_ACTIVE;
    process_irq_restore(irq_flags);

    /* O_EXEC binds execute authorization to this exact handle and every read. */
    rc = vfs_file_open(slot->mount, path,
                       PROS_VFS_O_READ | PROS_VFS_O_EXEC, &slot->file);
    if (rc != PROS_VFS_OK)
        return process_exec_stage_fail(slot_index, rc, cleanup_token_out);

    rc = vfs_file_snapshot_lock(&slot->file, 1u);
    if (rc != PROS_VFS_OK)
        return process_exec_stage_fail(slot_index, rc, cleanup_token_out);

    rc = vfs_file_get_size(&slot->file, &image_size);
    if (rc != PROS_VFS_OK)
        return process_exec_stage_fail(slot_index, rc, cleanup_token_out);
    if (image_size == 0u || image_size > PROS_PROCESS_EXEC_IMAGE_MAX ||
        image_size > UINT32_MAX)
        return process_exec_stage_fail(slot_index, PROS_VFS_EOVERFLOW,
                                       cleanup_token_out);

    slot->image = (uint8_t *)kmalloc((size_t)image_size);
    if (!slot->image)
        return process_exec_stage_fail(slot_index, PROS_VFS_ENOSPC,
                                       cleanup_token_out);

    rc = vfs_file_seek(&slot->file, 0u);
    if (rc != PROS_VFS_OK)
        return process_exec_stage_fail(slot_index, rc, cleanup_token_out);
    rc = vfs_file_read(&slot->file, slot->image, (uint32_t)image_size,
                       &bytes_read);
    if (rc != PROS_VFS_OK)
        return process_exec_stage_fail(slot_index, rc, cleanup_token_out);
    if ((uint64_t)bytes_read != image_size)
        return process_exec_stage_fail(slot_index, PROS_VFS_EIO,
                                       cleanup_token_out);

    /* ELF validity is established by the kernel, never provider metadata. */
    rc = pros_elf_validate(slot->image, image_size);
    if (rc != PROS_ELF_OK)
        return process_exec_stage_fail(slot_index, PROS_VFS_ECORRUPT,
                                       cleanup_token_out);

    rc = vfs_file_get_security_metadata(&slot->file, &security_metadata);
    if (rc != PROS_VFS_OK)
        return process_exec_stage_fail(slot_index, rc, cleanup_token_out);
    security_metadata.format_valid = 1u;
    rc = vfs_file_admit(slot->mount, slot->image, image_size,
                        &security_metadata, &admission);
    if (rc != PROS_VFS_OK)
        return process_exec_stage_fail(slot_index, rc, cleanup_token_out);
    if (admission.security.action != PROS_FILE_ALLOW)
        return process_exec_stage_fail(slot_index, PROS_VFS_EPERM,
                                       cleanup_token_out);

    /* Successful close releases the provider snapshot; failure is retryable. */
    rc = process_exec_stage_close(slot);
    if (rc != PROS_VFS_OK) {
        if (slot->image) {
            kfree(slot->image);
            slot->image = 0;
        }
        irq_flags = process_irq_save();
        slot->state = PROCESS_EXEC_STAGE_PENDING_CLOSE;
        *cleanup_token_out = slot->token;
        process_irq_restore(irq_flags);
        return rc;
    }

    irq_flags = process_irq_save();
    if (!process_is_active(parent) || parent->root_mount != slot->mount) {
        process_irq_restore(irq_flags);
        return process_exec_stage_fail(slot_index, PROS_VFS_ESTALE,
                                       cleanup_token_out);
    }
    process_irq_restore(irq_flags);

    rc = control_to_child_handle != 0u
        ? process_spawn_owned_with_control_channel(parent, PROS_SECURITY_LIMITED,
              slot->image, image_size, &admission, argv, argc, envp, envc,
              control_to_child_handle, control_from_child_handle, pid_out)
        : process_spawn_owned(parent, PROS_SECURITY_LIMITED, slot->image,
              image_size, &admission, argv, argc, envp, envc, pid_out);
    release_rc = process_exec_stage_release(slot_index);
    if (release_rc != PROS_VFS_OK) {
        irq_flags = process_irq_save();
        slot->state = PROCESS_EXEC_STAGE_PENDING_RELEASE;
        *cleanup_token_out = slot->token;
        process_irq_restore(irq_flags);
        /* Never report spawn failure after the child has been published. */
        return rc == PROS_VFS_OK ? PROS_VFS_OK : release_rc;
    }
    return rc;
}

int process_spawn_path_owned(struct pros_process *parent, const char *path,
                             const char *const *argv, uint32_t argc,
                             const char *const *envp, uint32_t envc,
                             uint64_t *pid_out,
                             uint64_t *cleanup_token_out)
{
    return process_spawn_path_owned_internal(parent, path, argv, argc,
        envp, envc, 0u, 0u, pid_out, cleanup_token_out);
}

int process_spawn_path_owned_with_control_channel(
                             struct pros_process *parent, const char *path,
                             const char *const *argv, uint32_t argc,
                             const char *const *envp, uint32_t envc,
                             uint64_t control_to_child_handle,
                             uint64_t control_from_child_handle,
                             uint64_t *pid_out,
                             uint64_t *cleanup_token_out)
{
    if (control_to_child_handle == 0u || control_from_child_handle == 0u ||
        control_to_child_handle == control_from_child_handle) {
        if (pid_out) *pid_out = 0u;
        if (cleanup_token_out) *cleanup_token_out = 0u;
        return PROS_VFS_EINVAL;
    }
    return process_spawn_path_owned_internal(parent, path, argv, argc,
        envp, envc, control_to_child_handle, control_from_child_handle,
        pid_out, cleanup_token_out);
}

static int process_spawn_path_retry_cleanup_internal(
    uint64_t cleanup_token, uint64_t owner_pid, int enforce_owner)
{
    uint32_t slot_index = PROS_PROCESS_EXEC_STAGE_SLOT_COUNT;
    struct process_exec_stage_slot *slot;
    uint64_t irq_flags;
    int rc;
    int owner_denied = 0;

    if (cleanup_token == 0u)
        return PROS_VFS_EINVAL;
    irq_flags = process_irq_save();
    for (uint32_t i = 0u; i < PROS_PROCESS_EXEC_STAGE_SLOT_COUNT; ++i) {
        if (process_exec_stage_slots[i].token != cleanup_token)
            continue;
        if (enforce_owner && process_exec_stage_slots[i].owner_pid != owner_pid) {
            owner_denied = 1;
            break;
        }
        if (process_exec_stage_slots[i].state ==
                PROCESS_EXEC_STAGE_PENDING_CLOSE ||
            process_exec_stage_slots[i].state ==
                PROCESS_EXEC_STAGE_PENDING_RELEASE) {
            slot_index = i;
            process_exec_stage_slots[i].state = PROCESS_EXEC_STAGE_RETRYING;
        }
        break;
    }
    process_irq_restore(irq_flags);
    if (owner_denied)
        return PROS_VFS_EPERM;
    if (slot_index == PROS_PROCESS_EXEC_STAGE_SLOT_COUNT)
        return PROS_VFS_ESTALE;

    slot = &process_exec_stage_slots[slot_index];
    rc = process_exec_stage_close(slot);
    if (rc != PROS_VFS_OK) {
        irq_flags = process_irq_save();
        slot->state = PROCESS_EXEC_STAGE_PENDING_CLOSE;
        process_irq_restore(irq_flags);
        return rc;
    }
    rc = process_exec_stage_release(slot_index);
    if (rc != PROS_VFS_OK) {
        irq_flags = process_irq_save();
        slot->state = PROCESS_EXEC_STAGE_PENDING_RELEASE;
        process_irq_restore(irq_flags);
        return rc;
    }
    return PROS_VFS_OK;
}

int process_spawn_path_retry_cleanup(uint64_t cleanup_token)
{
    return process_spawn_path_retry_cleanup_internal(cleanup_token, 0u, 0);
}

int process_spawn_path_retry_cleanup_owned(struct pros_process *parent,
                                           uint64_t cleanup_token)
{
    if (!parent || process_current() != parent || !process_is_active(parent))
        return PROS_VFS_EPERM;
    return process_spawn_path_retry_cleanup_internal(cleanup_token,
                                                     parent->pid, 1);
}

static int process_exec_stage_owner_pending(uint64_t owner_pid)
{
    if (owner_pid == 0u)
        return 0;
    for (uint32_t i = 0u; i < PROS_PROCESS_EXEC_STAGE_SLOT_COUNT; ++i) {
        if (process_exec_stage_slots[i].owner_pid == owner_pid &&
            process_exec_stage_slots[i].state != PROCESS_EXEC_STAGE_FREE)
            return 1;
    }
    return 0;
}

static int process_spawn_blob_string(
    const uint8_t *blob, uint32_t blob_size, uint32_t offset,
    uint32_t max_length, const char **string_out, uint32_t *length_out)
{
    uint32_t available, length;

    if (!blob || !string_out || !length_out ||
        offset < sizeof(struct prosenjit_process_spawn_request_v1) ||
        offset >= blob_size)
        return PROS_PROCESS_USER_SPAWN_EINVAL;

    available = blob_size - offset;
    if (available > max_length + 1u)
        available = max_length + 1u;
    for (length = 0u; length < available; ++length)
        if (blob[offset + length] == 0u)
            break;
    if (length == available)
        return available > max_length
            ? PROS_PROCESS_USER_SPAWN_E2BIG
            : PROS_PROCESS_USER_SPAWN_EINVAL;

    *string_out = (const char *)(const void *)(blob + offset);
    *length_out = length;
    return 0;
}

static int process_spawn_request_validate(
    const uint8_t *blob, uint32_t blob_size, const char **path_out,
    const char **argv_out, const char **envp_out)
{
    const struct prosenjit_process_spawn_request_v1 *request;
    uint32_t path_length, argument_bytes = 0u;
    int rc;

    if (!blob || !path_out || !argv_out || !envp_out ||
        blob_size < sizeof(*request))
        return PROS_PROCESS_USER_SPAWN_EINVAL;
    if (blob_size > PROSENJIT_PROCESS_SPAWN_MAX_REQUEST_BYTES)
        return PROS_PROCESS_USER_SPAWN_E2BIG;

    request = (const struct prosenjit_process_spawn_request_v1 *)(const void *)blob;
    if (request->struct_size != blob_size ||
        (request->abi_version != PROSENJIT_PROCESS_SPAWN_ABI_VERSION &&
         request->abi_version != PROSENJIT_PROCESS_SPAWN_ABI_VERSION_V2))
        return PROS_PROCESS_USER_SPAWN_EINVAL;
    if (request->abi_version == PROSENJIT_PROCESS_SPAWN_ABI_VERSION_V2) {
        const struct prosenjit_process_spawn_request_v2 *request_v2 =
            (const struct prosenjit_process_spawn_request_v2 *)(const void *)blob;
        if (blob_size < sizeof(*request_v2) ||
            request_v2->reserved_alignment != 0u ||
            request_v2->reserved_v2[0] != 0u ||
            request_v2->reserved_v2[1] != 0u ||
            request_v2->control_to_child_handle == 0u ||
            request_v2->control_from_child_handle == 0u ||
            request_v2->control_to_child_handle ==
                request_v2->control_from_child_handle ||
            request->path_offset < sizeof(*request_v2))
            return PROS_PROCESS_USER_SPAWN_EINVAL;
        for (uint32_t i = 0u; i < request->argc; ++i)
            if (request->argv_offsets[i] < sizeof(*request_v2))
                return PROS_PROCESS_USER_SPAWN_EINVAL;
        for (uint32_t i = 0u; i < request->envc; ++i)
            if (request->envp_offsets[i] < sizeof(*request_v2))
                return PROS_PROCESS_USER_SPAWN_EINVAL;
    }
    if (request->argc == 0u ||
        request->argc > PROSENJIT_PROCESS_SPAWN_MAX_ARGS ||
        request->envc > PROSENJIT_PROCESS_SPAWN_MAX_ARGS)
        return PROS_PROCESS_USER_SPAWN_E2BIG;

    for (uint32_t i = 0u; i < 4u; ++i)
        if (request->reserved[i] != 0u)
            return PROS_PROCESS_USER_SPAWN_EINVAL;
    for (uint32_t i = request->argc;
         i < PROSENJIT_PROCESS_SPAWN_MAX_ARGS; ++i)
        if (request->argv_offsets[i] != 0u)
            return PROS_PROCESS_USER_SPAWN_EINVAL;
    for (uint32_t i = request->envc;
         i < PROSENJIT_PROCESS_SPAWN_MAX_ARGS; ++i)
        if (request->envp_offsets[i] != 0u)
            return PROS_PROCESS_USER_SPAWN_EINVAL;

    rc = process_spawn_blob_string(
        blob, blob_size, request->path_offset, PROS_VFS_PATH_MAX - 1u,
        path_out, &path_length);
    if (rc != 0)
        return rc;
    if (path_length == 0u || (*path_out)[0] != '/')
        return PROS_PROCESS_USER_SPAWN_EINVAL;

    for (uint32_t i = 0u; i < request->argc; ++i) {
        uint32_t length;
        rc = process_spawn_blob_string(
            blob, blob_size, request->argv_offsets[i], 4096u,
            &argv_out[i], &length);
        if (rc != 0)
            return rc;
        if (i == 0u && length == 0u)
            return PROS_PROCESS_USER_SPAWN_EINVAL;
        if (length + 1u > PROSENJIT_PROCESS_SPAWN_MAX_STRING_BYTES ||
            argument_bytes > PROSENJIT_PROCESS_SPAWN_MAX_STRING_BYTES -
                                 (length + 1u))
            return PROS_PROCESS_USER_SPAWN_E2BIG;
        argument_bytes += length + 1u;
    }
    for (uint32_t i = 0u; i < request->envc; ++i) {
        uint32_t length;
        rc = process_spawn_blob_string(
            blob, blob_size, request->envp_offsets[i], 4096u,
            &envp_out[i], &length);
        if (rc != 0)
            return rc;
        if (length + 1u > PROSENJIT_PROCESS_SPAWN_MAX_STRING_BYTES ||
            argument_bytes > PROSENJIT_PROCESS_SPAWN_MAX_STRING_BYTES -
                                 (length + 1u))
            return PROS_PROCESS_USER_SPAWN_E2BIG;
        argument_bytes += length + 1u;
    }
    return 0;
}

static int process_spawn_request_contract_selftest(void)
{
    uint8_t blob[sizeof(struct prosenjit_process_spawn_request_v1) + 64u] = {0};
    struct prosenjit_process_spawn_request_v1 *request =
        (struct prosenjit_process_spawn_request_v1 *)(void *)blob;
    const char *path = 0;
    const char *argv[PROSENJIT_PROCESS_SPAWN_MAX_ARGS] = {0};
    const char *envp[PROSENJIT_PROCESS_SPAWN_MAX_ARGS] = {0};
    uint32_t cursor = (uint32_t)sizeof(*request);

    request->struct_size = (uint32_t)sizeof(blob);
    request->abi_version = PROSENJIT_PROCESS_SPAWN_ABI_VERSION;
    request->argc = 1u;
    request->envc = 1u;
    request->path_offset = cursor;
    {
        static const char value[] = "/bin/desktop";
        for (uint32_t i = 0u; i < sizeof(value); ++i)
            blob[cursor + i] = (uint8_t)value[i];
        cursor += (uint32_t)sizeof(value);
    }
    request->argv_offsets[0] = cursor;
    {
        static const char value[] = "desktop";
        for (uint32_t i = 0u; i < sizeof(value); ++i)
            blob[cursor + i] = (uint8_t)value[i];
        cursor += (uint32_t)sizeof(value);
    }
    request->envp_offsets[0] = cursor;
    {
        static const char value[] = "PFS=1";
        for (uint32_t i = 0u; i < sizeof(value); ++i)
            blob[cursor + i] = (uint8_t)value[i];
        cursor += (uint32_t)sizeof(value);
    }
    request->struct_size = cursor;
    if (process_spawn_request_validate(blob, cursor, &path, argv, envp) != 0 ||
        path[0] != '/' || argv[0][0] != 'd' || envp[0][0] != 'P')
        return -1;

    request->abi_version++;
    if (process_spawn_request_validate(blob, cursor, &path, argv, envp) !=
        PROS_PROCESS_USER_SPAWN_EINVAL)
        return -2;
    request->abi_version = PROSENJIT_PROCESS_SPAWN_ABI_VERSION;
    request->path_offset = 1u;
    if (process_spawn_request_validate(blob, cursor, &path, argv, envp) !=
        PROS_PROCESS_USER_SPAWN_EINVAL)
        return -3;
    request->path_offset = (uint32_t)sizeof(*request);
    request->argc = PROSENJIT_PROCESS_SPAWN_MAX_ARGS + 1u;
    if (process_spawn_request_validate(blob, cursor, &path, argv, envp) !=
        PROS_PROCESS_USER_SPAWN_E2BIG)
        return -4;

    {
        uint8_t v2_blob[sizeof(struct prosenjit_process_spawn_request_v2) +
                        32u] = {0};
        struct prosenjit_process_spawn_request_v2 *v2 =
            (struct prosenjit_process_spawn_request_v2 *)(void *)v2_blob;
        struct prosenjit_process_spawn_request_v1 *v2_base = &v2->v1;
        uint32_t v2_cursor = (uint32_t)sizeof(*v2);
        static const char v2_path[] = "/bin/session";
        static const char v2_arg[] = "session";
        v2_base->struct_size = (uint32_t)sizeof(v2_blob);
        v2_base->abi_version = PROSENJIT_PROCESS_SPAWN_ABI_VERSION_V2;
        v2_base->argc = 1u;
        v2_base->path_offset = v2_cursor;
        v2->control_to_child_handle = 0x10001u;
        v2->control_from_child_handle = 0x10002u;
        for (uint32_t i = 0u; i < sizeof(v2_path); ++i)
            v2_blob[v2_cursor + i] = (uint8_t)v2_path[i];
        v2_cursor += (uint32_t)sizeof(v2_path);
        v2_base->argv_offsets[0] = v2_cursor;
        for (uint32_t i = 0u; i < sizeof(v2_arg); ++i)
            v2_blob[v2_cursor + i] = (uint8_t)v2_arg[i];
        v2_cursor += (uint32_t)sizeof(v2_arg);
        v2_base->struct_size = v2_cursor;
        if (process_spawn_request_validate(v2_blob, v2_cursor,
                                           &path, argv, envp) != 0 ||
            path[0] != '/' || argv[0][0] != 's')
            return -5;

        v2->control_from_child_handle = v2->control_to_child_handle;
        if (process_spawn_request_validate(v2_blob, v2_cursor,
                                           &path, argv, envp) !=
            PROS_PROCESS_USER_SPAWN_EINVAL)
            return -9;
        v2->control_from_child_handle = 0x10002u;
        v2->control_to_child_handle = 0u;
        if (process_spawn_request_validate(v2_blob, v2_cursor,
                                           &path, argv, envp) !=
            PROS_PROCESS_USER_SPAWN_EINVAL)
            return -6;
        v2->control_to_child_handle = 0x10001u;
        v2->reserved_alignment = 1u;
        if (process_spawn_request_validate(v2_blob, v2_cursor,
                                           &path, argv, envp) !=
            PROS_PROCESS_USER_SPAWN_EINVAL)
            return -7;
        v2->reserved_alignment = 0u;
        v2_base->path_offset = (uint32_t)sizeof(*v2_base);
        if (process_spawn_request_validate(v2_blob, v2_cursor,
                                           &path, argv, envp) !=
            PROS_PROCESS_USER_SPAWN_EINVAL)
            return -8;
    }
    return 0;
}

int process_spawn_user_request(struct pros_process *parent,
                               const struct pros_address_space *user_space,
                               uint64_t user_request,
                               uint64_t *pid_out,
                               uint64_t *cleanup_token_out)
{
    struct prosenjit_process_spawn_request_v1 header;
    const char *argv[PROSENJIT_PROCESS_SPAWN_MAX_ARGS] = {0};
    const char *envp[PROSENJIT_PROCESS_SPAWN_MAX_ARGS] = {0};
    const char *path = 0;
    uint8_t *blob;
    int rc;

    if (pid_out)
        *pid_out = 0u;
    if (cleanup_token_out)
        *cleanup_token_out = 0u;
    if (!parent || !user_space || user_request == 0u ||
        !pid_out || !cleanup_token_out)
        return PROS_PROCESS_USER_SPAWN_EINVAL;
    if (process_current() != parent || !process_is_active(parent))
        return PROS_VFS_EPERM;
    if (copy_from_user(user_space, &header, user_request, sizeof(header)) != 0)
        return PROS_PROCESS_USER_SPAWN_EFAULT;
    if (header.struct_size < sizeof(header))
        return PROS_PROCESS_USER_SPAWN_EINVAL;
    if (header.struct_size > PROSENJIT_PROCESS_SPAWN_MAX_REQUEST_BYTES)
        return PROS_PROCESS_USER_SPAWN_E2BIG;

    blob = (uint8_t *)kmalloc(header.struct_size);
    if (!blob)
        return PROS_PROCESS_USER_SPAWN_ENOMEM;
    if (copy_from_user(user_space, blob, user_request, header.struct_size) != 0) {
        kfree(blob);
        return PROS_PROCESS_USER_SPAWN_EFAULT;
    }

    rc = process_spawn_request_validate(blob, header.struct_size,
                                        &path, argv, envp);
    if (rc == 0) {
        const struct prosenjit_process_spawn_request_v1 *request =
            (const struct prosenjit_process_spawn_request_v1 *)(const void *)blob;
        if (request->abi_version ==
            PROSENJIT_PROCESS_SPAWN_ABI_VERSION_V2) {
            const struct prosenjit_process_spawn_request_v2 *request_v2 =
                (const struct prosenjit_process_spawn_request_v2 *)(const void *)blob;
            rc = process_spawn_path_owned_with_control_channel(
                parent, path, argv, request->argc, envp, request->envc,
                request_v2->control_to_child_handle,
                request_v2->control_from_child_handle, pid_out,
                cleanup_token_out);
        } else {
            rc = process_spawn_path_owned(parent, path, argv, request->argc,
                                          envp, request->envc, pid_out,
                                          cleanup_token_out);
        }
    }
    if (rc != PROS_VFS_OK)
        *pid_out = 0u;
    kfree(blob);
    return rc;
}


int process_spawn_path_contract_selftest(void)
{
    struct pros_process dummy_parent = {0};
    uint64_t pid = UINT64_MAX;
    uint64_t token = UINT64_MAX;
    uint32_t free_slots = 0u;

    if (process_spawn_path_owned(0, "/", 0, 0u, 0, 0u,
                                 &pid, &token) != PROS_VFS_EINVAL ||
        pid != 0u || token != 0u)
        return -1;

    pid = UINT64_MAX;
    token = UINT64_MAX;
    if (process_spawn_path_owned(&dummy_parent, "relative", 0, 0u, 0, 0u,
                                 &pid, &token) != PROS_VFS_EINVAL ||
        pid != 0u || token != 0u)
        return -2;

    pid = UINT64_MAX;
    token = UINT64_MAX;
    if (process_spawn_path_owned(&dummy_parent, "/", 0, 1u, 0, 0u,
                                 &pid, &token) != PROS_VFS_EINVAL ||
        pid != 0u || token != 0u)
        return -3;

    pid = UINT64_MAX;
    token = UINT64_MAX;
    if (process_spawn_path_owned(&dummy_parent, "/", 0, 0u, 0, 1u,
                                 &pid, &token) != PROS_VFS_EINVAL ||
        pid != 0u || token != 0u)
        return -4;

    for (uint32_t i = 0u; i < PROS_PROCESS_EXEC_STAGE_SLOT_COUNT; ++i) {
        if (process_exec_stage_slots[i].state == PROCESS_EXEC_STAGE_FREE &&
            !process_exec_stage_slots[i].file.open &&
            !process_exec_stage_slots[i].mount &&
            !process_exec_stage_slots[i].image &&
            process_exec_stage_slots[i].token == 0u &&
            process_exec_stage_slots[i].owner_pid == 0u)
            ++free_slots;
    }
    if (free_slots != PROS_PROCESS_EXEC_STAGE_SLOT_COUNT)
        return -5;

    /*
     * A cleanup token is parent-owned. A mismatched owner must not transition
     * the stage slot to RETRYING or release any resource.
     */
    {
        const uint64_t probe_token = UINT64_MAX - 1u;
        const uint64_t owner_pid = 0x50524F534F574E45ULL;
        struct process_exec_stage_slot *slot = &process_exec_stage_slots[0];
        uint64_t irq_flags = process_irq_save();
        if (slot->state != PROCESS_EXEC_STAGE_FREE ||
            slot->owner_pid != 0u || slot->token != 0u) {
            process_irq_restore(irq_flags);
            return -6;
        }
        slot->token = probe_token;
        slot->owner_pid = owner_pid;
        slot->state = PROCESS_EXEC_STAGE_PENDING_CLOSE;
        process_irq_restore(irq_flags);

        int denied_rc = process_spawn_path_retry_cleanup_internal(
            probe_token, owner_pid + 1u, 1);
        int owner_pending = process_exec_stage_owner_pending(owner_pid);
        int wrong_owner_pending = process_exec_stage_owner_pending(owner_pid + 1u);

        irq_flags = process_irq_save();
        slot->token = 0u;
        slot->owner_pid = 0u;
        slot->state = PROCESS_EXEC_STAGE_FREE;
        process_irq_restore(irq_flags);
        if (denied_rc != PROS_VFS_EPERM || !owner_pending ||
            wrong_owner_pending)
            return -7;
    }
    return process_spawn_request_contract_selftest();
}

int process_owned_spawn_selftest(
    struct pros_process *parent, const uint8_t *image, uint64_t image_size,
    const struct pros_file_admission_record *admission)
{
    uint32_t before = process_owned_slots_in_use();
    uint64_t attempted_pid = 0u;
    if (!parent || !image || image_size == 0u || !admission)
        return -1;
    process_spawn_test_fail_once(PROS_PROCESS_SPAWN_FAIL_AFTER_INIT);
    int rc = process_spawn_owned(parent, PROS_SECURITY_LIMITED,
                                 image, image_size, admission,
                                 0, 0u, 0, 0u, &attempted_pid);
    if (rc == 0 || attempted_pid == 0u ||
        process_owned_slots_in_use() != before ||
        process_lookup(attempted_pid) != 0)
        return -2;
    return 0;
}

/*
 * Verify that the two directional IPC bootstrap endpoints are transferred
 * into the child before it becomes READY, and that a late spawn failure
 * rolls both child references back without consuming the parent's handles.
 * This runs in the parent's kernel context on the current UP implementation.
 */
int process_owned_spawn_control_channel_selftest(
    struct pros_process *parent, const uint8_t *image, uint64_t image_size,
    const struct pros_file_admission_record *admission)
{
    uint64_t to_child = PROSENJIT_HANDLE_INVALID;
    uint64_t from_child = PROSENJIT_HANDLE_INVALID;
    uint64_t failed_pid = 0u;
    uint64_t child_pid = 0u;
    uint32_t slots_before;
    struct pros_process_test_resource_snapshot resources_before;
    struct pros_process_test_resource_snapshot resources_after;
    struct pros_object *parent_to_child = 0;
    struct pros_object *parent_from_child = 0;
    struct pros_object *child_to_child = 0;
    struct pros_object *child_from_child = 0;
    int result = -1;

    if (!parent || process_current() != parent || !image ||
        image_size == 0u || !admission)
        return -1;

    slots_before = process_owned_slots_in_use();
    if (process_test_resource_snapshot(&resources_before) != 0)
        return -2;
    if (ipc_channel_create_handle(parent, &to_child) != PROSENJIT_IPC_OK ||
        ipc_channel_create_handle(parent, &from_child) != PROSENJIT_IPC_OK ||
        to_child == PROSENJIT_HANDLE_INVALID ||
        from_child == PROSENJIT_HANDLE_INVALID || to_child == from_child)
        goto cleanup;

    if (process_acquire_handle(parent, to_child,
            PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE,
            PROS_OBJECT_IPC, &parent_to_child) != 0 ||
        process_acquire_handle(parent, from_child,
            PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE,
            PROS_OBJECT_IPC, &parent_from_child) != 0 ||
        parent_to_child == parent_from_child)
        goto cleanup;

    /* Force failure after both endpoint copies and user-frame construction. */
    process_spawn_test_fail_once(PROS_PROCESS_SPAWN_FAIL_AFTER_USER_FRAME);
    int fail_rc = process_spawn_owned_with_control_channel(
        parent, PROS_SECURITY_LIMITED, image, image_size, admission,
        0, 0u, 0, 0u, to_child, from_child, &failed_pid);
    if (fail_rc == PROS_VFS_OK || failed_pid == 0u ||
        process_lookup(failed_pid) != 0 ||
        process_owned_thread_lookup(failed_pid) != 0 ||
        process_owned_slots_in_use() != slots_before ||
        process_check_handle(parent, to_child,
            PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE,
            PROS_OBJECT_IPC) != 0 ||
        process_check_handle(parent, from_child,
            PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE,
            PROS_OBJECT_IPC) != 0)
        goto cleanup;

    if (process_spawn_owned_with_control_channel(
            parent, PROS_SECURITY_LIMITED, image, image_size, admission,
            0, 0u, 0, 0u, to_child, from_child, &child_pid) != PROS_VFS_OK ||
        child_pid == 0u)
        goto cleanup;

    struct pros_process *child = process_lookup(child_pid);
    struct pros_thread *child_thread = process_owned_thread_lookup(child_pid);
    if (!child || !child_thread || child->parent != parent ||
        child->state != PROS_PROCESS_READY ||
        child_thread->state != PROS_THREAD_READY ||
        child_thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
        child_thread->interrupt_frame !=
            &child_thread->user_interrupt_frame_storage)
        goto cleanup;

    /*
     * A session child must receive only its two explicitly transferred
     * native IPC capabilities. In particular, it must not inherit a sibling
     * session's endpoint or any other parent-native capability.
     */
    uint32_t child_native_capability_count = 0u;
    for (uint32_t i = 0u; i < PROSENJIT_HANDLE_MAX; ++i) {
        const struct pros_handle_entry *entry = &child->handles.entries[i];
        if (!entry->object)
            continue;
        if (entry->object->type != PROS_OBJECT_IPC)
            goto cleanup;
        ++child_native_capability_count;
    }
    if (child_native_capability_count != 2u)
        goto cleanup;

    uint64_t child_to_child_handle =
        child_thread->user_interrupt_frame_storage.rdi;
    uint64_t child_from_child_handle =
        child_thread->user_interrupt_frame_storage.rsi;
    if (child_to_child_handle == PROSENJIT_HANDLE_INVALID ||
        child_from_child_handle == PROSENJIT_HANDLE_INVALID ||
        child_to_child_handle == child_from_child_handle ||
        process_acquire_handle(child, child_to_child_handle,
            PROSENJIT_CAP_READ, PROS_OBJECT_IPC, &child_to_child) != 0 ||
        process_acquire_handle(child, child_from_child_handle,
            PROSENJIT_CAP_WRITE, PROS_OBJECT_IPC, &child_from_child) != 0 ||
        child_to_child != parent_to_child ||
        child_from_child != parent_from_child ||
        process_check_handle(child, child_to_child_handle,
            PROSENJIT_CAP_WRITE, PROS_OBJECT_IPC) == 0 ||
        process_check_handle(child, child_from_child_handle,
            PROSENJIT_CAP_READ, PROS_OBJECT_IPC) == 0)
        goto cleanup;

    result = 0;

cleanup:
    if (child_to_child)
        (void)object_release(child_to_child);
    if (child_from_child)
        (void)object_release(child_from_child);
    if (parent_to_child)
        (void)object_release(parent_to_child);
    if (parent_from_child)
        (void)object_release(parent_from_child);

    if (child_pid != 0u) {
        struct pros_process *child = process_lookup(child_pid);
        if (child && child->state != PROS_PROCESS_ZOMBIE) {
            if (process_terminate_child(parent, child_pid, 73) != PROS_VFS_OK)
                return -2;
        }
        int32_t exit_code = 0;
        if (process_wait(parent, child_pid, &exit_code) != 0 ||
            exit_code != 73 || process_lookup(child_pid) != 0)
            return -3;
    }

    if (to_child != PROSENJIT_HANDLE_INVALID &&
        process_close_handle(parent, to_child) != 0)
        return -4;
    if (from_child != PROSENJIT_HANDLE_INVALID &&
        process_close_handle(parent, from_child) != 0)
        return -5;
    if (process_owned_slots_in_use() != slots_before)
        return -6;
    if (process_test_resource_snapshot(&resources_after) != 0 ||
        resources_after.registered_processes != resources_before.registered_processes ||
        resources_after.native_handles != resources_before.native_handles ||
        resources_after.owned_process_slots != resources_before.owned_process_slots ||
        resources_after.owned_ipc_channels != resources_before.owned_ipc_channels)
        return -7;
    return result;
}

int process_owned_spawn_lifecycle_selftest(
    struct pros_process *parent, const uint8_t *image, uint64_t image_size,
    const struct pros_file_admission_record *admission,
    const char *const *argv, uint32_t argc,
    const char *const *envp, uint32_t envc)
{
    uint32_t process_slots_before = process_owned_slots_in_use();
    uint32_t thread_slots_before = thread_test_stack_slots_in_use();
    uint64_t pid = 0u;
    if (process_spawn_owned(parent, PROS_SECURITY_LIMITED,
                           image, image_size, admission,
                           argv, argc, envp, envc, &pid) != PROS_VFS_OK)
        return -1;

    struct pros_process *child = process_lookup(pid);
    struct pros_thread *owned_thread = process_owned_thread_lookup(pid);
    if (!child || child->parent != parent ||
        child->state != PROS_PROCESS_READY || !owned_thread ||
        owned_thread->process != child ||
        owned_thread->owner_kind != PROS_THREAD_OWNER_PROCESS ||
        owned_thread->state != PROS_THREAD_READY ||
        process_owned_slots_in_use() != process_slots_before + 1u ||
        thread_test_stack_slots_in_use() != thread_slots_before + 1u)
        return -2;

    /*
     * Exercise the process-level exit retry contract with a real owned child:
     * a saved CPL0 continuation must reject termination without publishing a
     * zombie, while a later USER continuation permits the guest's retry.
     * This is a deterministic lifecycle test; syscall ABI dispatch itself is
     * covered separately by syscall_selftest().
     */
    owned_thread->user_interrupt_frame_storage.cs = 0x08u;
    owned_thread->interrupt_frame =
        &owned_thread->user_interrupt_frame_storage;
    owned_thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_KERNEL;

    /* Frame/tag mismatches and malformed privilege selectors fail closed. */
    owned_thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    if (thread_process_termination_preflight(child) == 0)
        return -3;
    owned_thread->interrupt_frame = 0;
    owned_thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_KERNEL;
    if (thread_process_termination_preflight(child) == 0)
        return -3;
    owned_thread->interrupt_frame =
        &owned_thread->user_interrupt_frame_storage;
    owned_thread->interrupt_frame_kind = 0xFFFFFFFFu;
    if (thread_process_termination_preflight(child) == 0)
        return -3;
    owned_thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    if (thread_process_termination_preflight(child) == 0)
        return -3;
    owned_thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_KERNEL;
    owned_thread->user_interrupt_frame_storage.cs = 0x1Bu;
    if (thread_process_termination_preflight(child) == 0)
        return -3;
    owned_thread->user_interrupt_frame_storage.cs = 0x08u;

    if (process_exit(child, 73) == 0 ||
        process_state(child) != PROS_PROCESS_READY ||
        process_lookup(pid) != child ||
        owned_thread->state == PROS_THREAD_DEAD ||
        !child->windows_handles || !child->linux_fds)
        return -3;

    owned_thread->user_interrupt_frame_storage.cs = 0x1Bu;
    owned_thread->user_interrupt_frame_storage.user_ss = 0x23u;
    owned_thread->user_interrupt_frame_storage.user_rsp = 0x1000u;
    owned_thread->user_interrupt_frame_storage.rflags = 0x202u;
    owned_thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    if (process_exit(child, 73) != 0 ||
        process_state(child) != PROS_PROCESS_ZOMBIE)
        return -3;

    int32_t exit_code = 0;
    if (process_wait(parent, pid, &exit_code) != 0 ||
        exit_code != 73 || process_lookup(pid) != 0 ||
        process_owned_thread_lookup(pid) != 0 ||
        process_owned_slots_in_use() != process_slots_before ||
        thread_test_stack_slots_in_use() != thread_slots_before)
        return -4;
    return 0;
}

static int process_exit_internal(struct pros_process *process, int32_t exit_code,
                                 int allow_termination_reservation);

int process_terminate_child(struct pros_process *parent, uint64_t pid,
                            int32_t exit_code)
{
    uint64_t irq_flags;
    struct pros_process *child;

    if (!parent || process_current() != parent || !process_is_active(parent) ||
        pid == 0u || pid == parent->pid)
        return PROS_VFS_EPERM;

    irq_flags = process_irq_save();
    if (process_current() != parent || !process_is_active(parent)) {
        process_irq_restore(irq_flags);
        return PROS_VFS_EPERM;
    }
    child = process_lookup(pid);
    if (!child || child->parent != parent || child->parent_pid != parent->pid) {
        process_irq_restore(irq_flags);
        return PROS_VFS_ENOENT;
    }
    if (child->state == PROS_PROCESS_ZOMBIE) {
        process_irq_restore(irq_flags);
        return PROS_VFS_OK;
    }
    if (!process_is_active(child) || process_has_children(child) ||
        child->teardown_busy || child->termination_reserved) {
        process_irq_restore(irq_flags);
        return PROS_VFS_EBUSY;
    }
    child->termination_reserved = 1u;
    process_irq_restore(irq_flags);

    /*
     * process_exit_internal consumes the reservation while committing the
     * zombie transition under IRQ exclusion, then runs provider closes with
     * interrupts enabled. Other terminators/reapers cannot race this child.
     */
    int exit_rc = process_exit_internal(child, exit_code, 1);
    if (exit_rc != 0) {
        irq_flags = process_irq_save();
        if (child->termination_reserved)
            child->termination_reserved = 0u;
        process_irq_restore(irq_flags);
    }
    return exit_rc == 0 ? PROS_VFS_OK : PROS_VFS_EBUSY;
}

static int process_exit_internal(struct pros_process *process, int32_t exit_code,
                                 int allow_termination_reservation) {
    /*
     * Registry, CR3 and thread/IPC waiter transitions are committed under
     * UP IRQ exclusion. Fallible VFS provider closes must run after leaving
     * this region: their callback contract requires interrupts enabled.
     */
    uint64_t irq_flags = process_irq_save();
    int rc = -1;
    if (!process_is_live(process)) {
        rc = -10;
        goto out;
    }
    if (process->teardown_busy ||
        (process->termination_reserved && !allow_termination_reservation) ||
        (allow_termination_reservation && !process->termination_reserved) ||
        process->state == PROS_PROCESS_DEAD) {
        rc = -11;
        goto out;
    }
    if (process_has_children(process)) {
        rc = -12;
        goto out;
    }
    if (process_exec_stage_owner_pending(process->pid)) {
        rc = -2;
        goto out;
    }

    if (allow_termination_reservation)
        process->termination_reserved = 0u;

    if (process->state == PROS_PROCESS_ZOMBIE) {
        /* A prior provider close may have failed; preserve the zombie and retry. */
        if (!process->windows_handles || !process->linux_fds ||
            pros_win_handle_table_can_close_all(process->windows_handles) != 0 ||
            pros_linux_fd_table_can_close_all(process->linux_fds) != 0)
            goto out;
    } else {
        /* Validate every guest namespace and IPC waiter before termination. */
        if (!process->windows_handles || !process->linux_fds ||
            pros_win_handle_table_can_close_all(process->windows_handles) != 0 ||
            pros_linux_fd_table_can_close_all(process->linux_fds) != 0 ||
            thread_process_termination_preflight(process) != 0) {
            rc = -13;
            goto out;
        }

        if (current_process == process || thread_process_is_current(process)) {
            if (paging_switch_kernel() != 0) {
                rc = -14;
                goto out;
            }
            current_process = 0;
        }

        if (thread_terminate_process(process) != 0) {
            rc = -15;
            goto out;
        }

        /* Threads are stopped before the terminal state becomes observable. */
        process->exit_code = exit_code;
        process->quarantined = 0u;
        process->quarantine_previous_state = 0u;
        process->state = PROS_PROCESS_ZOMBIE;
    }

    /*
     * Claim cleanup before enabling interrupts. A parent waiter that runs
     * during provider callback preemption must not close the same FD table.
     */
    process->teardown_busy = 1u;
    rc = 1;

out:
    process_irq_restore(irq_flags);
    if (rc != 1)
        return rc;

    int close_rc = 0;
    if (pros_win_handle_table_close_all(process->windows_handles) != 0 ||
        pros_linux_fd_table_close_all(process->linux_fds) != 0)
        close_rc = -2;

    irq_flags = process_irq_save();
    process->teardown_busy = 0u;
    process_irq_restore(irq_flags);
    return close_rc;
}

int process_exit(struct pros_process *process, int32_t exit_code)
{
    return process_exit_internal(process, exit_code, 0);
}

static int process_wait_internal(
    struct pros_process *parent, uint64_t pid, int32_t *exit_code,
    const struct pros_address_space *user_space, uint64_t user_exit_code)
{
    /*
     * First pin the zombie's registry identity under UP IRQ exclusion, then
     * run retryable provider closes outside that region. The current kernel
     * has no AP execution; an SMP process-lifetime protocol is still required
     * before this unlocked interval can be used with multiple CPUs.
     */
    uint64_t irq_flags = process_irq_save();
    int rc = -1;
    int teardown_claimed = 0;
    struct pros_process *child = 0;
    if (!process_is_active(parent) || pid == 0 ||
        (!exit_code && !user_space) || (exit_code && user_space))
        goto out;

    child = process_lookup(pid);
    if (!child || child->parent != parent)
        goto out;
    if (child->state != PROS_PROCESS_ZOMBIE) {
        rc = -2;
        goto out;
    }
    if (child->teardown_busy || child->termination_reserved) {
        rc = -4;
        goto out;
    }
    if (!child->windows_handles || !child->linux_fds ||
        pros_win_handle_table_can_close_all(child->windows_handles) != 0 ||
        pros_linux_fd_table_can_close_all(child->linux_fds) != 0) {
        rc = -3;
        goto out;
    }

    /*
     * Reserve this zombie's teardown across the interruptible provider-close
     * window. Timer preemption can run another parent thread even on UP, so
     * IRQ exclusion alone is not a sufficient reaper-serialization protocol.
     */
    child->teardown_busy = 1u;
    teardown_claimed = 1;
    process_irq_restore(irq_flags);
    irq_flags = 0u;

    /* A failed provider close leaves its descriptor installed for retry. */
    if (pros_win_handle_table_close_all(child->windows_handles) != 0 ||
        pros_linux_fd_table_close_all(child->linux_fds) != 0) {
        irq_flags = process_irq_save();
        if (child->teardown_busy)
            child->teardown_busy = 0u;
        teardown_claimed = 0;
        rc = -4;
        goto out;
    }

    irq_flags = process_irq_save();
    if (!process_is_active(parent) || process_lookup(pid) != child ||
        child->parent != parent || child->state != PROS_PROCESS_ZOMBIE ||
        !child->teardown_busy) {
        rc = -1;
        goto out;
    }
    if (child->object.type != PROS_OBJECT_PROCESS ||
        (child->object.flags & ~PROS_OBJECT_FLAGS_ALL) != 0u || child->object.refcount != 1u ||
        process_has_children(child) ||
        !thread_process_reapable(child) ||
        !address_space_can_destroy(&child->address_space) ||
        handle_table_can_close_all(&child->handles) != 0 ||
        pros_win_handle_table_can_close_all(child->windows_handles) != 0 ||
        pros_linux_fd_table_can_close_all(child->linux_fds) != 0 ||
        pros_win_handle_table_empty(child->windows_handles) != 0 ||
        pros_linux_fd_table_empty(child->linux_fds) != 0) {
        rc = -3;
        goto out;
    }

    int32_t child_exit_code = child->exit_code;
    if (user_space &&
        (address_space_validate_user_range(user_space, user_exit_code,
                                           sizeof(child_exit_code), 1) != 0 ||
         copy_to_user(user_space, user_exit_code, &child_exit_code,
                      sizeof(child_exit_code)) != 0)) {
        rc = -6;
        goto out;
    }
    if (thread_reap_process(child) != 0) {
        rc = -4;
        goto out;
    }
    if (process_release_resources(child) != 0) {
        rc = -4;
        goto out;
    }
    child->state = PROS_PROCESS_DEAD;
    child->teardown_busy = 0u;
    teardown_claimed = 0;
    if (process_unregister(child) != 0) {
        rc = -5;
        goto out;
    }
    if (exit_code)
        *exit_code = child_exit_code;
    rc = 0;

out:
    if (teardown_claimed && child && child->teardown_busy)
        child->teardown_busy = 0u;
    process_irq_restore(irq_flags);
    return rc;
}

int process_wait(struct pros_process *parent, uint64_t pid, int32_t *exit_code)
{
    return process_wait_internal(parent, pid, exit_code, 0, 0u);
}

int process_wait_user(struct pros_process *parent, uint64_t pid,
                      const struct pros_address_space *user_space,
                      uint64_t user_exit_code)
{
    return process_wait_internal(parent, pid, 0, user_space, user_exit_code);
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
    uint64_t irq_flags = process_irq_save();
    int rc = -1;
    if (handle_out)
        *handle_out = PROSENJIT_HANDLE_INVALID;
    if (!process_is_active(process) || !object || !handle_out || rights == 0u ||
        (rights & ~process->capability_policy) != 0u)
        goto out;
    uint64_t handle = handle_alloc(&process->handles, object, rights);
    if (handle == PROSENJIT_HANDLE_INVALID)
        goto out;
    *handle_out = handle;
    rc = 0;
out:
    process_irq_restore(irq_flags);
    return rc;
}

int process_check_handle(const struct pros_process *process,
                         uint64_t handle,
                         uint64_t required_rights,
                         uint16_t expected_type) {
    uint64_t irq_flags = process_irq_save();
    int rc = -1;
    if (process_is_active(process) &&
        (required_rights & ~process->capability_policy) == 0u)
        rc = handle_check(&process->handles, handle, required_rights,
                          expected_type);
    process_irq_restore(irq_flags);
    return rc;
}

int process_acquire_handle(const struct pros_process *process,
                           uint64_t handle,
                           uint64_t required_rights,
                           uint16_t expected_type,
                           struct pros_object **object_out) {
    uint64_t irq_flags = process_irq_save();
    int rc = -1;
    if (object_out)
        *object_out = 0;
    if (process_is_active(process) &&
        (required_rights & ~process->capability_policy) == 0u)
        rc = handle_acquire(&process->handles, handle, required_rights,
                            expected_type, object_out);
    process_irq_restore(irq_flags);
    return rc;
}

int process_handle_type(const struct pros_process *process,
                        uint64_t handle,
                        uint16_t *type_out) {
    uint64_t irq_flags = process_irq_save();
    struct pros_object *object = 0;
    int rc = -1;
    if (process_is_active(process) && type_out &&
        handle_acquire(&process->handles, handle, 0u, PROS_OBJECT_NONE,
                       &object) == 0) {
        *type_out = object->type;
        rc = 0;
    }
    process_irq_restore(irq_flags);
    if (object)
        (void)object_release(object);
    return rc;
}

int process_revoke_handle(struct pros_process *process, uint64_t handle) {
    uint64_t irq_flags = process_irq_save();
    struct pros_object *object = 0;
    int rc = -1;
    if (!process_is_active(process) ||
        (process->capability_policy & PROSENJIT_CAP_ADMIN) == 0u ||
        handle_acquire(&process->handles, handle, PROSENJIT_CAP_ADMIN,
                       PROS_OBJECT_NONE, &object) != 0)
        goto out;

    if (object->type == PROS_OBJECT_IPC)
        rc = ipc_channel_revoke((struct pros_ipc_channel *)object);
    else
        rc = object_revoke_all(object);
out:
    process_irq_restore(irq_flags);
    if (object)
        (void)object_release(object);
    return rc;
}

int process_close_handle(struct pros_process *process, uint64_t handle) {
    uint64_t irq_flags = process_irq_save();
    int rc = -1;
    if (process_is_active(process))
        rc = handle_close(&process->handles, handle);
    process_irq_restore(irq_flags);
    return rc;
}

uint64_t process_duplicate_handle(struct pros_process *process,
                                  uint64_t source_handle,
                                  uint64_t requested_rights) {
    uint64_t irq_flags = process_irq_save();
    uint64_t result = PROSENJIT_HANDLE_INVALID;
    if (process_is_active(process) && requested_rights != 0u &&
        (requested_rights & ~process->capability_policy) == 0u)
        result = handle_duplicate(&process->handles, source_handle,
                                  requested_rights);
    process_irq_restore(irq_flags);
    return result;
}

uint64_t process_transfer_handle_copy(struct pros_process *source,
                                      struct pros_process *target,
                                      uint64_t source_handle,
                                      uint64_t requested_rights) {
    uint64_t irq_flags = process_irq_save();
    uint64_t result = PROSENJIT_HANDLE_INVALID;
    if (process_is_active(source) && process_is_active(target) &&
        source != target && requested_rights != 0u &&
        (requested_rights & ~target->capability_policy) == 0u)
        result = handle_transfer_copy(&source->handles, &target->handles,
                                      source_handle, requested_rights);
    process_irq_restore(irq_flags);
    return result;
}

uint64_t process_transfer_handle_move(struct pros_process *source,
                                      struct pros_process *target,
                                      uint64_t source_handle,
                                      uint64_t requested_rights) {
    uint64_t irq_flags = process_irq_save();
    uint64_t result = PROSENJIT_HANDLE_INVALID;
    if (process_is_active(source) && process_is_active(target) &&
        source != target && requested_rights != 0u &&
        (requested_rights & ~target->capability_policy) == 0u)
        result = handle_transfer_move(&source->handles, &target->handles,
                                      source_handle, requested_rights);
    process_irq_restore(irq_flags);
    return result;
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

static int process_selftest_mount_read(struct pros_block_device *device,
                                       uint64_t lba, uint32_t count,
                                       void *buffer) {
    (void)device;
    (void)lba;
    (void)count;
    (void)buffer;
    return PROS_BLOCK_OK;
}

static int process_selftest_run(void)
{
    struct pros_process parent;
    struct pros_process child;
    struct pros_block_device mount_device = {0};
    struct pros_vfs_mount test_mount = {0};
    struct pros_vfs_mount replacement_mount = {0};
    struct pros_object handle_test_object;
    struct pros_object *handle_test_acquired = 0;
    struct pros_object transfer_test_object;
    struct pros_object exit_guest_object;
    struct pros_object guest_transfer_object;
    uint64_t guest_source_handle = PROS_WIN_HANDLE_INVALID;
    uint64_t guest_target_process_handle = PROS_WIN_HANDLE_INVALID;
    uint64_t guest_target_denied_handle = PROS_WIN_HANDLE_INVALID;
    uint64_t guest_copy_handle = PROS_WIN_HANDLE_INVALID;
    uint64_t guest_move_handle = PROS_WIN_HANDLE_INVALID;
    struct pros_object *guest_transfer_acquired = 0;
    uint64_t guest_transfer_rights = 0u;
    struct pros_ipc_channel revoke_test_channel;
    uint64_t revoke_source_handle = PROSENJIT_HANDLE_INVALID;
    uint64_t revoke_read_duplicate = PROSENJIT_HANDLE_INVALID;
    uint64_t revoke_admin_duplicate = PROSENJIT_HANDLE_INVALID;
    uint64_t revoke_child_admin_probe = PROSENJIT_HANDLE_INVALID;
    uint64_t revoke_copy = PROSENJIT_HANDLE_INVALID;
    uint64_t revoke_move = PROSENJIT_HANDLE_INVALID;
    uint64_t handle_test_value = PROSENJIT_HANDLE_INVALID;
    uint64_t handle_test_duplicate = PROSENJIT_HANDLE_INVALID;
    uint64_t handle_test_copy = PROSENJIT_HANDLE_INVALID;
    uint64_t handle_test_move = PROSENJIT_HANDLE_INVALID;
    uint16_t handle_test_type = PROS_OBJECT_NONE;
    struct pros_object guest_fd_test_object;
    struct pros_object *guest_fd_acquired = 0;
    uint64_t guest_fd_rights = 0u;
    uint32_t guest_fd_flags = 0u;
    int32_t guest_fd_test_fd = PROS_LINUX_FD_INVALID;
    int32_t exit_code = 0;

    if (process_manager_init() != 0)
        return -1;
    if (process_create(0, &parent, 1001u, PROS_SECURITY_SUPER) != 0)
        return -2;

    object_init(&handle_test_object, PROS_OBJECT_FILE);
    if (process_grant_handle(&parent, &handle_test_object,
                             PROSENJIT_CAP_READ, &handle_test_value) != 0 ||
        process_handle_type(&parent, handle_test_value,
                            &handle_test_type) != 0 ||
        handle_test_type != PROS_OBJECT_FILE ||
        process_handle_type(&parent, handle_test_value | (1ULL << 32),
                            &handle_test_type) == 0 ||
        process_check_handle(&parent, handle_test_value,
                             PROSENJIT_CAP_READ, PROS_OBJECT_FILE) != 0 ||
        process_acquire_handle(&parent, handle_test_value,
                               PROSENJIT_CAP_WRITE, PROS_OBJECT_FILE,
                               &handle_test_acquired) == 0 ||
        handle_test_acquired != 0 ||
        process_acquire_handle(&parent, handle_test_value,
                               PROSENJIT_CAP_READ, PROS_OBJECT_FILE,
                               &handle_test_acquired) != 0 ||
        handle_test_acquired != &handle_test_object ||
        handle_test_object.refcount != 3u ||
        process_close_handle(&parent, handle_test_value) != 0 ||
        handle_test_object.refcount != 2u ||
        object_release(handle_test_acquired) != 0 ||
        handle_test_object.refcount != 1u ||
        process_close_handle(&parent, handle_test_value) == 0)
        return -32;
    handle_test_acquired = 0;
    if (process_acquire_handle(&parent, handle_test_value,
                               PROSENJIT_CAP_READ, PROS_OBJECT_FILE,
                               &handle_test_acquired) == 0 ||
        handle_test_acquired != 0)
        return -38;
    if (object_release_owner(&handle_test_object) != 0 ||
        handle_test_object.refcount != 0u ||
        handle_test_object.type != PROS_OBJECT_NONE)
        return -37;

    if (block_device_init(&mount_device, 512u, 1u,
                          process_selftest_mount_read, 0, 0) != PROS_BLOCK_OK ||
        vfs_mount_init(&test_mount, PROS_FS_PROSENJIT,
                       &mount_device, 0, 1u) != PROS_VFS_OK ||
        vfs_mount_activate(&test_mount) != PROS_VFS_OK ||
        process_set_root_mount(&parent, &test_mount) != 0 ||
        parent.root_mount != &test_mount || test_mount.lifetime_refs != 1u ||
        vfs_mount_deactivate(&test_mount) != PROS_VFS_EBUSY)
        return -20;
    if (vfs_mount_init(&replacement_mount, PROS_FS_PROSENJIT,
                       &mount_device, 0, 1u) != PROS_VFS_OK ||
        vfs_mount_activate(&replacement_mount) != PROS_VFS_OK ||
        process_set_root_mount(&parent, &replacement_mount) != 0 ||
        parent.root_mount != &replacement_mount ||
        test_mount.lifetime_refs != 0u ||
        replacement_mount.lifetime_refs != 1u ||
        process_set_root_mount(&parent, &test_mount) != 0 ||
        parent.root_mount != &test_mount ||
        test_mount.lifetime_refs != 1u ||
        replacement_mount.lifetime_refs != 0u ||
        vfs_mount_deactivate(&replacement_mount) != PROS_VFS_OK)
        return -22;
    /*
     * A failure immediately after process initialization occurs after root
     * mount inheritance. Abort must release the child's reference exactly
     * once while preserving the parent's binding.
     */
    {
        static struct pros_process spawn_child;
        static struct pros_thread spawn_thread;
        static const uint8_t spawn_image[] = {0x7fu, 0x45u, 0x4cu, 0x46u};
        struct pros_file_admission_record spawn_record = {0};
        pros_sha256(spawn_image, sizeof(spawn_image), spawn_record.sha256);
        process_spawn_test_fail_once(PROS_PROCESS_SPAWN_FAIL_AFTER_INIT);
        if (process_spawn(&parent, &spawn_child, &spawn_thread,
                          1003u, 1003u, PROS_SECURITY_LIMITED,
                          spawn_image, sizeof(spawn_image), &spawn_record,
                          0, 0u, 0, 0u) == 0 ||
            process_lookup(1003u) != 0 ||
            spawn_child.object.refcount != 0u ||
            spawn_child.root_mount != 0 ||
            spawn_child.address_space.root != 0 ||
            test_mount.lifetime_refs != 1u)
            return -23;
    }
    if (parent.state != PROS_PROCESS_READY ||
        process_lookup(1001u) != &parent)
        return -3;
    object_init(&guest_fd_test_object, PROS_OBJECT_FILE);
    guest_fd_test_fd = pros_linux_fd_install(
        parent.linux_fds, &guest_fd_test_object,
        PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE, 0u, 3);
    if (guest_fd_test_fd != 3 ||
        process_create(&parent, &child, 1002u, PROS_SECURITY_LIMITED) != 0)
        return -4;
    if (child.root_mount != &test_mount || test_mount.lifetime_refs != 2u)
        return -21;
    if (pros_linux_fd_acquire(child.linux_fds, guest_fd_test_fd,
            PROS_OBJECT_FILE, &guest_fd_acquired, &guest_fd_rights,
            &guest_fd_flags) != 0 ||
        guest_fd_acquired != &guest_fd_test_object ||
        guest_fd_rights != (PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE) ||
        guest_fd_flags != 0u ||
        object_release(guest_fd_acquired) != 0 ||
        pros_linux_fd_close(child.linux_fds, guest_fd_test_fd) != 0 ||
        pros_linux_fd_close(parent.linux_fds, guest_fd_test_fd) != 0 ||
        object_release_owner(&guest_fd_test_object) != 0)
        return -38;
    if (parent.uid != 0u || parent.gid != 0u ||
        child.uid != 1002u || child.gid != 1002u)
        return -30;
    if (!parent.fs_identity_valid || parent.fs_uid != 1001u ||
        parent.fs_gid != 1001u || !child.fs_identity_valid ||
        child.fs_uid != 1002u || child.fs_gid != 1002u)
        return -31;
    /* Process wrappers preserve the native attenuation/transfer contract. */
    object_init(&transfer_test_object, PROS_OBJECT_FILE);
    if (process_grant_handle(
            &parent, &transfer_test_object,
            PROSENJIT_CAP_READ | PROSENJIT_CAP_DUPLICATE |
                PROSENJIT_CAP_TRANSFER,
            &handle_test_value) != 0)
        return -33;
    handle_test_duplicate = process_duplicate_handle(
        &parent, handle_test_value, PROSENJIT_CAP_READ);
    if (handle_test_duplicate == PROSENJIT_HANDLE_INVALID ||
        process_check_handle(&parent, handle_test_duplicate,
                             PROSENJIT_CAP_READ, PROS_OBJECT_FILE) != 0 ||
        process_check_handle(&parent, handle_test_duplicate,
                             PROSENJIT_CAP_DUPLICATE, PROS_OBJECT_FILE) == 0 ||
        process_duplicate_handle(&parent, handle_test_value,
                                 PROSENJIT_CAP_WRITE) !=
            PROSENJIT_HANDLE_INVALID)
        return -34;
    handle_test_copy = process_transfer_handle_copy(
        &parent, &child, handle_test_value, PROSENJIT_CAP_READ);
    if (handle_test_copy == PROSENJIT_HANDLE_INVALID ||
        process_check_handle(&parent, handle_test_value,
                             PROSENJIT_CAP_TRANSFER, PROS_OBJECT_FILE) != 0 ||
        process_check_handle(&child, handle_test_copy,
                             PROSENJIT_CAP_READ, PROS_OBJECT_FILE) != 0 ||
        process_transfer_handle_copy(&parent, &child, handle_test_value,
                                     PROSENJIT_CAP_ADMIN) !=
            PROSENJIT_HANDLE_INVALID)
        return -35;
    handle_test_move = process_transfer_handle_move(
        &parent, &child, handle_test_value, PROSENJIT_CAP_READ);
    if (handle_test_move == PROSENJIT_HANDLE_INVALID ||
        process_check_handle(&parent, handle_test_value, 0u,
                             PROS_OBJECT_NONE) == 0 ||
        process_check_handle(&child, handle_test_move,
                             PROSENJIT_CAP_READ, PROS_OBJECT_FILE) != 0 ||
        process_close_handle(&parent, handle_test_duplicate) != 0 ||
        process_close_handle(&child, handle_test_copy) != 0 ||
        process_close_handle(&child, handle_test_move) != 0 ||
        transfer_test_object.refcount != 1u)
        return -36;
    if (object_release_owner(&transfer_test_object) != 0 ||
        transfer_test_object.refcount != 0u ||
        transfer_test_object.type != PROS_OBJECT_NONE)
        return -38;

    /*
     * Guest DuplicateHandle authority is mediated by a process HANDLE, not a
     * PID or caller-supplied process pointer. Copy attenuates; move consumes.
     */
    object_init(&guest_transfer_object, PROS_OBJECT_FILE);
    if (pros_win_handle_install(parent.windows_handles,
            &guest_transfer_object, PROS_WIN_ACCESS_DUP_HANDLE,
            PROSENJIT_CAP_TRANSFER, 0u) != PROS_WIN_HANDLE_INVALID)
        return -42;
    guest_source_handle = pros_win_handle_install(
        parent.windows_handles, &guest_transfer_object,
        PROS_WIN_ACCESS_READ,
        PROSENJIT_CAP_READ | PROSENJIT_CAP_TRANSFER, 0u);
    guest_target_process_handle = pros_win_handle_install(
        parent.windows_handles, &child.object,
        PROS_WIN_ACCESS_DUP_HANDLE, PROSENJIT_CAP_TRANSFER, 0u);
    guest_target_denied_handle = pros_win_handle_install(
        parent.windows_handles, &child.object,
        PROS_WIN_ACCESS_READ, PROSENJIT_CAP_READ, 0u);
    if (guest_source_handle == PROS_WIN_HANDLE_INVALID ||
        guest_target_process_handle == PROS_WIN_HANDLE_INVALID ||
        guest_target_denied_handle == PROS_WIN_HANDLE_INVALID)
        return -42;
    if (process_duplicate_guest_handle(
            &parent, guest_target_denied_handle, guest_source_handle,
            PROS_WIN_ACCESS_READ, 0u, 0u) != PROS_WIN_HANDLE_INVALID)
        return -42;
    guest_copy_handle = process_duplicate_guest_handle(
        &parent, guest_target_process_handle, guest_source_handle,
        PROS_WIN_ACCESS_READ, 1u, 0u);
    if (guest_copy_handle == PROS_WIN_HANDLE_INVALID ||
        pros_win_handle_acquire(child.windows_handles, guest_copy_handle,
            PROS_WIN_ACCESS_READ, PROS_OBJECT_FILE,
            &guest_transfer_acquired, &guest_transfer_rights) != 0 ||
        guest_transfer_acquired != &guest_transfer_object ||
        guest_transfer_rights != PROSENJIT_CAP_READ ||
        object_release(guest_transfer_acquired) != 0)
        return -42;
    guest_transfer_acquired = 0;
    if (process_duplicate_guest_handle(
            &parent, guest_target_process_handle, guest_source_handle,
            PROS_WIN_ACCESS_WRITE, 0u, 0u) != PROS_WIN_HANDLE_INVALID)
        return -42;
    guest_move_handle = process_duplicate_guest_handle(
        &parent, guest_target_process_handle, guest_source_handle,
        PROS_WIN_ACCESS_READ, 0u, 1u);
    if (guest_move_handle == PROS_WIN_HANDLE_INVALID ||
        pros_win_handle_acquire(parent.windows_handles, guest_source_handle,
            PROS_WIN_ACCESS_READ, PROS_OBJECT_FILE,
            &guest_transfer_acquired, &guest_transfer_rights) == 0) {
        if (guest_transfer_acquired)
            (void)object_release(guest_transfer_acquired);
        return -42;
    }
    guest_transfer_acquired = 0;
    if (pros_win_handle_close(child.windows_handles, guest_copy_handle) != 0 ||
        pros_win_handle_close(child.windows_handles, guest_move_handle) != 0 ||
        pros_win_handle_close(parent.windows_handles,
                              guest_target_process_handle) != 0 ||
        pros_win_handle_close(parent.windows_handles,
                              guest_target_denied_handle) != 0 ||
        guest_transfer_object.refcount != 1u ||
        object_release_owner(&guest_transfer_object) != 0)
        return -42;

    /* ADMIN revocation invalidates every attenuated and transferred copy. */
    if (ipc_channel_init(&revoke_test_channel) != PROSENJIT_IPC_OK)
        return -39;
    if (process_grant_handle(
            &parent, &revoke_test_channel.object,
            PROSENJIT_CAP_READ | PROSENJIT_CAP_DUPLICATE |
                PROSENJIT_CAP_TRANSFER | PROSENJIT_CAP_ADMIN,
            &revoke_source_handle) != 0)
        return -39;
    revoke_read_duplicate = process_duplicate_handle(
        &parent, revoke_source_handle, PROSENJIT_CAP_READ);
    revoke_admin_duplicate = process_duplicate_handle(
        &parent, revoke_source_handle,
        PROSENJIT_CAP_READ | PROSENJIT_CAP_ADMIN);
    revoke_copy = process_transfer_handle_copy(
        &parent, &child, revoke_source_handle, PROSENJIT_CAP_READ);
    revoke_move = process_transfer_handle_move(
        &parent, &child, revoke_source_handle, PROSENJIT_CAP_READ);
    if (revoke_read_duplicate == PROSENJIT_HANDLE_INVALID ||
        revoke_admin_duplicate == PROSENJIT_HANDLE_INVALID ||
        revoke_copy == PROSENJIT_HANDLE_INVALID ||
        revoke_move == PROSENJIT_HANDLE_INVALID ||
        process_revoke_handle(&parent, revoke_read_duplicate) == 0 ||
        process_check_handle(&parent, revoke_read_duplicate,
                             PROSENJIT_CAP_READ, PROS_OBJECT_IPC) != 0)
        return -40;
    /* A forged ADMIN table entry still cannot bypass a limited process policy. */
    revoke_child_admin_probe = handle_alloc(
        &child.handles, &revoke_test_channel.object,
        PROSENJIT_CAP_READ | PROSENJIT_CAP_ADMIN);
    if (revoke_child_admin_probe == PROSENJIT_HANDLE_INVALID ||
        process_revoke_handle(&child, revoke_child_admin_probe) == 0 ||
        process_check_handle(&parent, revoke_read_duplicate,
                             PROSENJIT_CAP_READ, PROS_OBJECT_IPC) != 0 ||
        process_close_handle(&child, revoke_child_admin_probe) != 0 ||
        process_revoke_handle(&parent, revoke_admin_duplicate) != 0 ||
        process_check_handle(&parent, revoke_read_duplicate,
                             PROSENJIT_CAP_READ, PROS_OBJECT_IPC) == 0 ||
        process_check_handle(&parent, revoke_admin_duplicate,
                             PROSENJIT_CAP_ADMIN, PROS_OBJECT_IPC) == 0 ||
        process_check_handle(&child, revoke_copy,
                             PROSENJIT_CAP_READ, PROS_OBJECT_IPC) == 0 ||
        process_check_handle(&child, revoke_move,
                             PROSENJIT_CAP_READ, PROS_OBJECT_IPC) == 0 ||
        process_duplicate_handle(&parent, revoke_read_duplicate,
                                 PROSENJIT_CAP_READ) !=
            PROSENJIT_HANDLE_INVALID ||
        process_transfer_handle_copy(&parent, &child,
                                     revoke_read_duplicate,
                                     PROSENJIT_CAP_READ) !=
            PROSENJIT_HANDLE_INVALID ||
        process_revoke_handle(&parent, revoke_admin_duplicate) == 0)
        return -40;
    if (process_close_handle(&parent, revoke_read_duplicate) != 0 ||
        process_close_handle(&parent, revoke_admin_duplicate) != 0 ||
        process_close_handle(&child, revoke_copy) != 0 ||
        process_close_handle(&child, revoke_move) != 0 ||
        revoke_test_channel.object.refcount != 1u ||
        ipc_channel_destroy(&revoke_test_channel) != PROSENJIT_IPC_OK ||
        revoke_test_channel.object.refcount != 0u ||
        revoke_test_channel.object.type != PROS_OBJECT_NONE)
        return -41;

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

    /* Guest HANDLEs and FDs are closed at exit, before parent reap. */
    object_init(&exit_guest_object, PROS_OBJECT_FILE);
    if (pros_win_handle_install(child.windows_handles, &exit_guest_object,
            PROS_WIN_ACCESS_READ, PROSENJIT_CAP_READ, 1u) ==
            PROS_WIN_HANDLE_INVALID ||
        pros_linux_vfs_process_teardown_test_install(
            child.linux_fds, &test_mount) != 0)
        return -8;

    /*
     * Windows namespace cleanup succeeds first. The child's final VFS FD
     * provider close then fails once: exit must preserve a retryable zombie
     * and its Linux FD table rather than freeing either resource.
     */
    child.quarantined = 1u;
    child.quarantine_previous_state = (uint8_t)PROS_PROCESS_READY + 1u;
    if (process_exit(&child, 42) != -2 ||
        process_state(&child) != PROS_PROCESS_ZOMBIE ||
        process_lookup(child.pid) != &child ||
        !child.windows_handles || !child.linux_fds ||
        child.quarantined || child.quarantine_previous_state != 0u ||
        pros_win_handle_table_empty(child.windows_handles) != 0 ||
        pros_linux_fd_table_empty(child.linux_fds) == 0 ||
        pros_linux_vfs_process_teardown_test_close_calls() != 1u ||
        exit_guest_object.refcount != 1u ||
        object_release_owner(&exit_guest_object) != 0)
        return -8;
    /* A second waiter must not enter while the first owns unlocked cleanup. */
    child.teardown_busy = 1u;
    if (process_wait(&parent, child.pid, &exit_code) != -4)
        return -44;
    child.teardown_busy = 0u;
    if (process_wait(&parent, child.pid, &exit_code) != 0 ||
        exit_code != 42 || process_lookup(child.pid) != 0 ||
        child.root_mount != 0 || test_mount.lifetime_refs != 1u ||
        child.windows_handles != 0 || child.linux_fds != 0 ||
        pros_linux_vfs_process_teardown_test_close_calls() != 2u)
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
    if (process_release_resources(&parent) != 0 ||
        parent.root_mount != 0 || test_mount.lifetime_refs != 0u ||
        vfs_mount_deactivate(&test_mount) != PROS_VFS_OK)
        return -13;
    parent.state = PROS_PROCESS_DEAD;
    if (process_unregister(&parent) != 0)
        return -14;
    return 0;
}


/*
 * Isolated process lifecycle tests must not erase the live boot process
 * registry or current-process context while kernel startup is in progress.
 */
int process_selftest(void)
{
    uint64_t irq_flags = process_irq_save();
    int nested_context_rejected = !process_vfs_callback_context_safe();
    process_irq_restore(irq_flags);
    if (!nested_context_rejected || !process_vfs_callback_context_safe())
        return -900;

    struct pros_process *saved_process_list = process_list;
    struct pros_process *saved_current_process = current_process;
    uint64_t saved_next_pid = next_pid;

    int rc = process_selftest_run();
    int scheduler_rc = thread_manager_selftest_reset();

    process_list = saved_process_list;
    current_process = saved_current_process;
    next_pid = saved_next_pid;
    if (rc == 0 && scheduler_rc != 0)
        rc = -1;
    return rc;
}
