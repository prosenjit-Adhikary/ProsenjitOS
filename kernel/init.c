#include "init.h"
#include "heap.h"
#include "security_exec.h"
#include "init_manifest.h"

int pros_init_load(struct pros_vfs_mount *mount,
                   struct pros_process *process,
                   const struct pros_file_security_metadata *metadata,
                   struct pros_elf_load_result *result)
{
    struct pros_vfs_file file;
    struct pros_file_admission_record admission;
    struct pros_file_security_metadata init_metadata = {0};
    struct pros_init_authorization init_authorization = {0};
    uint8_t *image = 0;
    uint64_t length;
    uint32_t total = 0;

    if (!mount || !process || !metadata || !result)
        return PROS_INIT_EINVAL;
    if (!mount->active)
        return PROS_INIT_EIO;

    if (vfs_kernel_file_open(mount, "/init", PROS_VFS_O_READ, &file) != PROS_VFS_OK)
        return PROS_INIT_ENOENT;

    if (!file.vnode || file.vnode->type != PROS_VFS_NODE_FILE) {
        (void)vfs_file_close(&file);
        return PROS_INIT_EFORMAT;
    }

    length = file.vnode->size;
    if (length == 0 || length > PROS_INIT_IMAGE_MAX ||
        length > UINT32_MAX) {
        (void)vfs_file_close(&file);
        return length > PROS_INIT_IMAGE_MAX ? PROS_INIT_EOVERFLOW
                                             : PROS_INIT_EFORMAT;
    }

    image = (uint8_t *)kmalloc(length);
    if (!image) {
        (void)vfs_file_close(&file);
        return PROS_INIT_ENOMEM;
    }

    while ((uint64_t)total < length) {
        uint32_t want = (uint32_t)((length - total) > 65536u
                                   ? 65536u : (length - total));
        uint32_t got = 0;
        int rc = vfs_file_read(&file, image + total, want, &got);
        if (rc != PROS_VFS_OK || got == 0 || got > want) {
            kfree(image);
            (void)vfs_file_close(&file);
            return PROS_INIT_EIO;
        }
        total += got;
    }

    if (vfs_file_close(&file) != PROS_VFS_OK) {
        kfree(image);
        return PROS_INIT_EIO;
    }

    /* Validate the executable format before asking policy to admit it. */
    if (pros_elf_validate(image, length) != PROS_ELF_OK) {
        kfree(image);
        return PROS_INIT_EFORMAT;
    }

    /*
     * The caller-supplied metadata is deliberately not an execution trust
     * authority. In particular, local_trusted, reputation, provenance, and
     * signature booleans must not turn an initramfs file into trusted code.
     * Until a production trust root and signed init manifest are installed,
     * /init has no cryptographic evidence and must be quarantined fail-closed.
     * A future signed-manifest path will call the dedicated signed admission
     * API after verifying the manifest against an immutable trust root.
     */
    (void)metadata;
    init_metadata.format_valid = 1u;
    init_metadata.signature_valid = 0u;
    init_metadata.signature_present = 0u;
    init_metadata.local_trusted = 0u;
    init_metadata.local_denied = 0u;
    init_metadata.reputation = PROS_FILE_REPUTATION_UNAVAILABLE;
    init_metadata.provenance_known = 0u;

    if (vfs_file_admit(mount, image, length, &init_metadata, &admission) !=
        PROS_VFS_OK) {
        kfree(image);
        return PROS_INIT_ESECURITY;
    }

    /*
     * Filesystem-backed execution must cross the same execution-security
     * boundary as every other executable. Do not turn a filesystem read
     * into a direct ELF load: admission/quarantine/block is authoritative.
     * Timestamp 0 is used here because the init loader has no clock
     * dependency; the quarantine record remains deterministic.
     */
    {
        uint64_t quarantine_id = 0;
        int exec_rc = pros_security_exec_admit(
            process, &admission, 0u, &quarantine_id);
        if (exec_rc != PROS_SECURITY_EXEC_ALLOW) {
            kfree(image);
            return PROS_INIT_ESECURITY;
        }
    }

    {
        int rc = pros_elf_load_init_authorized(
            process, image, length, &init_authorization, result);
        kfree(image);
        if (rc != PROS_ELF_OK)
            return rc == PROS_ELF_ENOMEM ? PROS_INIT_ENOMEM : PROS_INIT_EFORMAT;
    }

    return PROS_INIT_OK;
}

int pros_init_selftest(void)
{
    struct pros_vfs_mount inactive = {0};
    struct pros_process dummy_process = {0};
    struct pros_process *process = &dummy_process;
    struct pros_file_security_metadata metadata = {0};
    struct pros_elf_load_result result = {0};

    if (pros_init_load(0, process, &metadata, &result) != PROS_INIT_EINVAL)
        return -1;
    inactive.active = 0u;
    if (pros_init_load(&inactive, process, &metadata, &result) != PROS_INIT_EIO)
        return -2;
    return PROS_INIT_OK;
}
