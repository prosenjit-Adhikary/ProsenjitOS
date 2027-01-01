#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include "process.h"
#include "rootfs.h"
#include "thread.h"
#include "vfs.h"
#include <string.h>

static struct pros_process parent_process;
static struct pros_vfs_mount rootfs_test_mount;
static struct pros_vfs_vnode rootfs_test_root;
/* The synthetic published root must satisfy the same non-NULL provider-ops
 * invariant as a real initialized VFS vnode; this lifetime test never calls
 * filesystem operations through the table. */
static const struct pros_vfs_vnode_ops rootfs_test_ops = {0};
static _Atomic uint32_t terminate_calls;
static _Atomic uint32_t reap_calls;
static _Atomic uint32_t destroy_calls;
static _Atomic int fail_next_thread_reap;
static _Atomic int fail_vnode_put_countdown;
static _Atomic int fail_next_address_space_destroy;
static _Atomic int fail_next_address_space_reserve;

static _Atomic int claim_result;
static _Atomic int lookup_result;
static struct pros_process *race_parent;
static struct pros_process *race_child;
static uint64_t race_pid;

static void rootfs_test_init(void)
{
    memset(&rootfs_test_mount, 0, sizeof(rootfs_test_mount));
    memset(&rootfs_test_root, 0, sizeof(rootfs_test_root));
    rootfs_test_mount.active = 1u;
    rootfs_test_mount.lifecycle_state = 0x80000000u;
    rootfs_test_mount.root = &rootfs_test_root;
    rootfs_test_root.mount = &rootfs_test_mount;
    rootfs_test_root.ops = &rootfs_test_ops;
    rootfs_test_root.type = PROS_VFS_NODE_DIRECTORY;
    rootfs_test_root.initialized = 1u;
    rootfs_test_root.refcount = 1u;
}

int vfs_vnode_get(struct pros_vfs_vnode *vnode)
{
    uint32_t count;
    if (!vnode || !vnode->initialized)
        return PROS_VFS_EINVAL;
    count = __atomic_load_n(&vnode->refcount, __ATOMIC_ACQUIRE);
    for (;;) {
        if (count == 0u)
            return PROS_VFS_EINVAL;
        if (count == UINT32_MAX)
            return PROS_VFS_EOVERFLOW;
        if (__atomic_compare_exchange_n(&vnode->refcount, &count, count + 1u,
                                        0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
            return PROS_VFS_OK;
    }
}

int vfs_vnode_put(struct pros_vfs_vnode *vnode)
{
    uint32_t count;
    int countdown;
    if (!vnode || !vnode->initialized)
        return PROS_VFS_EINVAL;
    countdown = atomic_load_explicit(&fail_vnode_put_countdown,
                                     memory_order_acquire);
    while (countdown > 0) {
        if (atomic_compare_exchange_weak_explicit(
                &fail_vnode_put_countdown, &countdown, countdown - 1,
                memory_order_acq_rel, memory_order_acquire)) {
            if (countdown == 1)
                return PROS_VFS_EINVAL;
            break;
        }
    }
    count = __atomic_load_n(&vnode->refcount, __ATOMIC_ACQUIRE);
    for (;;) {
        if (count == 0u)
            return PROS_VFS_EINVAL;
        if (__atomic_compare_exchange_n(&vnode->refcount, &count, count - 1u,
                                        0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
            break;
    }
    if (count == 1u)
        vnode->initialized = 0u;
    return PROS_VFS_OK;
}

int pros_rootfs_snapshot_acquire(struct pros_rootfs_snapshot *snapshot)
{
    if (!snapshot || snapshot->active || snapshot->mount || snapshot->root ||
        !rootfs_test_mount.active ||
        vfs_vnode_get(&rootfs_test_root) != PROS_VFS_OK)
        return PROS_ROOTFS_ENOENT;
    snapshot->mount = &rootfs_test_mount;
    snapshot->root = &rootfs_test_root;
    snapshot->generation = 1u;
    snapshot->active = 1u;
    snapshot->reserved = 0u;
    return PROS_ROOTFS_OK;
}

int pros_rootfs_snapshot_release(struct pros_rootfs_snapshot *snapshot)
{
    struct pros_vfs_vnode *root;
    if (!snapshot || snapshot->active != 1u || !snapshot->root)
        return PROS_ROOTFS_EINVAL;
    root = snapshot->root;
    snapshot->active = 0u;
    snapshot->mount = 0;
    snapshot->root = 0;
    snapshot->generation = 0u;
    return vfs_vnode_put(root) == PROS_VFS_OK
        ? PROS_ROOTFS_OK : PROS_ROOTFS_EINVAL;
}

int paging_switch_kernel(void)
{
    return 0;
}

int address_space_create(struct pros_address_space *space)
{
    if (!space)
        return -1;
    space->root = (uint64_t *)(uintptr_t)0x1000u;
    space->owned_pages = 0;
    space->pending_unmaps = 0;
    space->active_cpu_mask = 0u;
    space->destroying = 0u;
    space->user_range_pins = 0u;
    return 0;
}

int address_space_can_reserve_destroy(const struct pros_address_space *space)
{
    return (space && space->root && !space->destroying &&
            !space->active_cpu_mask && !space->user_range_pins) ? 0 : -1;
}

int address_space_destroy_reserve(struct pros_address_space *space)
{
    if (atomic_exchange_explicit(&fail_next_address_space_reserve, 0,
                                 memory_order_acq_rel))
        return -1;
    if (address_space_can_reserve_destroy(space) != 0)
        return -1;
    space->destroying = 1u;
    return 0;
}

int address_space_destroy_reserved(struct pros_address_space *space)
{
    if (!space || !space->root || !space->destroying)
        return -1;
    if (atomic_exchange_explicit(&fail_next_address_space_destroy, 0,
                                 memory_order_acq_rel))
        return -1;
    space->root = 0;
    atomic_fetch_add_explicit(&destroy_calls, 1u, memory_order_relaxed);
    return 0;
}

int address_space_destroy_abort(struct pros_address_space *space)
{
    if (!space || !space->root || !space->destroying)
        return -1;
    space->destroying = 0u;
    return 0;
}

int address_space_destroy(struct pros_address_space *space)
{
    int rc = address_space_destroy_reserve(space);
    if (rc != 0)
        return rc;
    rc = address_space_destroy_reserved(space);
    if (rc != 0)
        (void)address_space_destroy_abort(space);
    return rc;
}

int address_space_can_destroy(const struct pros_address_space *space)
{
    return (space && space->root) ? 0 : -1;
}

/*
 * Host reap tests have no scheduled waiter thread: each synthetic child
 * retains waiter_thread == NULL. Keep the process_wait thread API explicit.
 */
struct pros_thread *thread_current(void)
{
    return 0;
}

int thread_wake(struct pros_thread *thread)
{
    /* No synthetic child installs a waiter thread in this host test. */
    return thread ? -1 : 0;
}

void vfs_exec_snapshot_release(struct pros_vfs_exec_snapshot *snapshot)
{
    /* Spawn-slot snapshots are never created by this direct process API test. */
    if (snapshot && (snapshot->data || snapshot->size))
        __builtin_trap();
}

int thread_process_has_live(const struct pros_process *process)
{
    (void)process;
    return 0;
}

int thread_process_is_current(const struct pros_process *process)
{
    (void)process;
    return 0;
}

int thread_process_reapable(const struct pros_process *process)
{
    (void)process;
    return 1;
}

int thread_terminate_process(struct pros_process *process)
{
    (void)process;
    atomic_fetch_add_explicit(&terminate_calls, 1u, memory_order_relaxed);
    return 0;
}

int thread_reap_process(struct pros_process *process)
{
    (void)process;
    atomic_fetch_add_explicit(&reap_calls, 1u, memory_order_relaxed);
    return atomic_exchange_explicit(&fail_next_thread_reap, 0,
                                    memory_order_acq_rel) ? -1 : 0;
}

int pros_security_monitor_clear(uint64_t pid)
{
    (void)pid;
    return 0;
}

static int wait_for_waiters(uint32_t count)
{
    for (uint64_t budget = 0u; budget < 10000000u; ++budget) {
        if (process_test_registry_lock_waiters() >= count)
            return 0;
        sched_yield();
    }
    return -1;
}

static int setup_parent(void)
{
    if (process_manager_init() != 0 ||
        process_init(&parent_process, 2000u, PROS_SECURITY_SUPER) != 0 ||
        process_set_state(&parent_process, PROS_PROCESS_READY) != 0 ||
        process_register(&parent_process) != 0)
        return -1;
    return 0;
}

static int setup_child(struct pros_process *child, uint64_t pid)
{
    if (process_create(&parent_process, child, pid,
                       PROS_SECURITY_LIMITED) != 0)
        return -1;
    return 0;
}

static void *claim_worker(void *unused)
{
    (void)unused;
    atomic_store_explicit(&claim_result,
                          process_test_reap_claim(race_parent, race_child),
                          memory_order_release);
    return 0;
}

static void *lookup_worker(void *unused)
{
    (void)unused;
    struct pros_process *result = process_lookup_retain(race_pid);
    if (result) {
        (void)object_release(&result->object);
        atomic_store_explicit(&lookup_result, 0, memory_order_release);
    } else {
        atomic_store_explicit(&lookup_result, 1, memory_order_release);
    }
    return 0;
}


struct remote_exit_context {
    struct pros_process *process;
};

static void *remote_cpu_release_worker(void *opaque)
{
    struct remote_exit_context *context = opaque;
    struct pros_process *process = context->process;

    for (uint32_t spins = 0u; spins < 10000000u; ++spins) {
        if (__atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) ==
            PROS_PROCESS_REAP_ACTIVE)
            break;
        sched_yield();
        if (spins == 9999999u)
            return (void *)(uintptr_t)1u;
    }

    if (process_test_set_remote_current(0u, 0) != 0)
        return (void *)(uintptr_t)2u;
    /* Keep one remote CPU pin alive briefly: exit must not publish ZOMBIE. */
    for (uint32_t spins = 0u; spins < 2000u; ++spins)
        sched_yield();
    if (process_state(process) == PROS_PROCESS_ZOMBIE ||
        __atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) !=
            PROS_PROCESS_REAP_ACTIVE)
        return (void *)(uintptr_t)3u;
    if (process_test_set_remote_current(1u, 0) != 0)
        return (void *)(uintptr_t)4u;
    return 0;
}

int main(void)
{
    struct pros_process child_external;
    struct pros_process child_gate;
    struct pros_process child_race;
    struct pros_process child_remote;
    struct pros_process child_timeout;
    struct pros_process root_owner;
    struct pros_process root_child;
    struct pros_process duplicate_storage;
    struct pros_process staged_process;
    struct pros_object staged_object;
    uint64_t staged_handle = PROSENJIT_HANDLE_INVALID;
    struct pros_object root_child_handle_object;
    uint64_t root_child_handle = PROSENJIT_HANDLE_INVALID;
    struct pros_process *retained;
    pthread_t claim_thread;
    pthread_t lookup_thread;
    pthread_t remote_release_thread;
    int32_t observed = -1;

    if (setup_parent() != 0) {
        fprintf(stderr, "process registry setup failed\n");
        return 1;
    }

    /*
     * A registered NEW process may receive only kernel-staged handles. It must
     * remain hidden from PID lookup and normal handle checks until publication.
     */
    if (process_init(&staged_process, 1u, PROS_SECURITY_LIMITED) != 0)
        return 1;
    object_init(&staged_object, PROS_OBJECT_IPC);
    if (process_grant_handle_staged(&staged_process, &staged_object,
                                    PROSENJIT_CAP_READ, &staged_handle) == 0 ||
        staged_handle != PROSENJIT_HANDLE_INVALID ||
        process_register(&staged_process) != 0 ||
        process_grant_handle(&staged_process, &staged_object,
                             PROSENJIT_CAP_READ, &staged_handle) == 0 ||
        staged_handle != PROSENJIT_HANDLE_INVALID ||
        process_grant_handle_staged(&staged_process, &staged_object,
                                    PROSENJIT_CAP_READ | PROSENJIT_CAP_ADMIN,
                                    &staged_handle) == 0 ||
        staged_handle != PROSENJIT_HANDLE_INVALID ||
        process_lookup(1u) != 0 ||
        process_grant_handle_staged(&staged_process, &staged_object,
                                    PROSENJIT_CAP_READ, &staged_handle) != 0 ||
        staged_handle == PROSENJIT_HANDLE_INVALID ||
        process_lookup(1u) != 0 ||
        process_check_handle(&staged_process, staged_handle,
                             PROSENJIT_CAP_READ, PROS_OBJECT_IPC) == 0) {
        fprintf(stderr, "staged NEW-process handle grant/visibility checks failed\n");
        return 1;
    }
    if (process_set_state(&staged_process, PROS_PROCESS_READY) != 0 ||
        process_lookup(1u) != &staged_process ||
        process_check_handle(&staged_process, staged_handle,
                             PROSENJIT_CAP_READ, PROS_OBJECT_IPC) != 0 ||
        process_close_handle(&staged_process, staged_handle) != 0 ||
        handle_table_close_all(&staged_process.handles) != 0 ||
        process_set_state(&staged_process, PROS_PROCESS_DEAD) != 0 ||
        address_space_destroy(&staged_process.address_space) != 0 ||
        process_unregister(&staged_process) != 0 ||
        object_release(&staged_object) != 0) {
        fprintf(stderr, "staged NEW-process handle publication/cleanup failed\n");
        return 1;
    }

    /* Published native root ownership survives exit until the child is reaped. */
    rootfs_test_init();
    if (process_create(&parent_process, &root_owner, 2006u,
                       PROS_SECURITY_LIMITED) != 0 ||
        process_attach_published_root(&root_owner) != 0 ||
        root_owner.root_mount != &rootfs_test_mount ||
        root_owner.root_vnode != &rootfs_test_root ||
        root_owner.cwd_vnode != &rootfs_test_root ||
        rootfs_test_root.refcount != 3u) {
        fprintf(stderr, "published root attach/ownership failed\\n");
        return 1;
    }
    if (process_attach_published_root(&root_owner) == 0 ||
        rootfs_test_root.refcount != 3u) {
        fprintf(stderr, "duplicate process-root attach leaked vnode references\\n");
        return 1;
    }
    {
        struct pros_vfs_mount *mount = 0;
        struct pros_vfs_vnode *root = 0;
        struct pros_vfs_vnode *cwd = 0;
        if (process_vfs_context_acquire(&root_owner, &mount, &root, &cwd) != 0 ||
            mount != &rootfs_test_mount || root != &rootfs_test_root ||
            cwd != &rootfs_test_root || rootfs_test_root.refcount != 5u ||
            vfs_vnode_put(cwd) != PROS_VFS_OK ||
            vfs_vnode_put(root) != PROS_VFS_OK ||
            rootfs_test_root.refcount != 3u) {
            fprintf(stderr, "owned process VFS context acquisition failed\\n");
            return 1;
        }
    }
    if (process_create(&root_owner, &root_child, 2007u,
                       PROS_SECURITY_LIMITED) != 0 ||
        root_child.root_mount != &rootfs_test_mount ||
        root_child.root_vnode != &rootfs_test_root ||
        root_child.cwd_vnode != &rootfs_test_root ||
        rootfs_test_root.refcount != 5u ||
        process_exit(&root_child, 71) != 0 ||
        process_state(&root_child) != PROS_PROCESS_ZOMBIE ||
        rootfs_test_root.refcount != 5u ||
        process_vfs_context_acquire(&root_child,
            &(struct pros_vfs_mount *){0},
            &(struct pros_vfs_vnode *){0},
            &(struct pros_vfs_vnode *){0}) == 0) {
        fprintf(stderr, "child root inheritance/zombie pre-reap failed\\n");
        return 1;
    }
    /*
     * Corrupt handle ownership must be rejected before thread/VFS teardown.
     * Restore the synthetic reference count and let the later wait close it.
     */
    object_init(&root_child_handle_object, PROS_OBJECT_FILE);
    root_child_handle = handle_alloc(&root_child.handles,
                                     &root_child_handle_object,
                                     PROSENJIT_CAP_READ);
    uint64_t root_child_second_handle =
        handle_alloc(&root_child.handles, &root_child_handle_object,
                     PROSENJIT_CAP_READ);
    if (root_child_handle == PROSENJIT_HANDLE_INVALID ||
        root_child_second_handle == PROSENJIT_HANDLE_INVALID ||
        __atomic_load_n(&root_child_handle_object.refcount,
                        __ATOMIC_ACQUIRE) != 3u)
        return 1;
    /* Two table slots claim two references; refcount=1 must fail preflight. */
    __atomic_store_n(&root_child_handle_object.refcount, 1u, __ATOMIC_RELEASE);
    if (process_wait(&root_owner, 2007u, &observed) != -3 ||
        process_state(&root_child) != PROS_PROCESS_ZOMBIE ||
        __atomic_load_n(&root_child.address_space_reap_reserved,
                        __ATOMIC_ACQUIRE) != 0u ||
        root_child.root_vnode != &rootfs_test_root ||
        root_child.cwd_vnode != &rootfs_test_root ||
        root_child.address_space.root == 0 ||
        rootfs_test_root.refcount != 5u) {
        fprintf(stderr, "corrupt handle preflight released process resources\\n");
        return 1;
    }
    __atomic_store_n(&root_child_handle_object.refcount, 3u, __ATOMIC_RELEASE);

    /* A vnode pair without its owning mount is invalid before any release. */
    struct pros_vfs_mount *saved_root_mount = root_child.root_mount;
    root_child.root_mount = 0;
    if (process_wait(&root_owner, 2007u, &observed) != -3 ||
        process_state(&root_child) != PROS_PROCESS_ZOMBIE ||
        root_child.root_vnode != &rootfs_test_root ||
        root_child.cwd_vnode != &rootfs_test_root ||
        rootfs_test_root.refcount != 5u) {
        fprintf(stderr, "missing root mount preflight released resources\\n");
        return 1;
    }
    root_child.root_mount = saved_root_mount;

    /* root_vnode == cwd_vnode owns two references, not merely one. */
    uint32_t saved_root_refs = __atomic_load_n(&rootfs_test_root.refcount,
                                               __ATOMIC_ACQUIRE);
    __atomic_store_n(&rootfs_test_root.refcount, 1u, __ATOMIC_RELEASE);
    if (process_wait(&root_owner, 2007u, &observed) != -3 ||
        process_state(&root_child) != PROS_PROCESS_ZOMBIE ||
        __atomic_load_n(&root_child.address_space_reap_reserved,
                        __ATOMIC_ACQUIRE) != 0u ||
        root_child.root_vnode != &rootfs_test_root ||
        root_child.cwd_vnode != &rootfs_test_root ||
        !rootfs_test_root.initialized ||
        root_child.address_space.root == 0) {
        fprintf(stderr, "aliased root/cwd reference preflight failed\\n");
        return 1;
    }
    __atomic_store_n(&rootfs_test_root.refcount, saved_root_refs,
                     __ATOMIC_RELEASE);

    {
        /* A reservation race must not release handles or process VFS refs. */
        atomic_store_explicit(&fail_next_address_space_reserve, 1,
                              memory_order_release);
        int wait_rc = process_wait(&root_owner, 2007u, &observed);
        if (wait_rc != -3 || observed != -1 ||
            process_state(&root_child) != PROS_PROCESS_ZOMBIE ||
            __atomic_load_n(&root_child.address_space_reap_reserved,
                            __ATOMIC_ACQUIRE) != 0u ||
            root_child.root_vnode != &rootfs_test_root ||
            root_child.cwd_vnode != &rootfs_test_root ||
            root_child.address_space.root == 0 ||
            rootfs_test_root.refcount != 5u) {
            fprintf(stderr, "failed destroy reservation released process resources\\n");
            return 1;
        }
    }
    {
        /*
         * Fail the second vnode put: cwd release succeeds, root release fails.
         * The next wait must accept the intentional partial vnode state and
         * resume under the still-held address-space destroy reservation.
         */
        atomic_store_explicit(&fail_vnode_put_countdown, 2,
                              memory_order_release);
        int wait_rc = process_wait(&root_owner, 2007u, &observed);
        if (wait_rc != -4 || observed != -1 ||
            process_state(&root_child) != PROS_PROCESS_ZOMBIE ||
            __atomic_load_n(&root_child.address_space_reap_reserved,
                            __ATOMIC_ACQUIRE) != 1u ||
            root_child.root_vnode != &rootfs_test_root ||
            root_child.cwd_vnode != 0 ||
            root_child.address_space.root == 0 ||
            rootfs_test_root.refcount != 4u) {
            fprintf(stderr, "partial vnode release did not retain retry state\\n");
            return 1;
        }
        atomic_store_explicit(&fail_next_address_space_destroy, 1,
                              memory_order_release);
        wait_rc = process_wait(&root_owner, 2007u, &observed);
        if (wait_rc != -4 || observed != -1 ||
            process_state(&root_child) != PROS_PROCESS_ZOMBIE ||
            __atomic_load_n(&root_child.address_space_reap_reserved,
                            __ATOMIC_ACQUIRE) != 1u ||
            __atomic_load_n(&root_child.reap_resources_released,
                            __ATOMIC_ACQUIRE) != 0u ||
            root_child.root_vnode || root_child.cwd_vnode ||
            root_child.root_mount ||
            root_child.address_space.root == 0 ||
            rootfs_test_root.refcount != 3u) {
            fprintf(stderr, "destroy failure did not retain retryable process state\\n");
            return 1;
        }
        wait_rc = process_wait(&root_owner, 2007u, &observed);
        if (wait_rc != 0 || observed != 71 ||
            rootfs_test_root.refcount != 3u ||
            root_child.address_space_reap_reserved != 0u ||
            root_child.reap_resources_released != 1u ||
            __atomic_load_n(&root_child_handle_object.refcount,
                            __ATOMIC_ACQUIRE) != 1u ||
            object_release(&root_child_handle_object) != 0) {
            fprintf(stderr,
                "child root reap retry failed: wait=%d exit=%d refs=%u state=%u reap=%u root=%p cwd=%p as=%p\\n",
                wait_rc, observed, rootfs_test_root.refcount,
                process_state(&root_child),
                __atomic_load_n(&root_child.reaping, __ATOMIC_ACQUIRE),
                (void *)root_child.root_vnode, (void *)root_child.cwd_vnode,
                (void *)root_child.address_space.root);
            return 1;
        }
    }
    if (process_exit(&root_owner, 72) != 0 ||
        process_state(&root_owner) != PROS_PROCESS_ZOMBIE ||
        rootfs_test_root.refcount != 3u ||
        process_wait(&parent_process, 2006u, &observed) != 0 || observed != 72 ||
        rootfs_test_root.refcount != 1u ||
        root_owner.root_mount || root_owner.root_vnode || root_owner.cwd_vnode) {
        fprintf(stderr, "process root/cwd teardown on reap failed\\n");
        return 1;
    }

    /* The CPU-current slot and explicit current lookup each own a reference. */
    process_set_current(&parent_process);
    retained = process_current_retain();
    if (!retained || retained != &parent_process ||
        __atomic_load_n(&parent_process.object.refcount, __ATOMIC_ACQUIRE) != 3u) {
        fprintf(stderr, "current-process pin accounting failed\n");
        return 1;
    }
    (void)object_release(&retained->object);
    process_set_current(0);
    if (__atomic_load_n(&parent_process.object.refcount, __ATOMIC_ACQUIRE) != 1u) {
        fprintf(stderr, "current-process pin was not retired\n");
        return 1;
    }

    /*
     * Two remote AP slots own the child address space while the BSP runs the
     * parent. process_exit must close admission, terminate its threads, and
     * wait for both remote CPU references rather than rejecting multi-CPU use.
     */
    if (setup_child(&child_remote, 2004u) != 0)
        return 1;
    process_set_current(&child_remote);
    if (process_test_set_remote_current(0u, &child_remote) != 0 ||
        process_test_set_remote_current(1u, &child_remote) != 0 ||
        __atomic_load_n(&child_remote.object.refcount, __ATOMIC_ACQUIRE) != 4u)
        return 1;
    process_set_current(&parent_process);
    if (process_current() != &parent_process ||
        __atomic_load_n(&child_remote.object.refcount, __ATOMIC_ACQUIRE) != 3u)
        return 1;

    struct remote_exit_context remote_context = { .process = &child_remote };
    void *remote_worker_result = 0;
    if (pthread_create(&remote_release_thread, 0,
                       remote_cpu_release_worker, &remote_context) != 0)
        return 1;
    int remote_exit_rc = process_exit(&child_remote, 99);
    int remote_join_rc = pthread_join(remote_release_thread, &remote_worker_result);
    if (remote_exit_rc != 0 || remote_join_rc != 0 ||
        remote_worker_result != 0 ||
        process_state(&child_remote) != PROS_PROCESS_ZOMBIE ||
        __atomic_load_n(&child_remote.reaping, __ATOMIC_ACQUIRE) !=
            PROS_PROCESS_REAP_IDLE ||
        __atomic_load_n(&child_remote.object.refcount, __ATOMIC_ACQUIRE) != 1u) {
        fprintf(stderr, "multi-CPU process exit did not wait for AP quiescence\n");
        return 1;
    }
    observed = -1;
    if (process_wait(&parent_process, 2004u, &observed) != 0 ||
        observed != 99 || child_remote.address_space.root != 0) {
        fprintf(stderr, "process reap after remote CPU release failed\n");
        return 1;
    }

    /*
     * A bounded timeout must leave the process non-runnable and explicitly
     * retryable. Once the last remote CPU drops its reference, a later exit
     * request resumes teardown without losing or double-releasing ownership.
     */
    if (setup_child(&child_timeout, 2005u) != 0 ||
        process_test_set_remote_current(2u, &child_timeout) != 0)
        return 1;
    if (process_exit(&child_timeout, 100) == 0 ||
        process_state(&child_timeout) != PROS_PROCESS_READY ||
        __atomic_load_n(&child_timeout.reaping, __ATOMIC_ACQUIRE) !=
            PROS_PROCESS_REAP_RETRYABLE ||
        __atomic_load_n(&child_timeout.object.refcount, __ATOMIC_ACQUIRE) != 2u) {
        fprintf(stderr, "timed-out process exit did not remain retryably quarantined\n");
        return 1;
    }
    if (process_test_set_remote_current(2u, 0) != 0 ||
        process_exit(&child_timeout, 100) != 0 ||
        process_state(&child_timeout) != PROS_PROCESS_ZOMBIE ||
        __atomic_load_n(&child_timeout.reaping, __ATOMIC_ACQUIRE) !=
            PROS_PROCESS_REAP_IDLE ||
        process_wait(&parent_process, 2005u, &observed) != 0 ||
        observed != 100 || child_timeout.address_space.root != 0) {
        fprintf(stderr, "retry after remote CPU quiescence timeout failed\n");
        return 1;
    }

    if (process_current() != &parent_process ||
        __atomic_load_n(&parent_process.object.refcount, __ATOMIC_ACQUIRE) != 2u)
        return 1;

    /*
     * Duplicate creation must be rejected before process_init() touches
     * caller storage. A live registry node must retain its parent, PID,
     * address space and ownership reference after the rejected attempt.
     */
    if (setup_child(&child_external, 2001u) != 0)
        return 1;
    uintptr_t child_root = (uintptr_t)child_external.address_space.root;
    if (process_create(&parent_process, &child_external, 2001u,
                       PROS_SECURITY_LIMITED) == 0 ||
        child_external.pid != 2001u ||
        child_external.parent != &parent_process ||
        child_external.parent_pid != parent_process.pid ||
        (uintptr_t)child_external.address_space.root != child_root ||
        __atomic_load_n(&child_external.object.type, __ATOMIC_ACQUIRE) !=
            PROS_OBJECT_PROCESS ||
        __atomic_load_n(&child_external.object.refcount, __ATOMIC_ACQUIRE) != 1u ||
        process_lookup(2001u) != &child_external) {
        fprintf(stderr, "duplicate live-storage create damaged registry node\\n");
        return 1;
    }

    memset(&duplicate_storage, 0, sizeof(duplicate_storage));
    duplicate_storage.pid = 0xBAD0u;
    duplicate_storage.object.type = PROS_OBJECT_NONE;
    duplicate_storage.object.refcount = 0x55u;
    duplicate_storage.address_space.root = (uint64_t *)(uintptr_t)0x3000u;
    if (process_create(&parent_process, &duplicate_storage, 2001u,
                       PROS_SECURITY_LIMITED) == 0 ||
        duplicate_storage.pid != 0xBAD0u ||
        duplicate_storage.object.type != PROS_OBJECT_NONE ||
        duplicate_storage.object.refcount != 0x55u ||
        duplicate_storage.address_space.root != (uint64_t *)(uintptr_t)0x3000u) {
        fprintf(stderr, "duplicate PID create modified caller storage\\n");
        return 1;
    }

    if (process_exit(&child_external, 42) != 0)
        return 1;
    observed = -1;
    retained = process_lookup_retain(2001u);
    if (!retained || process_wait(&parent_process, 2001u, &observed) != -3 ||
        observed != -1) {
        fprintf(stderr, "external retained lookup did not block reap\\n");
        return 1;
    }
    (void)object_release(&retained->object);
    if (process_wait(&parent_process, 2001u, &observed) != 0 ||
        observed != 42 || process_lookup_retain(2001u) != 0) {
        fprintf(stderr, "retry after external pin release failed\n");
        return 1;
    }

    /*
     * An in-flight process-thread attachment holds an object pin. Exit must
     * refuse to seal/reap while that pin exists; the attachment may then
     * commit, release its temporary pin, and exit can safely proceed.
     */
    if (setup_child(&child_gate, 2002u) != 0 ||
        process_thread_attach_begin(&child_gate) != 0)
        return 1;
    if (process_exit(&child_gate, 77) == 0) {
        fprintf(stderr, "process exit raced an in-flight thread attachment\\n");
        return 1;
    }
    uint64_t attach_flags = 0u;
    if (process_thread_attach_lock(&child_gate, &attach_flags) != 0) {
        fprintf(stderr, "thread attach commit failed without competing reap\\n");
        return 1;
    }
    process_thread_attach_unlock(attach_flags);
    (void)object_release(&child_gate.object);
    if (process_exit(&child_gate, 77) != 0) {
        fprintf(stderr, "process exit failed after attachment released its pin\\n");
        return 1;
    }
    /*
     * A failed thread-stack reap preflight must happen before handle/address
     * space destruction. The ZOMBIE remains intact and a later wait retries.
     */
    uintptr_t child_gate_root = (uintptr_t)child_gate.address_space.root;
    atomic_store_explicit(&fail_next_thread_reap, 1, memory_order_release);
    observed = -1;
    if (process_wait(&parent_process, 2002u, &observed) != -3 ||
        observed != -1 ||
        process_state(&child_gate) != PROS_PROCESS_ZOMBIE ||
        __atomic_load_n(&child_gate.reaping, __ATOMIC_ACQUIRE) != 0u ||
        (uintptr_t)child_gate.address_space.root != child_gate_root ||
        __atomic_load_n(&child_gate.object.refcount, __ATOMIC_ACQUIRE) != 1u) {
        fprintf(stderr, "failed thread reap changed zombie resources or ownership\n");
        return 1;
    }
    observed = -1;
    if (process_wait(&parent_process, 2002u, &observed) != 0 ||
        observed != 77)
        return 1;

    /*
     * Ticket order is deterministic: the claim waiter is queued first and
     * must publish reaping before the later retained lookup can enter.
     */
    if (setup_child(&child_race, 2003u) != 0 ||
        process_exit(&child_race, 88) != 0)
        return 1;
    retained = process_lookup_retain(2003u);
    if (!retained)
        return 1;
    race_parent = &parent_process;
    race_child = &child_race;
    race_pid = 2003u;
    atomic_store(&claim_result, -99);
    atomic_store(&lookup_result, -99);

    uint64_t registry_flags = process_test_registry_lock();
    /* The held owner ticket is included in next-owner, so wait for 2/3. */
    if (pthread_create(&claim_thread, 0, claim_worker, 0) != 0 ||
        wait_for_waiters(2u) != 0 ||
        pthread_create(&lookup_thread, 0, lookup_worker, 0) != 0 ||
        wait_for_waiters(3u) != 0) {
        process_test_registry_unlock(registry_flags);
        fprintf(stderr, "registry race worker admission failed\n");
        return 1;
    }
    process_test_registry_unlock(registry_flags);

    int claim_join_rc = pthread_join(claim_thread, 0);
    int lookup_join_rc = pthread_join(lookup_thread, 0);
    int observed_claim = atomic_load_explicit(&claim_result, memory_order_acquire);
    int observed_lookup = atomic_load_explicit(&lookup_result, memory_order_acquire);
    if (claim_join_rc != 0 || lookup_join_rc != 0 ||
        observed_claim != 0 || observed_lookup != 1) {
        fprintf(stderr,
                "registry race results: claim_join=%d lookup_join=%d claim=%d lookup=%d refs=%u state=%u reaping=%u parent_state=%u\\n",
                claim_join_rc, lookup_join_rc, observed_claim, observed_lookup,
                __atomic_load_n(&child_race.object.refcount, __ATOMIC_ACQUIRE),
                __atomic_load_n(&child_race.state, __ATOMIC_ACQUIRE),
                __atomic_load_n(&child_race.reaping, __ATOMIC_ACQUIRE),
                __atomic_load_n(&parent_process.state, __ATOMIC_ACQUIRE));
        return 1;
    }
    process_test_reap_unclaim(&child_race);
    (void)object_release(&retained->object);
    observed = -1;
    if (process_wait(&parent_process, 2003u, &observed) != 0 ||
        observed != 88)
        return 1;

    /* Retire the BSP current-process pin before final registry unlink. */
    process_set_current(0);
    if (process_current() != 0 ||
        __atomic_load_n(&parent_process.object.refcount, __ATOMIC_ACQUIRE) != 1u)
        return 1;

    /* No child remains; release all process resources before final unlink. */
    if (handle_table_close_all(&parent_process.handles) != 0 ||
        address_space_destroy(&parent_process.address_space) != 0 ||
        process_set_state(&parent_process, PROS_PROCESS_DEAD) != 0 ||
        process_unregister(&parent_process) != 0)
        return 1;

    /* Includes one extra staged-root process unregister/address-space teardown. */
    if (atomic_load_explicit(&terminate_calls, memory_order_acquire) != 8u ||
        atomic_load_explicit(&reap_calls, memory_order_acquire) != 13u ||
        atomic_load_explicit(&destroy_calls, memory_order_acquire) != 9u) {
        fprintf(stderr, "resource teardown accounting mismatch\n");
        return 1;
    }

    printf("process registry/reap admission tests passed\n");
    return 0;
}
