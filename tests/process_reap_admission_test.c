#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include "process.h"
#include "abi/syscall.h"
#include "thread.h"
#include "rootfs.h"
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
static _Atomic int fail_vnode_put_after_successes = -1;
static _Atomic int fail_next_address_space_destroy;
static struct pros_thread *host_current_thread;
static _Atomic uint32_t child_wait_wake_calls;
static struct pros_thread *child_wait_last_woken;

/*
 * This host target links process.c without the production scheduler. These
 * narrow stubs model only the state transitions needed by the process-wait
 * admission tests; scheduler policy and queue behavior remain production code.
 */
struct pros_thread *thread_current(void)
{
    return host_current_thread;
}

int thread_block(void *wait_channel)
{
    if (!host_current_thread || !wait_channel ||
        __atomic_load_n(&host_current_thread->state, __ATOMIC_ACQUIRE) !=
            PROS_THREAD_RUNNING || host_current_thread->wait_channel)
        return -1;
    host_current_thread->wait_channel = wait_channel;
    __atomic_store_n(&host_current_thread->state, PROS_THREAD_BLOCKED,
                     __ATOMIC_RELEASE);
    return 0;
}

int thread_block_current(void)
{
    if (!host_current_thread ||
        __atomic_load_n(&host_current_thread->state, __ATOMIC_ACQUIRE) !=
            PROS_THREAD_RUNNING)
        return -1;
    __atomic_store_n(&host_current_thread->state, PROS_THREAD_BLOCKED,
                     __ATOMIC_RELEASE);
    return 0;
}

int thread_unblock_current(void)
{
    if (!host_current_thread ||
        __atomic_load_n(&host_current_thread->state, __ATOMIC_ACQUIRE) !=
            PROS_THREAD_BLOCKED)
        return -1;
    __atomic_store_n(&host_current_thread->state, PROS_THREAD_RUNNING,
                     __ATOMIC_RELEASE);
    return 0;
}

int thread_wake(struct pros_thread *thread)
{
    if (!thread)
        return -1;
    child_wait_last_woken = thread;
    atomic_fetch_add_explicit(&child_wait_wake_calls, 1u, memory_order_relaxed);
    return 0;
}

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
    if (!vnode || !vnode->initialized)
        return PROS_VFS_EINVAL;
    int fail_after = atomic_load_explicit(&fail_vnode_put_after_successes,
                                             memory_order_acquire);
    if (fail_after >= 0) {
        if (fail_after == 0) {
            atomic_store_explicit(&fail_vnode_put_after_successes, -1,
                                  memory_order_release);
            return PROS_VFS_EIO;
        }
        atomic_fetch_sub_explicit(&fail_vnode_put_after_successes, 1,
                                  memory_order_acq_rel);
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
    return 0;
}

int address_space_destroy(struct pros_address_space *space)
{
    if (!space || !space->root)
        return -1;
    if (atomic_exchange_explicit(&fail_next_address_space_destroy, 0,
                                 memory_order_acq_rel))
        return -1;
    space->pending_unmaps = 0;
    space->root = 0;
    atomic_fetch_add_explicit(&destroy_calls, 1u, memory_order_relaxed);
    return 0;
}

int address_space_can_destroy(const struct pros_address_space *space)
{
    return (space && space->root && !space->pending_unmaps) ? 0 : -1;
}

int address_space_can_reap(const struct pros_address_space *space)
{
    /* Pending TLB records are drained by address_space_destroy(). */
    return (space && space->root) ? 0 : -1;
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


static struct pros_process *exec_claim_target;
static _Atomic uint32_t exec_claim_successes;
static _Atomic uint32_t exec_claim_failures;
static _Atomic int exec_unload_result;
static _Atomic int exec_exit_result;
static int exec_exit_code;

static void *exec_claim_worker(void *unused)
{
    (void)unused;
    if (process_exec_user_claim(exec_claim_target) == 0)
        atomic_fetch_add_explicit(&exec_claim_successes, 1u, memory_order_relaxed);
    else
        atomic_fetch_add_explicit(&exec_claim_failures, 1u, memory_order_relaxed);
    return 0;
}

static void *exec_unload_worker(void *unused)
{
    (void)unused;
    atomic_store_explicit(&exec_unload_result,
        process_exec_unload_begin(exec_claim_target), memory_order_release);
    return 0;
}

static void *exec_exit_worker(void *unused)
{
    (void)unused;
    atomic_store_explicit(&exec_exit_result,
        process_exit(exec_claim_target, exec_exit_code), memory_order_release);
    return 0;
}

static int run_exec_ordered_pair(struct pros_process *target,
                                 void *(*first_worker)(void *),
                                 void *(*second_worker)(void *))
{
    pthread_t first, second;
    int first_created = 0, second_created = 0, rc = -1;
    uint64_t flags;
    exec_claim_target = target;
    flags = process_test_registry_lock();
    if (pthread_create(&first, 0, first_worker, 0) != 0)
        goto out;
    first_created = 1;
    if (wait_for_waiters(2u) != 0)
        goto out;
    if (pthread_create(&second, 0, second_worker, 0) != 0)
        goto out;
    second_created = 1;
    if (wait_for_waiters(3u) != 0)
        goto out;
    rc = 0;
out:
    process_test_registry_unlock(flags);
    if (first_created && pthread_join(first, 0) != 0) rc = -1;
    if (second_created && pthread_join(second, 0) != 0) rc = -1;
    return rc;
}

static int exercise_user_attach_gate(struct pros_process *process)
{
    uint64_t flags = 0u;
    if (process_thread_attach_begin_user(process) != 0)
        return -1;
    if (process_thread_attach_lock_user(process, &flags) != 0) {
        (void)object_release(&process->object);
        return -1;
    }
    process_thread_attach_unlock(flags);
    return object_release(&process->object);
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


struct root_context_race {
    struct pros_process *process;
    _Atomic uint32_t *ready;
    _Atomic int *release;
    _Atomic uint32_t *errors;
};

static void *root_context_race_worker(void *opaque)
{
    struct root_context_race *race = opaque;
    struct pros_vfs_mount *mount = 0;
    struct pros_vfs_vnode *root = 0;
    struct pros_vfs_vnode *cwd = 0;

    int acquired =
        process_vfs_context_acquire(race->process, &mount, &root, &cwd) == 0;
    if (!acquired || mount != &rootfs_test_mount ||
        root != &rootfs_test_root || cwd != &rootfs_test_root) {
        atomic_fetch_add_explicit(race->errors, 1u, memory_order_relaxed);
        if (acquired) {
            if (cwd) (void)vfs_vnode_put(cwd);
            if (root) (void)vfs_vnode_put(root);
        }
        acquired = 0;
    }

    /* Always join the barrier, including on an acquisition failure. */
    atomic_fetch_add_explicit(race->ready, 1u, memory_order_release);
    while (!atomic_load_explicit(race->release, memory_order_acquire))
        sched_yield();

    if (acquired) {
        /* Once exit closes admission, no new process-rooted context may issue. */
        {
            struct pros_vfs_mount *new_mount = 0;
            struct pros_vfs_vnode *new_root = 0;
            struct pros_vfs_vnode *new_cwd = 0;
            if (process_vfs_context_acquire(race->process, &new_mount,
                                            &new_root, &new_cwd) == 0) {
                atomic_fetch_add_explicit(race->errors, 1u, memory_order_relaxed);
                if (new_cwd) (void)vfs_vnode_put(new_cwd);
                if (new_root) (void)vfs_vnode_put(new_root);
            }
        }
        if (vfs_vnode_put(cwd) != PROS_VFS_OK ||
            vfs_vnode_put(root) != PROS_VFS_OK)
            atomic_fetch_add_explicit(race->errors, 1u, memory_order_relaxed);
    }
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
    struct pros_process root_race_owner;
    struct pros_process root_race_child;
    struct pros_process *retained;
    pthread_t claim_thread;
    pthread_t lookup_thread;
    pthread_t remote_release_thread;
    int32_t observed = -1;

    if (setup_parent() != 0) {
        fprintf(stderr, "process registry setup failed\n");
        return 1;
    }

    /* Runtime WAIT admission: validate caller identity, policy, exclusive
     * waiter ownership, child completion detachment and wake delivery. */
    {
        struct pros_process child_wait;
        struct pros_thread waiter = {0};
        struct pros_thread competing_waiter = {0};
        uint64_t saved_policy = parent_process.syscall_policy;
        uint8_t blocked = 0u;
        int32_t wait_exit = -1;

        if (setup_child(&child_wait, 2010u) != 0)
            return 1;
        process_set_current(&parent_process);
        waiter.process = &parent_process;
        atomic_store_explicit(&waiter.state, PROS_THREAD_RUNNING,
                              memory_order_release);
        host_current_thread = &waiter;

        parent_process.syscall_policy &=
            ~PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_PROCESS_WAIT);
        if (process_wait_block_current(&parent_process, 2010u, &waiter,
                                       &wait_exit, &blocked) == 0 || blocked != 0u)
            return 1;
        parent_process.syscall_policy = saved_policy |
            PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_PROCESS_WAIT);

        waiter.blocked_object = (struct pros_object *)(uintptr_t)0x1u;
        if (process_wait_block_current(&parent_process, 2010u, &waiter,
                                       &wait_exit, &blocked) == 0 ||
            child_wait.waiter_thread != 0)
            return 1;
        waiter.blocked_object = 0;

        competing_waiter.process = &parent_process;
        atomic_store_explicit(&competing_waiter.state, PROS_THREAD_RUNNING,
                              memory_order_release);

        if (process_wait_block_current(&parent_process, 2010u, &waiter,
                                       &wait_exit, &blocked) != 0 ||
            blocked != 1u || child_wait.waiter_thread != &waiter ||
            waiter.blocked_syscall != PROSENJIT_SYS_PROCESS_WAIT ||
            atomic_load_explicit(&waiter.blocked_wait_kind,
                                 memory_order_acquire) != PROS_THREAD_WAIT_CHILD ||
            waiter.wait_channel != &child_wait ||
            atomic_load_explicit(&waiter.state, memory_order_acquire) !=
                PROS_THREAD_BLOCKED)
            return 1;

        blocked = 0u;
        host_current_thread = &competing_waiter;
        if (process_wait_block_current(&parent_process, 2010u,
                                       &competing_waiter, &wait_exit,
                                       &blocked) == 0 ||
            blocked != 0u || child_wait.waiter_thread != &waiter)
            return 1;
        host_current_thread = &waiter;

        blocked = 0u;
        if (process_wait_block_current(&parent_process, 2010u, &waiter,
                                       &wait_exit, &blocked) == 0 ||
            blocked != 0u || child_wait.waiter_thread != &waiter)
            return 1;

        atomic_store_explicit(&child_wait_wake_calls, 0u, memory_order_release);
        child_wait_last_woken = 0;
        if (process_exit(&child_wait, 75) != 0 ||
            process_state(&child_wait) != PROS_PROCESS_ZOMBIE ||
            child_wait.waiter_thread != 0 ||
            atomic_load_explicit(&child_wait_wake_calls, memory_order_acquire) != 1u ||
            child_wait_last_woken != &waiter)
            return 1;
        if (process_wait(&parent_process, 2010u, &wait_exit) != 0 ||
            wait_exit != 75)
            return 1;

        /*
         * An invalid scheduler frame can cancel a blocked WAIT caller. Its
         * process pointer must not remain in the generic wait_channel field,
         * otherwise the dead thread can never pass thread_reap_process().
         */
        {
            struct pros_process cancelled_child;
            struct pros_thread cancelled_waiter = {0};
            cancelled_waiter.process = &parent_process;
            atomic_store_explicit(&cancelled_waiter.state, PROS_THREAD_RUNNING,
                                  memory_order_release);
            host_current_thread = &cancelled_waiter;
            blocked = 0u;
            if (process_create(&parent_process, &cancelled_child, 2015u,
                               PROS_SECURITY_LIMITED) != 0 ||
                process_wait_block_current(&parent_process, 2015u,
                    &cancelled_waiter, &wait_exit, &blocked) != 0 ||
                blocked != 1u || cancelled_child.waiter_thread !=
                    &cancelled_waiter ||
                cancelled_waiter.wait_channel != &cancelled_child)
                return 1;
            process_cancel_child_wait(&cancelled_waiter);
            if (cancelled_child.waiter_thread || cancelled_waiter.wait_channel ||
                atomic_load_explicit(&cancelled_waiter.blocked_wait_kind,
                                     memory_order_acquire) !=
                    PROS_THREAD_WAIT_NONE ||
                atomic_load_explicit(&cancelled_waiter.wait_wake_pending,
                                     memory_order_acquire) != 0u)
                return 1;
            cancelled_waiter.blocked_syscall = 0u;
            atomic_store_explicit(&cancelled_waiter.state, PROS_THREAD_DEAD,
                                  memory_order_release);
            if (process_exit(&cancelled_child, 76) != 0 ||
                process_wait(&parent_process, 2015u, &wait_exit) != 0 ||
                wait_exit != 76)
                return 1;
        }

        host_current_thread = 0;
        process_set_current(0);
    }

    /* Runtime TERMINATE and EXIT exercise the bounded worker queue, including
     * duplicate admission and queue-full rollback without losing process state. */
    {
        struct pros_process child_terminate;
        struct pros_process child_terminate_full;
        struct pros_process child_user_exit;
        struct pros_process child_user_exit_full;
        struct pros_process *queued_process = 0;
        struct pros_thread user_exit_thread = {0};
        struct pros_thread failed_exit_thread = {0};
        int32_t queued_code = 0;
        uint32_t queued = 0u;

        process_test_exit_worker_enable();
        parent_process.syscall_policy |=
            PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_PROCESS_TERMINATE) |
            PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_PROCESS_EXIT);
        process_set_current(&parent_process);

        if (setup_child(&child_terminate, 2011u) != 0)
            return 1;
        atomic_store_explicit(&child_terminate.exec_state, PROS_EXEC_SPENT,
                              memory_order_release);
        if (process_terminate_child(&parent_process, 2011u, 76) != 0 ||
            __atomic_load_n(&child_terminate.exit_work_queued,
                            __ATOMIC_ACQUIRE) != 1u ||
            process_terminate_child(&parent_process, 2011u, 77) == 0 ||
            process_test_exit_queue_pop(&queued_process, &queued_code) != 1 ||
            queued_process != &child_terminate || queued_code != 76 ||
            process_test_exit_queue_pop(&queued_process, &queued_code) != 0 ||
            process_exit(&child_terminate, 76) != 0 ||
            __atomic_load_n(&child_terminate.exit_work_queued,
                            __ATOMIC_ACQUIRE) != 0u ||
            process_wait(&parent_process, 2011u, &observed) != 0 || observed != 76)
            return 1;

        if (setup_child(&child_terminate_full, 2012u) != 0)
            return 1;
        atomic_store_explicit(&child_terminate_full.exec_state, PROS_EXEC_SPENT,
                              memory_order_release);
        queued = 0u;
        for (; queued < 17u; ++queued) {
            if (process_test_exit_queue_push(&parent_process,
                    (int32_t)(1000u + queued)) != 0)
                break;
        }
        if (queued != 16u ||
            process_terminate_child(&parent_process, 2012u, 77) != -2 ||
            __atomic_load_n(&child_terminate_full.exit_work_queued,
                            __ATOMIC_ACQUIRE) != 0u)
            return 1;
        for (uint32_t i = 0u; i < queued; ++i) {
            if (process_test_exit_queue_pop(&queued_process, &queued_code) != 1 ||
                queued_process != &parent_process ||
                queued_code != (int32_t)(1000u + i))
                return 1;
        }
        if (process_test_exit_queue_pop(&queued_process, &queued_code) != 0 ||
            process_exit(&child_terminate_full, 77) != 0 ||
            process_wait(&parent_process, 2012u, &observed) != 0 || observed != 77)
            return 1;

        if (setup_child(&child_user_exit, 2013u) != 0)
            return 1;
        atomic_store_explicit(&child_user_exit.exec_state, PROS_EXEC_SPENT,
                              memory_order_release);
        user_exit_thread.process = &child_user_exit;
        atomic_store_explicit(&user_exit_thread.state, PROS_THREAD_RUNNING,
                              memory_order_release);
        host_current_thread = &user_exit_thread;
        process_set_current(&child_user_exit);
        if (process_request_user_exit(&child_user_exit, 78) != 0 ||
            __atomic_load_n(&child_user_exit.exit_work_queued,
                            __ATOMIC_ACQUIRE) != 1u ||
            atomic_load_explicit(&user_exit_thread.state, memory_order_acquire) !=
                PROS_THREAD_BLOCKED ||
            process_test_exit_queue_pop(&queued_process, &queued_code) != 1 ||
            queued_process != &child_user_exit || queued_code != 78 ||
            process_exit(&child_user_exit, queued_code) != 0 ||
            process_wait(&parent_process, 2013u, &observed) != 0 || observed != 78)
            return 1;

        if (setup_child(&child_user_exit_full, 2014u) != 0)
            return 1;
        atomic_store_explicit(&child_user_exit_full.exec_state, PROS_EXEC_SPENT,
                              memory_order_release);
        failed_exit_thread.process = &child_user_exit_full;
        atomic_store_explicit(&failed_exit_thread.state, PROS_THREAD_RUNNING,
                              memory_order_release);
        host_current_thread = &failed_exit_thread;
        process_set_current(&child_user_exit_full);
        queued = 0u;
        for (; queued < 17u; ++queued) {
            if (process_test_exit_queue_push(&parent_process,
                    (int32_t)(2000u + queued)) != 0)
                break;
        }
        if (queued != 16u ||
            process_request_user_exit(&child_user_exit_full, 79) != -2 ||
            __atomic_load_n(&child_user_exit_full.exit_work_queued,
                            __ATOMIC_ACQUIRE) != 0u ||
            atomic_load_explicit(&failed_exit_thread.state, memory_order_acquire) !=
                PROS_THREAD_RUNNING)
            return 1;
        for (uint32_t i = 0u; i < queued; ++i) {
            if (process_test_exit_queue_pop(&queued_process, &queued_code) != 1 ||
                queued_process != &parent_process ||
                queued_code != (int32_t)(2000u + i))
                return 1;
        }
        if (process_test_exit_queue_pop(&queued_process, &queued_code) != 0 ||
            process_exit(&child_user_exit_full, 79) != 0 ||
            process_wait(&parent_process, 2014u, &observed) != 0 || observed != 79)
            return 1;

        host_current_thread = 0;
        process_set_current(0);
    }

    /*
     * Teardown is retryable across each destructive boundary. Fail one vnode
     * put, then the address-space destroy, then the final registry unlink after
     * resources are gone. Every retry must resume without a double put/free.
     */
    rootfs_test_init();
    {
        struct pros_process staged_child;
        uint32_t destroyed_before =
            atomic_load_explicit(&destroy_calls, memory_order_acquire);
        if (process_create(&parent_process, &staged_child, 2030u,
                           PROS_SECURITY_LIMITED) != 0 ||
            process_attach_published_root(&staged_child) != 0)
            return 1;
        staged_child.address_space.pending_unmaps =
            (struct pros_tlb_pending_unmap *)(uintptr_t)0x1234u;
        if (process_exit(&staged_child, 130) != 0)
            return 1;

        atomic_store_explicit(&fail_vnode_put_after_successes, 1, memory_order_release);
        observed = -1;
        if (process_wait(&parent_process, 2030u, &observed) != -4 ||
            observed != -1 ||
            process_state(&staged_child) != PROS_PROCESS_ZOMBIE ||
            !staged_child.root_mount || !staged_child.root_vnode ||
            staged_child.cwd_vnode || !staged_child.address_space.root ||
            !staged_child.address_space.pending_unmaps ||
            rootfs_test_root.refcount != 2u)
            return 1;

        atomic_store_explicit(&fail_next_address_space_destroy, 1,
                              memory_order_release);
        if (process_wait(&parent_process, 2030u, &observed) != -4 ||
            observed != -1 ||
            process_state(&staged_child) != PROS_PROCESS_ZOMBIE ||
            staged_child.root_mount || staged_child.root_vnode ||
            staged_child.cwd_vnode || !staged_child.address_space.root ||
            !staged_child.address_space.pending_unmaps ||
            rootfs_test_root.refcount != 1u)
            return 1;

        process_test_fail_next_unregister();
        if (process_wait(&parent_process, 2030u, &observed) != -5 ||
            observed != -1 ||
            process_state(&staged_child) != PROS_PROCESS_ZOMBIE ||
            staged_child.address_space.root ||
            staged_child.address_space.pending_unmaps ||
            rootfs_test_root.refcount != 1u ||
            atomic_load_explicit(&destroy_calls, memory_order_acquire) !=
                destroyed_before + 1u)
            return 1;

        if (process_wait(&parent_process, 2030u, &observed) != 0 ||
            observed != 130 || process_lookup_retain(2030u) != 0 ||
            rootfs_test_root.refcount != 1u ||
            atomic_load_explicit(&destroy_calls, memory_order_acquire) !=
                destroyed_before + 1u)
            return 1;
    }

    /* Published native root ownership survives exit until the child is reaped. */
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
    {
        int wait_rc = process_wait(&root_owner, 2007u, &observed);
        if (wait_rc != 0 || observed != 71 ||
            rootfs_test_root.refcount != 3u) {
            fprintf(stderr,
                "child root reap failed: wait=%d exit=%d refs=%u state=%u reap=%u root=%p cwd=%p as=%p\\n",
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


    /*
     * Race process exit against retained root/cwd vnode contexts. Existing
     * references must remain valid through zombie publication; admission
     * must reject new contexts after exit closes the process.
     */
    {
        pthread_t workers[4];
        struct root_context_race contexts[4];
        _Atomic uint32_t ready;
        _Atomic uint32_t errors;
        _Atomic int release;
        atomic_init(&ready, 0u);
        atomic_init(&errors, 0u);
        atomic_init(&release, 0);

        if (process_create(&parent_process, &root_race_owner, 2008u,
                           PROS_SECURITY_LIMITED) != 0 ||
            process_attach_published_root(&root_race_owner) != 0 ||
            process_create(&root_race_owner, &root_race_child, 2009u,
                           PROS_SECURITY_LIMITED) != 0)
            return 1;

        uint32_t created = 0u;
        for (; created < 4u; ++created) {
            contexts[created].process = &root_race_child;
            contexts[created].ready = &ready;
            contexts[created].release = &release;
            contexts[created].errors = &errors;
            if (pthread_create(&workers[created], 0,
                               root_context_race_worker,
                               &contexts[created]) != 0)
                break;
        }
        if (created != 4u) {
            atomic_store_explicit(&release, 1, memory_order_release);
            for (uint32_t i = 0u; i < created; ++i)
                (void)pthread_join(workers[i], 0);
            return 1;
        }

        for (uint32_t spins = 0u;
             atomic_load_explicit(&ready, memory_order_acquire) != 4u &&
             spins < 10000000u; ++spins)
            sched_yield();
        int ready_ok =
            atomic_load_explicit(&ready, memory_order_acquire) == 4u;
        int refs_ok = ready_ok && rootfs_test_root.refcount == 13u;
        int exit_ok = refs_ok && process_exit(&root_race_child, 73) == 0 &&
            process_state(&root_race_child) == PROS_PROCESS_ZOMBIE;

        atomic_store_explicit(&release, 1, memory_order_release);
        for (uint32_t i = 0u; i < 4u; ++i)
            if (pthread_join(workers[i], 0) != 0)
                return 1;
        if (!exit_ok)
            return 1;
        if (atomic_load_explicit(&errors, memory_order_acquire) != 0u ||
            rootfs_test_root.refcount != 5u ||
            process_wait(&root_race_owner, 2009u, &observed) != 0 ||
            observed != 73 || rootfs_test_root.refcount != 3u ||
            process_exit(&root_race_owner, 74) != 0 ||
            process_wait(&parent_process, 2008u, &observed) != 0 ||
            observed != 74 || rootfs_test_root.refcount != 1u) {
            fprintf(stderr, "concurrent process-root context/exit lifetime failed\n");
            return 1;
        }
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


    /* N-18a: loading is exclusive, and success authorizes exactly one publish. */
    {
        struct pros_process child_exec;
        if (setup_child(&child_exec, 2020u) != 0 ||
            process_exec_load_begin(&child_exec) != 0 ||
            process_exec_state(&child_exec) != PROS_EXEC_LOADING ||
            process_set_state(&child_exec, PROS_PROCESS_DEAD) == 0 ||
            process_exec_load_begin(&child_exec) == 0 ||
            process_thread_attach_begin(&child_exec) == 0 ||
            process_exec_load_finish(&child_exec, 1) != 0 ||
            process_exec_state(&child_exec) != PROS_EXEC_AUTHORIZED ||
            process_exec_user_claim(&child_exec) != 0 ||
            process_exec_state(&child_exec) != PROS_EXEC_PUBLISHING ||
            process_thread_attach_begin(&child_exec) == 0 ||
            process_set_state(&child_exec, PROS_PROCESS_DEAD) == 0 ||
            exercise_user_attach_gate(&child_exec) != 0 ||
            process_exec_user_finish(&child_exec) != 0 ||
            process_exec_state(&child_exec) != PROS_EXEC_SPENT ||
            process_exec_user_claim(&child_exec) == 0 ||
            process_exit(&child_exec, 120) != 0 ||
            process_wait(&parent_process, 2020u, &observed) != 0 ||
            observed != 120) {
            fprintf(stderr, "N-18a load/authorize/publish lifecycle failed\n");
            return 1;
        }
    }

    /* N-18b publication wins the registry ticket: unload and exit must lose. */
    {
        struct pros_process child_exec;
        if (setup_child(&child_exec, 2021u) != 0)
            return 1;
        atomic_store_explicit(&child_exec.exec_state, PROS_EXEC_AUTHORIZED,
                              memory_order_release);
        atomic_store(&exec_claim_successes, 0u);
        atomic_store(&exec_claim_failures, 0u);
        atomic_store(&exec_unload_result, -99);
        if (run_exec_ordered_pair(&child_exec, exec_claim_worker,
                                  exec_unload_worker) != 0 ||
            atomic_load(&exec_claim_successes) != 1u ||
            atomic_load(&exec_claim_failures) != 0u ||
            atomic_load(&exec_unload_result) == 0 ||
            process_exec_state(&child_exec) != PROS_EXEC_PUBLISHING ||
            process_exec_user_finish(&child_exec) != 0 ||
            process_exit(&child_exec, 121) != 0 ||
            process_wait(&parent_process, 2021u, &observed) != 0 ||
            observed != 121) {
            fprintf(stderr, "N-18b publication-first ordering failed\n");
            return 1;
        }
    }

    /* N-18c unload wins the ticket: a concurrent first-thread claim must lose. */
    {
        struct pros_process child_exec;
        if (setup_child(&child_exec, 2022u) != 0)
            return 1;
        atomic_store_explicit(&child_exec.exec_state, PROS_EXEC_AUTHORIZED,
                              memory_order_release);
        atomic_store(&exec_claim_successes, 0u);
        atomic_store(&exec_claim_failures, 0u);
        atomic_store(&exec_unload_result, -99);
        if (run_exec_ordered_pair(&child_exec, exec_unload_worker,
                                  exec_claim_worker) != 0 ||
            atomic_load(&exec_unload_result) != 0 ||
            atomic_load(&exec_claim_successes) != 0u ||
            atomic_load(&exec_claim_failures) != 1u ||
            process_exec_state(&child_exec) != PROS_EXEC_UNLOADING ||
            process_exec_unload_finish(&child_exec, 1) != 0 ||
            process_exit(&child_exec, 122) != 0 ||
            process_wait(&parent_process, 2022u, &observed) != 0 ||
            observed != 122) {
            fprintf(stderr, "N-18c unload-first ordering failed\n");
            return 1;
        }
    }

    /* N-18d exit wins the ticket: a zombie cannot claim first-thread setup. */
    {
        struct pros_process child_exec;
        if (setup_child(&child_exec, 2023u) != 0)
            return 1;
        atomic_store_explicit(&child_exec.exec_state, PROS_EXEC_AUTHORIZED,
                              memory_order_release);
        atomic_store(&exec_claim_successes, 0u);
        atomic_store(&exec_claim_failures, 0u);
        atomic_store(&exec_exit_result, -99);
        exec_exit_code = 123;
        if (run_exec_ordered_pair(&child_exec, exec_exit_worker,
                                  exec_claim_worker) != 0 ||
            atomic_load(&exec_exit_result) != 0 ||
            atomic_load(&exec_claim_successes) != 0u ||
            atomic_load(&exec_claim_failures) != 1u ||
            process_state(&child_exec) != PROS_PROCESS_ZOMBIE ||
            process_exec_state(&child_exec) != PROS_EXEC_AUTHORIZED ||
            process_wait(&parent_process, 2023u, &observed) != 0 ||
            observed != 123) {
            fprintf(stderr, "N-18d exit-first ordering failed\n");
            return 1;
        }
    }

    /* Failed rollback is fail-closed and cannot be scheduled or exited. */
    {
        struct pros_process child_exec;
        if (setup_child(&child_exec, 2024u) != 0 ||
            process_exec_load_begin(&child_exec) != 0 ||
            process_exec_load_poison(&child_exec) != 0 ||
            process_exec_state(&child_exec) != PROS_EXEC_POISONED ||
            process_thread_attach_begin(&child_exec) == 0 ||
            process_exit(&child_exec, 124) == 0) {
            fprintf(stderr, "poisoned execution lifecycle was not fail-closed\n");
            return 1;
        }
        /* Reset only the isolated host fixture to exercise ordinary teardown. */
        atomic_store_explicit(&child_exec.exec_state, PROS_EXEC_EMPTY,
                              memory_order_release);
        if (process_exit(&child_exec, 124) != 0 ||
            process_wait(&parent_process, 2024u, &observed) != 0 ||
            observed != 124)
            return 1;
    }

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

    /* The additional staged-teardown fixture contributes one exit,
     * four reap attempts, and one successful address-space destruction. */
    if (atomic_load_explicit(&terminate_calls, memory_order_acquire) != 22u ||
        atomic_load_explicit(&reap_calls, memory_order_acquire) != 26u ||
        atomic_load_explicit(&destroy_calls, memory_order_acquire) != 22u) {
        fprintf(stderr,
                "resource teardown accounting mismatch: terminate=%u reap=%u destroy=%u\n",
                atomic_load_explicit(&terminate_calls, memory_order_acquire),
                atomic_load_explicit(&reap_calls, memory_order_acquire),
                atomic_load_explicit(&destroy_calls, memory_order_acquire));
        return 1;
    }

    printf("process registry/reap admission tests passed\n");
    return 0;
}
