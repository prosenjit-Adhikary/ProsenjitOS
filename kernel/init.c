#include "init.h"
#include "heap.h"
#include "init_manifest.h"
#include "thread.h"
#include "vfs.h"

static int init_read_open_file(struct pros_vfs_file *file,
                                uint8_t *buffer,
                                uint64_t expected_length,
                                uint64_t maximum_length)
{
    uint64_t total = 0u;

    if (!file || !file->vnode || !buffer || expected_length == 0u ||
        expected_length > maximum_length || expected_length > UINT32_MAX ||
        file->vnode->type != PROS_VFS_NODE_FILE ||
        file->vnode->size != expected_length)
        return PROS_INIT_EINVAL;

    while (total < expected_length) {
        uint32_t want = (uint32_t)((expected_length - total) > 65536u
                                   ? 65536u : expected_length - total);
        uint32_t got = 0u;
        int read_rc = vfs_file_read(file, buffer + total, want, &got);
        if (read_rc != PROS_VFS_OK || got == 0u || got > want)
            return PROS_INIT_EIO;
        total += got;
    }
    return PROS_INIT_OK;
}

static int pros_native_load(struct pros_process *process,
                             const char *image_path,
                             const char *manifest_path,
                             uint16_t expected_purpose,
                             const char *const *argv, uint32_t argc,
                             const char *const *envp, uint32_t envc,
                             struct pros_elf_load_result *result)
{
    struct pros_vfs_mount *mount = 0;
    struct pros_vfs_vnode *root = 0;
    struct pros_vfs_vnode *cwd = 0;
    struct pros_vfs_file image_file = {0};
    struct pros_vfs_file manifest_file = {0};
    struct pros_vfs_exec_snapshot image_snapshot = {0};
    struct pros_init_manifest manifest = {0};
    struct pros_init_authorization authorization = {0};
    uint8_t manifest_bytes[PROS_INIT_MANIFEST_BYTES];
    uint8_t *image = 0;
    uint64_t image_length = 0u;
    uint64_t manifest_length = 0u;
    int image_open = 0;
    int manifest_open = 0;
    int rc = PROS_INIT_EINVAL;

    if (!process || !result || !image_path || !manifest_path ||
        image_path[0] == '\0' || manifest_path[0] == '\0' ||
        (expected_purpose != PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE &&
         expected_purpose != PROS_INIT_MANIFEST_PURPOSE_NATIVE_APP))
        return PROS_INIT_EINVAL;
    uint32_t initial_state = process_state(process);
    if (expected_purpose == PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE) {
        if (initial_state != PROS_PROCESS_READY)
            return PROS_INIT_EINVAL;
    } else if (initial_state != PROS_PROCESS_NEW ||
               __atomic_load_n(&process->staged, __ATOMIC_ACQUIRE) != 1u ||
               !process->parent ||
               process->parent->pid != PROS_INIT_SUPERVISOR_PID ||
               __atomic_load_n(&process->parent->execution_authority_valid,
                               __ATOMIC_ACQUIRE) == 0u ||
               process_exec_state(process->parent) != PROS_EXEC_SPENT) {
        return PROS_INIT_EINVAL;
    }

    if (process_vfs_context_acquire(process, &mount, &root, &cwd) != 0)
        return PROS_INIT_ENOENT;
    if (!mount || mount->active != 1u || !root || !cwd ||
        root->mount != mount || cwd->mount != mount ||
        root->type != PROS_VFS_NODE_DIRECTORY ||
        cwd->type != PROS_VFS_NODE_DIRECTORY) {
        rc = PROS_INIT_EIO;
        goto out;
    }

    /*
     * Resolve /init within this process's root and use its own kernel-derived
     * filesystem identity. The provider snapshot serializes the complete read
     * against writes/truncates; these exact bytes are then verified and loaded.
     */
    if (vfs_process_exec_open_for_process(process, mount, root, cwd, image_path,
                                          &image_file) != PROS_VFS_OK) {
        rc = PROS_INIT_ENOENT;
        goto out;
    }
    image_open = 1;
    if (!image_file.vnode ||
        image_file.vnode->type != PROS_VFS_NODE_FILE) {
        rc = PROS_INIT_EFORMAT;
        goto out;
    }
    image_length = image_file.vnode->size;
    uint64_t image_maximum = expected_purpose ==
        PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE
        ? PROS_INIT_IMAGE_MAX : PROS_INIT_MANIFEST_MAX_IMAGE_BYTES;
    if (image_length == 0u || image_length > image_maximum ||
        image_length > UINT32_MAX) {
        rc = image_length > image_maximum ? PROS_INIT_EOVERFLOW
                                          : PROS_INIT_EFORMAT;
        goto out;
    }
    if (vfs_file_exec_snapshot(&image_file, image_maximum, &image_snapshot) != PROS_VFS_OK ||
        !image_snapshot.data || image_snapshot.size != image_length) {
        rc = PROS_INIT_EIO;
        goto out;
    }
    image = image_snapshot.data;
    if (vfs_file_close(&image_file) != PROS_VFS_OK) {
        /* Keep ownership marked so the common cleanup path retries close. */
        rc = PROS_INIT_EIO;
        goto out;
    }
    image_open = 0;

    if (vfs_process_read_open_for_process(process, mount, root, cwd,
                                           manifest_path, &manifest_file) !=
        PROS_VFS_OK) {
        rc = PROS_INIT_ESECURITY;
        goto out;
    }
    manifest_open = 1;
    if (!manifest_file.vnode ||
        manifest_file.vnode->type != PROS_VFS_NODE_FILE ||
        manifest_file.vnode->size != PROS_INIT_MANIFEST_BYTES) {
        rc = PROS_INIT_ESECURITY;
        goto out;
    }
    manifest_length = manifest_file.vnode->size;
    if (init_read_open_file(&manifest_file, manifest_bytes, manifest_length,
                            PROS_INIT_MANIFEST_BYTES) != PROS_INIT_OK) {
        rc = PROS_INIT_EIO;
        goto out;
    }
    if (vfs_file_close(&manifest_file) != PROS_VFS_OK) {
        /* Keep ownership marked so the common cleanup path retries close. */
        rc = PROS_INIT_EIO;
        goto out;
    }
    manifest_open = 0;

    if (pros_init_manifest_parse(manifest_bytes, sizeof(manifest_bytes),
                                 &manifest) != PROS_INIT_MANIFEST_OK) {
        rc = PROS_INIT_ESECURITY;
        goto out;
    }
    if (manifest.purpose != expected_purpose) {
        rc = PROS_INIT_ESECURITY;
        goto out;
    }
    if (pros_elf_validate(image, image_length) != PROS_ELF_OK) {
        rc = PROS_INIT_EFORMAT;
        goto out;
    }
    if (pros_init_manifest_authorize(&manifest, process, image, image_length,
                                     &authorization) != PROS_INIT_MANIFEST_OK) {
        rc = PROS_INIT_ESECURITY;
        goto out;
    }

    /*
     * Successful authorization transfers exclusive ownership of the snapshot
     * allocation into the one-shot token. Disown the VFS wrapper immediately;
     * the loader consumes/frees it, or common cleanup retires an unconsumed
     * token through pros_init_authorization_clear().
     */
    image_snapshot.data = 0;
    image_snapshot.size = 0u;

    /* The manifest token is one-shot and pins this exact process during load. */
    {
        int load_rc = pros_elf_load_authorized_with_args(
            process, image, image_length, expected_purpose,
            &authorization, argv, argc, envp, envc, result);
        rc = load_rc == PROS_ELF_OK ? PROS_INIT_OK :
             (load_rc == PROS_ELF_ENOMEM ? PROS_INIT_ENOMEM :
                                           PROS_INIT_ESECURITY);
    }

out:
    if (image_open)
        (void)vfs_file_close(&image_file);
    if (manifest_open)
        (void)vfs_file_close(&manifest_file);
    pros_init_authorization_clear(&authorization);
    vfs_exec_snapshot_release(&image_snapshot);
    if (cwd)
        (void)vfs_vnode_put(cwd);
    if (root)
        (void)vfs_vnode_put(root);
    return rc;
}

int pros_init_load(struct pros_process *process,
                   struct pros_elf_load_result *result)
{
    return pros_native_load(process, "/init", "/init.manifest",
        PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE, 0, 0u, 0, 0u, result);
}

/*
 * Abort a partially published init thread before releasing its executable
 * mappings. Every cleanup result is authoritative: if thread teardown or
 * image unmap cannot be proven complete, leave all surviving ownership in
 * place and permanently remove the process from executable admission.
 */
static int pros_init_start_rollback(struct pros_process *process,
                                    struct pros_elf_load_result *result,
                                    int original_error)
{
    if (thread_terminate_process(process) != 0 ||
        thread_reap_process(process) != 0) {
        (void)process_exec_poison(process);
        return PROS_INIT_EROLLBACK;
    }

    int unload_rc = pros_elf_unload(process, result);
    if (unload_rc != PROS_ELF_OK) {
        (void)process_exec_poison(process);
        return PROS_INIT_EROLLBACK;
    }
    return original_error;
}


int pros_init_start(struct pros_process *process,
                    struct pros_elf_load_result *result,
                    struct pros_thread *thread,
                    uint64_t tid,
                    uint64_t cpu_affinity_mask)
{
    int rc;

    if (!process || !result || !thread || tid == 0u ||
        cpu_affinity_mask == 0u)
        return PROS_INIT_EINVAL;

    rc = pros_init_load(process, result);
    if (rc != PROS_INIT_OK)
        return rc;

    if (thread_init_user(thread, process, tid) != 0)
        return pros_init_start_rollback(process, result, PROS_INIT_EIO);

    /* The authenticated init task is pinned before queue publication. */
    thread->cpu_affinity_mask = cpu_affinity_mask;

    if (thread_enqueue_first(thread) != 0)
        return pros_init_start_rollback(process, result, PROS_INIT_EIO);

    return PROS_INIT_OK;
}

/*
 * Kernel-internal Manifest v2 spawn transaction. The only permitted caller is the
 * authenticated /init supervisor. Artifact verification and parent-delegated
 * authority are completed before the first user thread is published.
 */
int pros_native_spawn(struct pros_process *parent,
                      struct pros_process *child,
                      const char *image_path,
                      const char *manifest_path,
                      const char *const *argv, uint32_t argc,
                      const char *const *envp, uint32_t envc,
                      struct pros_elf_load_result *result,
                      struct pros_thread *thread,
                      uint64_t tid,
                      uint64_t cpu_affinity_mask)
{
    if (!parent || !child || !image_path || !manifest_path || !result ||
        !thread || tid == 0u || cpu_affinity_mask == 0u ||
        argc > 64u || envc > 64u ||
        (argc != 0u && !argv) || (envc != 0u && !envp) ||
        process_lookup(PROS_INIT_SUPERVISOR_PID) != parent ||
        process_state(parent) == PROS_PROCESS_DEAD ||
        __atomic_load_n(&parent->execution_authority_valid,
                        __ATOMIC_ACQUIRE) == 0u ||
        process_exec_state(parent) != PROS_EXEC_SPENT ||
        (process_state(parent) != PROS_PROCESS_READY &&
         process_state(parent) != PROS_PROCESS_RUNNING))
        return PROS_INIT_EINVAL;

    if (process_create_staged_auto(parent, child, PROS_SECURITY_LIMITED) != 0)
        return PROS_INIT_EIO;

    int rc = pros_native_load(child, image_path, manifest_path,
                              PROS_INIT_MANIFEST_PURPOSE_NATIVE_APP,
                              argv, argc, envp, envc, result);
    if (rc != PROS_INIT_OK) {
        if (process_exec_state(child) == PROS_EXEC_POISONED)
            return PROS_INIT_EROLLBACK; /* Keep hidden ownership quarantined. */
        return process_abort_staged(child) == 0 ? rc : PROS_INIT_EROLLBACK;
    }

    if (thread_init_user(thread, child, tid) != 0) {
        rc = pros_init_start_rollback(child, result, PROS_INIT_EIO);
        if (process_exec_state(child) != PROS_EXEC_POISONED &&
            process_abort_staged(child) != 0)
            return PROS_INIT_EROLLBACK;
        return rc;
    }
    thread->cpu_affinity_mask = cpu_affinity_mask;

    if (process_commit_staged(child) != 0) {
        rc = pros_init_start_rollback(child, result, PROS_INIT_EIO);
        if (process_exec_state(child) != PROS_EXEC_POISONED &&
            process_abort_staged(child) != 0)
            return PROS_INIT_EROLLBACK;
        return rc;
    }

    if (thread_enqueue_first(thread) != 0) {
        rc = pros_init_start_rollback(child, result, PROS_INIT_EIO);
        if (process_exec_state(child) == PROS_EXEC_POISONED)
            return PROS_INIT_EROLLBACK;
        if (process_exit(child, (int32_t)PROS_INIT_EIO) != 0)
            return PROS_INIT_EROLLBACK;
        return rc;
    }
    return PROS_INIT_OK;
}

int pros_init_selftest(void)
{
    struct pros_elf_load_result result = {0};
    if (pros_init_load(0, &result) != PROS_INIT_EINVAL)
        return -1;
    if (pros_init_start(0, &result, 0, 0u, 0u) != PROS_INIT_EINVAL)
        return -2;
    return PROS_INIT_OK;
}
