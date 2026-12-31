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

int pros_init_load(struct pros_process *process,
                   struct pros_elf_load_result *result)
{
    struct pros_vfs_mount *mount = 0;
    struct pros_vfs_vnode *root = 0;
    struct pros_vfs_vnode *cwd = 0;
    struct pros_vfs_file image_file = {0};
    struct pros_vfs_file manifest_file = {0};
    struct pros_init_manifest manifest = {0};
    struct pros_init_authorization authorization = {0};
    uint8_t manifest_bytes[PROS_INIT_MANIFEST_BYTES];
    uint8_t *image = 0;
    uint64_t image_length = 0u;
    uint64_t manifest_length = 0u;
    int image_open = 0;
    int manifest_open = 0;
    int rc = PROS_INIT_EINVAL;

    if (!process || !result || process_state(process) != PROS_PROCESS_READY)
        return PROS_INIT_EINVAL;

    if (process_vfs_context_acquire(process, &mount, &root, &cwd) != 0)
        return PROS_INIT_ENOENT;
    if (!mount || mount->active != 1u || !root || !cwd ||
        root->mount != mount || cwd->mount != mount ||
        root->type != PROS_VFS_NODE_DIRECTORY ||
        cwd->type != PROS_VFS_NODE_DIRECTORY) {
        rc = PROS_INIT_EIO;
        goto out;
    }

    if (vfs_kernel_file_open(mount, "/init", PROS_VFS_O_READ,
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
    if (image_length == 0u || image_length > PROS_INIT_IMAGE_MAX ||
        image_length > PROS_INIT_MANIFEST_MAX_IMAGE_BYTES ||
        image_length > UINT32_MAX) {
        rc = image_length > PROS_INIT_IMAGE_MAX ? PROS_INIT_EOVERFLOW
                                                : PROS_INIT_EFORMAT;
        goto out;
    }

    image = (uint8_t *)kmalloc(image_length);
    if (!image) {
        rc = PROS_INIT_ENOMEM;
        goto out;
    }
    {
        uint64_t total = 0u;
        while (total < image_length) {
            uint32_t want = (uint32_t)((image_length - total) > 65536u
                                       ? 65536u : image_length - total);
            uint32_t got = 0u;
            if (vfs_file_read(&image_file, image + total, want, &got) !=
                    PROS_VFS_OK || got == 0u || got > want) {
                rc = PROS_INIT_EIO;
                goto out;
            }
            total += got;
        }
    }
    if (vfs_file_close(&image_file) != PROS_VFS_OK) {
        /* Keep ownership marked so the common cleanup path retries close. */
        rc = PROS_INIT_EIO;
        goto out;
    }
    image_open = 0;

    if (vfs_kernel_file_open(mount, "/init.manifest", PROS_VFS_O_READ,
                             &manifest_file) != PROS_VFS_OK) {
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
    if (pros_elf_validate(image, image_length) != PROS_ELF_OK) {
        rc = PROS_INIT_EFORMAT;
        goto out;
    }
    int authorize_rc = pros_init_manifest_authorize(
        &manifest, process, image, image_length, &authorization);
    if (authorize_rc != PROS_INIT_MANIFEST_OK) {
        rc = authorize_rc == PROS_INIT_MANIFEST_ENOMEM
            ? PROS_INIT_ENOMEM : PROS_INIT_ESECURITY;
        goto out;
    }

    /*
     * Authorization has taken exclusive ownership of the heap image buffer.
     * Keep only its pointer value as the token identity; from this point the
     * init path must not inspect, modify, or free the buffer.
     */
    const uint8_t *authorized_image_cookie = image;
    image = 0;

    /* The manifest token is one-shot and pins this exact process during load. */
    {
        int load_rc = pros_elf_load_init_authorized(
            process, authorized_image_cookie, image_length, &authorization,
            result);
        rc = load_rc == PROS_ELF_OK ? PROS_INIT_OK :
             (load_rc == PROS_ELF_ENOMEM ? PROS_INIT_ENOMEM :
              (load_rc == PROS_ELF_EROLLBACK ? PROS_INIT_EROLLBACK :
                                               PROS_INIT_ESECURITY));
    }

out:
    if (image_open)
        (void)vfs_file_close(&image_file);
    if (manifest_open)
        (void)vfs_file_close(&manifest_file);
    if (image)
        kfree(image);
    if (cwd)
        (void)vfs_vnode_put(cwd);
    if (root)
        (void)vfs_vnode_put(root);
    return rc;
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

int pros_init_selftest(void)
{
    struct pros_elf_load_result result = {0};
    if (pros_init_load(0, &result) != PROS_INIT_EINVAL)
        return -1;
    if (pros_init_start(0, &result, 0, 0u, 0u) != PROS_INIT_EINVAL)
        return -2;
    return PROS_INIT_OK;
}
