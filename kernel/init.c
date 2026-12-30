#include "init.h"
#include "heap.h"
#include "security_exec.h"
#include "init_manifest.h"
#include "init_trust_store.h"
#include "thread.h"

static int init_read_exact_file(struct pros_vfs_mount *mount,
                                const char *path,
                                uint8_t *buffer,
                                uint64_t expected_length)
{
    struct pros_vfs_file file = {0};
    uint64_t total = 0u;

    if (!mount || !path || !buffer || expected_length == 0u)
        return PROS_INIT_EINVAL;
    if (vfs_kernel_file_open(mount, path, PROS_VFS_O_READ, &file) !=
        PROS_VFS_OK)
        return PROS_INIT_ENOENT;
    if (!file.vnode || file.vnode->type != PROS_VFS_NODE_FILE ||
        file.vnode->size != expected_length) {
        (void)vfs_file_close(&file);
        return PROS_INIT_EFORMAT;
    }

    while (total < expected_length) {
        uint32_t want = (uint32_t)((expected_length - total) > 65536u
                                   ? 65536u : expected_length - total);
        uint32_t got = 0u;
        int read_rc = vfs_file_read(&file, buffer + total, want, &got);
        if (read_rc != PROS_VFS_OK || got == 0u || got > want) {
            (void)vfs_file_close(&file);
            return PROS_INIT_EIO;
        }
        total += got;
    }

    if (vfs_file_close(&file) != PROS_VFS_OK)
        return PROS_INIT_EIO;
    return PROS_INIT_OK;
}

static int init_read_image(struct pros_vfs_mount *mount,
                           uint8_t **image_out, uint64_t *length_out)
{
    struct pros_vfs_file file = {0};
    uint8_t *image = 0;
    uint64_t length;
    uint64_t total = 0u;

    if (!mount || !image_out || !length_out)
        return PROS_INIT_EINVAL;
    *image_out = 0;
    *length_out = 0u;
    if (vfs_kernel_file_open(mount, "/init", PROS_VFS_O_READ, &file) !=
        PROS_VFS_OK)
        return PROS_INIT_ENOENT;
    if (!file.vnode || file.vnode->type != PROS_VFS_NODE_FILE) {
        (void)vfs_file_close(&file);
        return PROS_INIT_EFORMAT;
    }

    length = file.vnode->size;
    if (length == 0u || length > PROS_INIT_IMAGE_MAX ||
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

    while (total < length) {
        uint32_t want = (uint32_t)((length - total) > 65536u
                                   ? 65536u : length - total);
        uint32_t got = 0u;
        int read_rc = vfs_file_read(&file, image + total, want, &got);
        if (read_rc != PROS_VFS_OK || got == 0u || got > want) {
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

    *image_out = image;
    *length_out = length;
    return PROS_INIT_OK;
}

static int init_quarantine_untrusted(struct pros_vfs_mount *mount,
                                     struct pros_process *process,
                                     const uint8_t *image,
                                     uint64_t image_length)
{
    struct pros_file_security_metadata metadata = {0};
    struct pros_file_admission_record admission = {0};
    uint64_t quarantine_id = 0u;

    metadata.format_valid = 1u;
    metadata.reputation = PROS_FILE_REPUTATION_UNAVAILABLE;
    if (vfs_file_admit(mount, image, image_length, &metadata, &admission) !=
        PROS_VFS_OK)
        return PROS_INIT_ESECURITY;

    int admission_rc = pros_security_exec_admit(
        process, &admission, 0u, &quarantine_id);
    if (admission_rc == PROS_SECURITY_EXEC_QUARANTINE ||
        admission_rc == PROS_SECURITY_EXEC_BLOCK)
        return PROS_INIT_ESECURITY;
    return PROS_INIT_EIO;
}

int pros_init_load(struct pros_process *process,
                   struct pros_elf_load_result *result)
{
    struct pros_vfs_mount *mount = 0;
    struct pros_vfs_vnode *root = 0;
    struct pros_vfs_vnode *cwd = 0;
    struct pros_file_admission_record admission = {0};
    struct pros_init_manifest manifest;
    struct pros_init_authorization authorization = {0};
    uint8_t manifest_bytes[PROS_INIT_MANIFEST_BYTES];
    uint8_t *image = 0;
    uint64_t image_length = 0u;
    int rc;

    if (!process || !result)
        return PROS_INIT_EINVAL;
    if (process_vfs_context_acquire(process, &mount, &root, &cwd) != 0 ||
        !mount || !root || !cwd) {
        if (cwd) (void)vfs_vnode_put(cwd);
        if (root) (void)vfs_vnode_put(root);
        return PROS_INIT_ENOENT;
    }
    if (!mount->active || root != mount->root || cwd->mount != mount ||
        root->mount != mount || root->type != PROS_VFS_NODE_DIRECTORY ||
        !root->initialized) {
        rc = PROS_INIT_EIO;
        goto out;
    }

    rc = init_read_image(mount, &image, &image_length);
    if (rc != PROS_INIT_OK)
        goto out;
    if (pros_elf_validate(image, image_length) != PROS_ELF_OK) {
        rc = PROS_INIT_EFORMAT;
        goto out;
    }

    /*
     * The fixed 160-byte manifest binds exact image bytes, ABI and release.
     * The trust module resolves the signer only from the immutable kernel
     * table; no metadata or key from the filesystem can authorize execution.
     */
    rc = init_read_exact_file(mount, "/init.manifest",
                              manifest_bytes, sizeof(manifest_bytes));
    if (rc == PROS_INIT_OK)
        rc = pros_init_manifest_parse(manifest_bytes,
                                      sizeof(manifest_bytes), &manifest);
    if (rc == PROS_INIT_MANIFEST_OK)
        rc = pros_init_manifest_verify(&manifest, image, image_length);
    if (rc != PROS_INIT_MANIFEST_OK) {
        rc = init_quarantine_untrusted(mount, process, image, image_length);
        goto out;
    }

    pros_sha256(image, image_length, admission.sha256);
    admission.security.state = PROS_FILE_VERIFIED;
    admission.security.action = PROS_FILE_ALLOW;
    admission.security.evidence = PROS_FILE_EVIDENCE_FORMAT_VALID |
                                  PROS_FILE_EVIDENCE_SIGNATURE_VALID;
    {
        uint64_t quarantine_id = 0u;
        int exec_rc = pros_security_exec_admit(
            process, &admission, 0u, &quarantine_id);
        if (exec_rc != PROS_SECURITY_EXEC_ALLOW) {
            rc = PROS_INIT_ESECURITY;
            goto out;
        }
    }

    if (pros_init_manifest_authorize(&manifest, process, image,
                                     image_length, &authorization) !=
        PROS_INIT_MANIFEST_OK) {
        rc = PROS_INIT_ESECURITY;
        goto out;
    }

    /*
     * The ELF loader consumes the single-use authorization and retains the
     * process object until it has finished touching the address space.
     */
    {
        int elf_rc = pros_elf_load_init_authorized(
            process, image, image_length, &authorization, result);
        rc = elf_rc == PROS_ELF_OK ? PROS_INIT_OK :
             (elf_rc == PROS_ELF_ENOMEM ? PROS_INIT_ENOMEM :
                                          PROS_INIT_EFORMAT);
    }

out:
    if (image)
        kfree(image);
    if (cwd)
        (void)vfs_vnode_put(cwd);
    if (root)
        (void)vfs_vnode_put(root);
    return rc;
}

int pros_init_start(struct pros_process *process,
                    struct pros_elf_load_result *result,
                    struct pros_thread *thread,
                    uint64_t tid)
{
    int rc = PROS_INIT_EINVAL;

    if (!process || !result || !thread || tid == 0u)
        return PROS_INIT_EINVAL;
    /* Keep the exact registered process alive across load, frame setup and enqueue. */
    if (process_authorization_retain(process) != 0)
        return PROS_INIT_EINVAL;

    if (!process->root_mount || !process->root_vnode ||
        process->root_mount->active != 1u ||
        process_state(process) != PROS_PROCESS_READY ||
        process->quarantined || process->reaping ||
        process->exec_authorized || process->user_entry ||
        process->user_stack_top ||
        thread_process_has_live(process) ||
        thread_process_is_current(process) ||
        thread->next || thread->prev || thread->registry_next ||
        thread->process || thread->kernel_stack_base ||
        thread->interrupt_frame || thread->wait_channel ||
        thread->blocked_object || thread->blocked_syscall ||
        thread->owner_kind != 0u || thread->state != PROS_THREAD_NEW)
        goto out;

    rc = pros_init_load(process, result);
    if (rc != PROS_INIT_OK)
        goto out;
    if (process->exec_authorized != 1u) {
        rc = pros_elf_unload(process, result) == PROS_ELF_OK
            ? PROS_INIT_ESECURITY : PROS_INIT_EIO;
        goto out;
    }

    if (thread_init_user(thread, process, tid) != 0) {
        process->exec_authorized = 0u;
        rc = pros_elf_unload(process, result) == PROS_ELF_OK
            ? PROS_INIT_EIO : PROS_INIT_EIO;
        goto out;
    }
    if (thread_enqueue(thread) != 0) {
        if (thread_set_state(thread, PROS_THREAD_DEAD) != 0 ||
            thread_reap_process(process) != 0) {
            rc = PROS_INIT_EIO;
            goto out;
        }
        *thread = (struct pros_thread){0};
        rc = pros_elf_unload(process, result) == PROS_ELF_OK
            ? PROS_INIT_EIO : PROS_INIT_EIO;
        goto out;
    }
    rc = PROS_INIT_OK;

out:
    (void)object_release(&process->object);
    return rc;
}

int pros_init_selftest(void)
{
    struct pros_elf_load_result result = {0};
    struct pros_thread thread = {0};
    if (pros_init_load(0, &result) != PROS_INIT_EINVAL)
        return -1;
    if (pros_init_start(0, &result, &thread, 1u) != PROS_INIT_EINVAL ||
        thread.kernel_stack_base || thread.registry_next)
        return -2;
    if (pros_init_trust_store_selftest() != 0)
        return -3;
    return PROS_INIT_OK;
}
