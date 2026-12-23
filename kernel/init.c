#include "init.h"
#include "heap.h"
#include "security_exec.h"

int pros_init_load(struct pros_process *process,
                   const struct pros_file_security_metadata *metadata,
                   struct pros_elf_load_result *result)
{
    struct pros_rootfs_snapshot snapshot = {0};
    struct pros_vfs_file file = {0};
    struct pros_file_admission_record admission;
    struct pros_vfs_mount *mount;
    uint8_t *image = 0;
    uint64_t length;
    uint32_t total = 0u;
    int file_open = 0;
    int rc = PROS_INIT_EINVAL;

    if (!process || !metadata || !result)
        return PROS_INIT_EINVAL;

    if (pros_rootfs_snapshot_acquire(&snapshot) != PROS_ROOTFS_OK)
        return PROS_INIT_ENOENT;

    mount = snapshot.mount;
    if (snapshot.active != 1u || !mount || !snapshot.root ||
        mount->active != 1u || mount->root != snapshot.root ||
        snapshot.root->mount != mount ||
        snapshot.root->type != PROS_VFS_NODE_DIRECTORY ||
        !snapshot.root->initialized) {
        rc = PROS_INIT_EIO;
        goto out;
    }

    if (vfs_kernel_file_open(mount, "/init", PROS_VFS_O_READ, &file) !=
        PROS_VFS_OK) {
        rc = PROS_INIT_ENOENT;
        goto out;
    }
    file_open = 1;

    if (!file.vnode || file.vnode->type != PROS_VFS_NODE_FILE) {
        rc = PROS_INIT_EFORMAT;
        goto out;
    }

    length = file.vnode->size;
    if (length == 0u || length > PROS_INIT_IMAGE_MAX ||
        length > UINT32_MAX) {
        rc = length > PROS_INIT_IMAGE_MAX ? PROS_INIT_EOVERFLOW
                                           : PROS_INIT_EFORMAT;
        goto out;
    }

    image = (uint8_t *)kmalloc(length);
    if (!image) {
        rc = PROS_INIT_ENOMEM;
        goto out;
    }

    while ((uint64_t)total < length) {
        uint32_t want = (uint32_t)((length - total) > 65536u
                                   ? 65536u : (length - total));
        uint32_t got = 0u;
        int read_rc = vfs_file_read(&file, image + total, want, &got);
        if (read_rc != PROS_VFS_OK || got == 0u || got > want) {
            rc = PROS_INIT_EIO;
            goto out;
        }
        total += got;
    }

    if (vfs_file_close(&file) != PROS_VFS_OK) {
        rc = PROS_INIT_EIO;
        goto out;
    }
    file_open = 0;

    if (vfs_file_admit(mount, image, length, metadata, &admission) !=
        PROS_VFS_OK) {
        rc = PROS_INIT_ESECURITY;
        goto out;
    }

    /*
     * Filesystem-backed execution must cross the same execution-security
     * boundary as every other executable. The caller-supplied metadata is
     * kernel-owned policy input, not user-controlled syscall data. Production
     * boot must not call this path until the immutable signing-key trust store
     * is provisioned and the metadata is derived from that authority.
     */
    {
        uint64_t quarantine_id = 0u;
        int exec_rc = pros_security_exec_admit(
            process, &admission, 0u, &quarantine_id);
        if (exec_rc != PROS_SECURITY_EXEC_ALLOW) {
            rc = PROS_INIT_ESECURITY;
            goto out;
        }
    }

    if (pros_elf_validate(image, length) != PROS_ELF_OK) {
        rc = PROS_INIT_EFORMAT;
        goto out;
    }

    /*
     * Drop the owned root snapshot before mutating the process address space.
     * A failed vnode release must not leave a successfully loaded image behind
     * while the caller is told that startup failed.
     */
    if (pros_rootfs_snapshot_release(&snapshot) != PROS_ROOTFS_OK) {
        rc = PROS_INIT_EIO;
        goto out;
    }

    {
        int load_rc = pros_elf_load(process, image, length, result);
        rc = load_rc == PROS_ELF_OK ? PROS_INIT_OK :
             (load_rc == PROS_ELF_ENOMEM ? PROS_INIT_ENOMEM :
                                           PROS_INIT_EFORMAT);
    }

out:
    if (file_open)
        (void)vfs_file_close(&file);
    if (image)
        kfree(image);
    if (snapshot.active != 0u)
        (void)pros_rootfs_snapshot_release(&snapshot);
    return rc;
}

int pros_init_selftest(void)
{
    struct pros_rootfs_snapshot snapshot = {0};
    struct pros_file_security_metadata metadata = {0};
    struct pros_elf_load_result result = {0};

    if (pros_init_load(0, &metadata, &result) != PROS_INIT_EINVAL)
        return -1;

    if (pros_rootfs_snapshot_acquire(&snapshot) != PROS_ROOTFS_OK)
        return -2;
    if (!snapshot.mount || !snapshot.root || snapshot.active != 1u ||
        snapshot.generation == 0u || snapshot.mount->root != snapshot.root ||
        snapshot.root->type != PROS_VFS_NODE_DIRECTORY ||
        snapshot.root->mount != snapshot.mount) {
        (void)pros_rootfs_snapshot_release(&snapshot);
        return -3;
    }
    if (pros_rootfs_snapshot_release(&snapshot) != PROS_ROOTFS_OK)
        return -4;
    return PROS_INIT_OK;
}
