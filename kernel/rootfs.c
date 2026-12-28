#include "rootfs.h"

/* Mirrors the VFS mount lifecycle ACTIVE bit. */
#define PROS_ROOTFS_MOUNT_ACTIVE_BIT 0x80000000u
#define PROS_ROOTFS_IF_FLAG (1ULL << 9)

struct pros_rootfs_ticket_lock {
    volatile uint32_t next;
    volatile uint32_t owner;
};

static struct pros_rootfs_ticket_lock rootfs_lock_state;
static struct pros_vfs_mount *published_mount;
static struct pros_vfs_vnode *published_root;
static struct pros_vfs_mount *draining_mount;
static uint64_t root_generation;

static uint64_t rootfs_lock(void)
{
    uint64_t irq_flags = 0u;
#ifndef PROS_ROOTFS_HOST_TEST
    __asm__ volatile ("pushfq; popq %0; cli"
                      : "=r"(irq_flags) : : "memory");
#endif
    uint32_t ticket = __atomic_fetch_add(&rootfs_lock_state.next, 1u,
                                         __ATOMIC_RELAXED);
    while (__atomic_load_n(&rootfs_lock_state.owner, __ATOMIC_ACQUIRE) !=
           ticket)
        __asm__ volatile ("pause");
    return irq_flags;
}

static void rootfs_unlock(uint64_t irq_flags)
{
    __atomic_fetch_add(&rootfs_lock_state.owner, 1u, __ATOMIC_RELEASE);
#ifndef PROS_ROOTFS_HOST_TEST
    if ((irq_flags & PROS_ROOTFS_IF_FLAG) != 0u)
        __asm__ volatile ("sti" : : : "memory");
#else
    (void)irq_flags;
#endif
}

int pros_rootfs_publish(struct pros_vfs_mount *mount)
{
    struct pros_vfs_vnode *root;
    uint64_t irq_flags;

    if (!mount || vfs_mount_pin(mount) != PROS_VFS_OK)
        return PROS_ROOTFS_EINVAL;
    if (mount->active != 1u || !mount->root) {
        vfs_mount_unpin(mount);
        return PROS_ROOTFS_EINVAL;
    }
    root = mount->root;
    if (!root->initialized || root->mount != mount ||
        root->type != PROS_VFS_NODE_DIRECTORY ||
        (__atomic_load_n(&mount->lifecycle_state, __ATOMIC_ACQUIRE) &
         PROS_ROOTFS_MOUNT_ACTIVE_BIT) == 0u) {
        vfs_mount_unpin(mount);
        return PROS_ROOTFS_EINVAL;
    }
    if (vfs_vnode_get(root) != PROS_VFS_OK) {
        vfs_mount_unpin(mount);
        return PROS_ROOTFS_EINVAL;
    }

    irq_flags = rootfs_lock();
    if (published_mount || published_root || draining_mount) {
        rootfs_unlock(irq_flags);
        (void)vfs_vnode_put(root);
        vfs_mount_unpin(mount);
        return PROS_ROOTFS_EBUSY;
    }
    published_mount = mount;
    published_root = root;
    ++root_generation;
    if (root_generation == 0u)
        ++root_generation;
    rootfs_unlock(irq_flags);
    vfs_mount_unpin(mount);
    return PROS_ROOTFS_OK;
}

int pros_rootfs_snapshot_acquire(struct pros_rootfs_snapshot *snapshot)
{
    uint64_t irq_flags;

    if (!snapshot || snapshot->active != 0u || snapshot->mount ||
        snapshot->root || snapshot->generation != 0u)
        return PROS_ROOTFS_EINVAL;

    irq_flags = rootfs_lock();
    if (!published_mount || !published_root || draining_mount) {
        rootfs_unlock(irq_flags);
        return PROS_ROOTFS_ENOENT;
    }
    if (vfs_vnode_get(published_root) != PROS_VFS_OK) {
        rootfs_unlock(irq_flags);
        return PROS_ROOTFS_EBUSY;
    }
    snapshot->mount = published_mount;
    snapshot->root = published_root;
    snapshot->generation = root_generation;
    snapshot->reserved = 0u;
    __atomic_store_n(&snapshot->active, 1u, __ATOMIC_RELEASE);
    rootfs_unlock(irq_flags);
    return PROS_ROOTFS_OK;
}

int pros_rootfs_snapshot_release(struct pros_rootfs_snapshot *snapshot)
{
    uint32_t expected = 1u;
    struct pros_vfs_vnode *root;

    if (!snapshot ||
        !__atomic_compare_exchange_n(&snapshot->active, &expected, 0u, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return PROS_ROOTFS_EINVAL;
    root = snapshot->root;
    snapshot->root = 0;
    snapshot->mount = 0;
    snapshot->generation = 0u;
    snapshot->reserved = 0u;

    /*
     * Serialize the final snapshot reference drop with unpublish. Otherwise
     * unpublish could observe mount+publication+snapshot == 3, then race a
     * snapshot release (3 -> 2) before dropping the publication reference
     * (2 -> 1); with the opposite interleaving, a stale count check could
     * permit the publication drop to consume the mount's final reference.
     */
    {
        uint64_t irq_flags = rootfs_lock();
        int rc = vfs_vnode_put(root);
        rootfs_unlock(irq_flags);
        return rc == PROS_VFS_OK ? PROS_ROOTFS_OK : PROS_ROOTFS_EINVAL;
    }
}

int pros_rootfs_unpublish(struct pros_vfs_mount *mount)
{
    uint64_t irq_flags;
    struct pros_vfs_vnode *root;

    if (!mount)
        return PROS_ROOTFS_EINVAL;

    /*
     * Pin the active mount while dropping the publication reference. This
     * prevents a concurrent unmount from observing the decremented vnode
     * count before the global pointer has been removed.
     */
    if (vfs_mount_pin(mount) != PROS_VFS_OK) {
        irq_flags = rootfs_lock();
        int already_draining =
            !published_mount && !published_root && draining_mount == mount;
        rootfs_unlock(irq_flags);
        return already_draining ? PROS_ROOTFS_OK : PROS_ROOTFS_EBUSY;
    }

    irq_flags = rootfs_lock();
    if (!published_mount && !published_root && draining_mount == mount) {
        rootfs_unlock(irq_flags);
        vfs_mount_unpin(mount);
        return PROS_ROOTFS_OK;
    }
    if (published_mount != mount || !published_root || draining_mount) {
        rootfs_unlock(irq_flags);
        vfs_mount_unpin(mount);
        return PROS_ROOTFS_EINVAL;
    }

    root = published_root;
    /* The mount must still own its independent root reference. */
    if (__atomic_load_n(&root->refcount, __ATOMIC_ACQUIRE) < 2u ||
        vfs_vnode_put(root) != PROS_VFS_OK) {
        rootfs_unlock(irq_flags);
        vfs_mount_unpin(mount);
        return PROS_ROOTFS_EBUSY;
    }
    published_mount = 0;
    published_root = 0;
    draining_mount = mount;
    rootfs_unlock(irq_flags);
    vfs_mount_unpin(mount);
    return PROS_ROOTFS_OK;
}

int pros_rootfs_complete_unmount(struct pros_vfs_mount *mount)
{
    uint64_t irq_flags;

    if (!mount)
        return PROS_ROOTFS_EINVAL;
    irq_flags = rootfs_lock();
    if (draining_mount != mount || published_mount || published_root) {
        rootfs_unlock(irq_flags);
        return PROS_ROOTFS_EINVAL;
    }
    if (mount->active != 0u || mount->root != 0 ||
        __atomic_load_n(&mount->lifecycle_state, __ATOMIC_ACQUIRE) != 0u) {
        rootfs_unlock(irq_flags);
        return PROS_ROOTFS_EBUSY;
    }
    draining_mount = 0;
    rootfs_unlock(irq_flags);
    return PROS_ROOTFS_OK;
}
