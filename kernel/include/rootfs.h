#ifndef PROSENJIT_ROOTFS_H
#define PROSENJIT_ROOTFS_H

#include <stdint.h>
#include "vfs.h"

#define PROS_ROOTFS_OK        0
#define PROS_ROOTFS_EINVAL  -1
#define PROS_ROOTFS_EBUSY   -2
#define PROS_ROOTFS_ENOENT  -3
#define PROS_ROOTFS_EOVERFLOW -4

/*
 * An owned root snapshot pins the root vnode. The vnode reference in turn
 * prevents filesystem unmount while this token is active. Callers must
 * initialize tokens to zero and release every successful acquisition once.
 */
struct pros_rootfs_snapshot {
    struct pros_vfs_mount *mount;
    struct pros_vfs_vnode *root;
    uint64_t generation;
    uint32_t active;
    uint32_t reserved;
};

/* Publish only an already-active mount with a live directory root. */
int pros_rootfs_publish(struct pros_vfs_mount *mount);
int pros_rootfs_snapshot_acquire(struct pros_rootfs_snapshot *snapshot);
int pros_rootfs_snapshot_release(struct pros_rootfs_snapshot *snapshot);

/*
 * Unpublish prevents new snapshots but retains a draining-mount barrier.
 * Complete only after the filesystem unmount has removed its root and
 * deactivated the mount. An EBUSY unmount can therefore be retried safely.
 */
int pros_rootfs_unpublish(struct pros_vfs_mount *mount);
int pros_rootfs_complete_unmount(struct pros_vfs_mount *mount);

#endif
