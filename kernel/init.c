#include "init.h"
#include "heap.h"
#include "security_exec.h"
#include "init_manifest.h"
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
        int rc = vfs_file_read(&file, buffer + total, want, &got);
        if (rc != PROS_VFS_OK || got == 0u || got > want) {
            (void)vfs_file_close(&file);
            return PROS_INIT_EIO;
        }
        total += got;
    }

    if (vfs_file_close(&file) != PROS_VFS_OK)
        return PROS_INIT_EIO;
    return PROS_INIT_OK;
}

static int init_quarantine_untrusted(struct pros_vfs_mount *mount,
                                     struct pros_process *process,
                                     const uint8_t *image,
                                     uint64_t image_length)
{
    struct pros_file_security_metadata metadata = {0};
    struct pros_file_admission_record admission;
    uint64_t quarantine_id = 0u;

    metadata.format_valid = 1u;
    metadata.reputation = PROS_FILE_REPUTATION_UNAVAILABLE;
    if (vfs_file_admit(mount, image, image_length, &metadata, &admission) !=
        PROS_VFS_OK)
        return PROS_INIT_ESECURITY;

    int admission_rc = pros_security_exec_admit(
        process, &admission, 0u, &quarantine_id);

    /*
     * A rejected image must never be reported as safely contained when the
     * quarantine table is exhausted or the process cannot be transitioned.
     * BLOCK is also a valid fail-closed outcome; only QUARANTINE promises
     * that the process has actually entered the quarantine state.
     */
    if (admission_rc == PROS_SECURITY_EXEC_QUARANTINE)
        return PROS_INIT_ESECURITY;
    if (admission_rc == PROS_SECURITY_EXEC_BLOCK)
        return PROS_INIT_ESECURITY;
    return PROS_INIT_EIO;
}

int pros_init_load(struct pros_vfs_mount *mount,
                   struct pros_process *process,
                   const struct pros_file_security_metadata *metadata,
                   struct pros_elf_load_result *result)
{
    struct pros_vfs_file file;
    struct pros_file_admission_record admission = {0};
    struct pros_init_manifest manifest;
    struct pros_init_authorization init_authorization = {0};
    uint8_t manifest_bytes[PROS_INIT_MANIFEST_BYTES];
    uint8_t *image = 0;
    uint64_t length;
    uint32_t total = 0u;
    int manifest_rc;

    if (!mount || !process || !metadata || !result)
        return PROS_INIT_EINVAL;
    if (!mount->active)
        return PROS_INIT_EIO;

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

    while ((uint64_t)total < length) {
        uint32_t want = (uint32_t)((length - total) > 65536u
                                   ? 65536u : length - total);
        uint32_t got = 0u;
        int rc = vfs_file_read(&file, image + total, want, &got);
        if (rc != PROS_VFS_OK || got == 0u || got > want) {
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

    /* ELF parsing is bounded and does not itself authorize execution. */
    if (pros_elf_validate(image, length) != PROS_ELF_OK) {
        kfree(image);
        return PROS_INIT_EFORMAT;
    }

    /*
     * /init.manifest is mandatory. Missing, malformed, digest-mismatched,
     * unknown-key, revoked-key, or bad-signature evidence cannot be replaced
     * by caller metadata; every such case follows the quarantine path.
     */
    manifest_rc = init_read_exact_file(mount, "/init.manifest",
                                       manifest_bytes,
                                       sizeof(manifest_bytes));
    if (manifest_rc == PROS_INIT_OK)
        manifest_rc = pros_init_manifest_parse(
            manifest_bytes, sizeof(manifest_bytes), &manifest);
    if (manifest_rc == PROS_INIT_MANIFEST_OK)
        manifest_rc = pros_init_manifest_verify(&manifest, image, length);
    if (manifest_rc != PROS_INIT_MANIFEST_OK) {
        int rc = init_quarantine_untrusted(mount, process, image, length);
        kfree(image);
        return rc;
    }

    /*
     * Only this kernel path constructs an ALLOW record, and only after the
     * immutable trust-store verifier accepts the exact image and manifest.
     * Generic caller metadata is intentionally ignored.
     */
    (void)metadata;
    pros_sha256(image, length, admission.sha256);
    admission.security.state = PROS_FILE_VERIFIED;
    admission.security.action = PROS_FILE_ALLOW;
    admission.security.evidence = PROS_FILE_EVIDENCE_FORMAT_VALID |
                                  PROS_FILE_EVIDENCE_SIGNATURE_VALID;
    {
        uint64_t quarantine_id = 0u;
        int exec_rc = pros_security_exec_admit(
            process, &admission, 0u, &quarantine_id);
        if (exec_rc != PROS_SECURITY_EXEC_ALLOW) {
            kfree(image);
            return PROS_INIT_ESECURITY;
        }
    }

    /*
     * Authorization re-verifies the manifest and pins the exact target
     * process/image identity. The ELF loader consumes this one-shot token.
     */
    if (pros_init_manifest_authorize(&manifest, process, image, length,
                                     &init_authorization) !=
        PROS_INIT_MANIFEST_OK) {
        kfree(image);
        return PROS_INIT_ESECURITY;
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

/*
 * Complete the trusted initial-user handoff. This is deliberately limited to
 * a fresh, root-mounted process with no live threads: image admission, first
 * CPL3 frame construction, and run-queue publication form one ordered path.
 * A failed enqueue reaps the newly-created thread instead of leaking its
 * supervisor stack or leaving a half-published user task.
 */
int pros_init_start(struct pros_vfs_mount *mount,
                    struct pros_process *process,
                    const struct pros_file_security_metadata *metadata,
                    struct pros_elf_load_result *result,
                    struct pros_thread *thread,
                    uint64_t tid)
{
    if (!mount || !process || !metadata || !result || !thread || tid == 0u)
        return PROS_INIT_EINVAL;
    if (!mount->active)
        return PROS_INIT_EIO;
    if (process_state(process) != PROS_PROCESS_READY ||
        process->quarantined || process->reaping ||
        process->exec_authorized || process->user_entry ||
        process->user_stack_top || process_root_mount(process) != mount ||
        thread_process_has_live(process) || thread_process_is_current(process) ||
        thread->next || thread->prev || thread->registry_next ||
        thread->process || thread->kernel_stack_base ||
        thread->interrupt_frame || thread->wait_channel ||
        thread->blocked_object || thread->blocked_syscall ||
        thread->owner_kind != 0u || thread->state != PROS_THREAD_NEW)
        return PROS_INIT_EINVAL;

    int rc = pros_init_load(mount, process, metadata, result);
    if (rc != PROS_INIT_OK)
        return rc;
    if (process->exec_authorized != 1u) {
        /* Successful load must be rolled back if launch authority is absent. */
        if (pros_elf_unload(process, result) != PROS_ELF_OK)
            return PROS_INIT_EIO;
        return PROS_INIT_ESECURITY;
    }

    if (thread_init_user(thread, process, tid) != 0) {
        /* A failed first-thread construction must not leave launch authority reusable. */
        process->exec_authorized = 0u;
        if (pros_elf_unload(process, result) != PROS_ELF_OK)
            return PROS_INIT_EIO;
        return PROS_INIT_EIO;
    }
    if (thread_enqueue(thread) != 0) {
        if (thread_set_state(thread, PROS_THREAD_DEAD) != 0 ||
            thread_reap_process(process) != 0)
            return PROS_INIT_EIO;
        *thread = (struct pros_thread){0};
        if (pros_elf_unload(process, result) != PROS_ELF_OK)
            return PROS_INIT_EIO;
        return PROS_INIT_EIO;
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
    struct pros_thread untouched_thread = {0};

    if (pros_init_load(0, process, &metadata, &result) != PROS_INIT_EINVAL)
        return -1;
    if (pros_init_start(0, process, &metadata, &result,
                        &untouched_thread, 1u) != PROS_INIT_EINVAL ||
        untouched_thread.kernel_stack_base || untouched_thread.registry_next)
        return -2;
    inactive.active = 0u;
    if (pros_init_load(&inactive, process, &metadata, &result) != PROS_INIT_EIO)
        return -3;
    if (pros_init_start(&inactive, process, &metadata, &result,
                        &untouched_thread, 1u) != PROS_INIT_EIO ||
        untouched_thread.kernel_stack_base || untouched_thread.registry_next)
        return -4;
    return PROS_INIT_OK;
}
