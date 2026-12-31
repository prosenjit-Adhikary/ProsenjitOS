#include "rootfs.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

static struct pros_vfs_mount *worker_mount;
static struct pros_vfs_vnode *worker_root;
static _Atomic uint32_t worker_acquires;
static _Atomic uint32_t worker_errors;

int vfs_mount_pin(struct pros_vfs_mount *mount)
{
    uint32_t state;
    if (!mount)
        return PROS_VFS_EINVAL;
    state = __atomic_load_n(&mount->lifecycle_state, __ATOMIC_ACQUIRE);
    for (;;) {
        if ((state & 0x80000000u) == 0u)
            return PROS_VFS_EINVAL;
        if ((state & 0x3FFFFFFFu) == 0x3FFFFFFFu)
            return PROS_VFS_EOVERFLOW;
        if (__atomic_compare_exchange_n(&mount->lifecycle_state, &state,
                                        state + 1u, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
            return PROS_VFS_OK;
    }
}

void vfs_mount_unpin(struct pros_vfs_mount *mount)
{
    if (mount)
        (void)__atomic_fetch_sub(&mount->lifecycle_state, 1u,
                                 __ATOMIC_RELEASE);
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

static void *snapshot_worker(void *unused)
{
    (void)unused;
    for (;;) {
        struct pros_rootfs_snapshot snapshot = {0};
        int rc = pros_rootfs_snapshot_acquire(&snapshot);
        if (rc == PROS_ROOTFS_ENOENT)
            return 0;
        if (rc != PROS_ROOTFS_OK) {
            (void)atomic_fetch_add_explicit(&worker_errors, 1u,
                                            memory_order_relaxed);
            return 0;
        }
        if (snapshot.mount != worker_mount || snapshot.root != worker_root ||
            snapshot.generation == 0u ||
            pros_rootfs_snapshot_release(&snapshot) != PROS_ROOTFS_OK) {
            (void)atomic_fetch_add_explicit(&worker_errors, 1u,
                                            memory_order_relaxed);
            return 0;
        }
        (void)atomic_fetch_add_explicit(&worker_acquires, 1u,
                                        memory_order_relaxed);
    }
}

static void init_mount(struct pros_vfs_mount *mount,
                       struct pros_vfs_vnode *root)
{
    *mount = (struct pros_vfs_mount){0};
    *root = (struct pros_vfs_vnode){0};
    mount->active = 1u;
    mount->lifecycle_state = 0x80000000u;
    mount->root = root;
    root->mount = mount;
    root->type = PROS_VFS_NODE_DIRECTORY;
    root->initialized = 1u;
    root->refcount = 1u; /* The mount's ownership reference. */
}

static int finish_fake_unmount(struct pros_vfs_mount *mount,
                               struct pros_vfs_vnode *root)
{
    if (vfs_vnode_put(root) != PROS_VFS_OK)
        return -1;
    mount->root = 0;
    mount->active = 0u;
    __atomic_store_n(&mount->lifecycle_state, 0u, __ATOMIC_RELEASE);
    return pros_rootfs_complete_unmount(mount) == PROS_ROOTFS_OK ? 0 : -1;
}

int main(void)
{
    struct pros_vfs_mount mount;
    struct pros_vfs_vnode root;
    struct pros_vfs_mount other_mount;
    struct pros_vfs_vnode other_root;
    struct pros_rootfs_snapshot snapshot = {0};
    pthread_t workers[4];

    init_mount(&mount, &root);
    init_mount(&other_mount, &other_root);
    if (pros_rootfs_publish(&mount) != PROS_ROOTFS_OK ||
        root.refcount != 2u || mount.lifecycle_state != 0x80000000u)
        return 1;
    if (pros_rootfs_publish(&mount) != PROS_ROOTFS_EBUSY)
        return 2;
    if (pros_rootfs_snapshot_acquire(&snapshot) != PROS_ROOTFS_OK ||
        snapshot.mount != &mount || snapshot.root != &root ||
        root.refcount != 3u)
        return 3;
    if (pros_rootfs_unpublish(&other_mount) != PROS_ROOTFS_EINVAL)
        return 4;
    if (pros_rootfs_unpublish(&mount) != PROS_ROOTFS_OK ||
        root.refcount != 2u)
        return 5;
    if (pros_rootfs_snapshot_acquire(&(struct pros_rootfs_snapshot){0}) !=
            PROS_ROOTFS_ENOENT ||
        pros_rootfs_publish(&mount) != PROS_ROOTFS_EBUSY ||
        pros_rootfs_complete_unmount(&mount) != PROS_ROOTFS_EBUSY)
        return 6;
    if (pros_rootfs_snapshot_release(&snapshot) != PROS_ROOTFS_OK ||
        root.refcount != 1u ||
        pros_rootfs_snapshot_release(&snapshot) != PROS_ROOTFS_EINVAL)
        return 7;
    if (finish_fake_unmount(&mount, &root) != 0 || root.initialized != 0u)
        return 8;

    /* Concurrent snapshot admission must drain cleanly against unpublish. */
    init_mount(&mount, &root);
    if (pros_rootfs_publish(&mount) != PROS_ROOTFS_OK)
        return 9;
    worker_mount = &mount;
    worker_root = &root;
    atomic_store_explicit(&worker_acquires, 0u, memory_order_relaxed);
    atomic_store_explicit(&worker_errors, 0u, memory_order_relaxed);
    for (uint32_t i = 0u; i < 4u; ++i)
        if (pthread_create(&workers[i], 0, snapshot_worker, 0) != 0)
            return 10;
    /* Bound the stress barrier so a regression cannot hang CI forever. */
    for (uint32_t spin = 0u; spin < 10000000u; ++spin) {
        if (atomic_load_explicit(&worker_acquires, memory_order_relaxed) >= 100u ||
            atomic_load_explicit(&worker_errors, memory_order_relaxed) != 0u)
            break;
        sched_yield();
    }
    if (pros_rootfs_unpublish(&mount) != PROS_ROOTFS_OK)
        return 11;
    for (uint32_t i = 0u; i < 4u; ++i)
        if (pthread_join(workers[i], 0) != 0)
            return 12;
    if (atomic_load_explicit(&worker_errors, memory_order_relaxed) != 0u ||
        atomic_load_explicit(&worker_acquires, memory_order_relaxed) < 100u ||
        root.refcount != 1u)
        return 13;
    if (finish_fake_unmount(&mount, &root) != 0)
        return 14;

    init_mount(&other_mount, &other_root);
    if (pros_rootfs_publish(&other_mount) != PROS_ROOTFS_OK ||
        pros_rootfs_snapshot_acquire(&snapshot) != PROS_ROOTFS_OK ||
        pros_rootfs_snapshot_release(&snapshot) != PROS_ROOTFS_OK ||
        pros_rootfs_unpublish(&other_mount) != PROS_ROOTFS_OK ||
        finish_fake_unmount(&other_mount, &other_root) != 0)
        return 15;

    puts("Global VFS root publication and pinned snapshot lifecycle tests passed.");
    return 0;
}
