#ifndef PROSENJIT_INITRAMFS_VFS_H
#define PROSENJIT_INITRAMFS_VFS_H

#include "initramfs.h"
#include "vfs.h"

int pros_initramfs_vfs_mount(const struct pros_initramfs *filesystem,
                             struct pros_vfs_mount *mount);
int pros_initramfs_vfs_unmount(struct pros_vfs_mount *mount);
int pros_initramfs_vfs_selftest(const struct pros_initramfs *filesystem,
                                struct pros_vfs_mount *mount);

#endif
