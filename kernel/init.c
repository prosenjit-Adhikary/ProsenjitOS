#include "init.h"
#include "heap.h"
#include "security_exec.h"

/* Immutable kernel trust anchor: raw Ed25519 key from the supplied PEM. */
static const uint8_t pros_init_trusted_ed25519_key[32] = {
    0x4d, 0xe6, 0x6a, 0x78, 0xf1, 0x0f, 0x70, 0xb3,
    0x9b, 0x9c, 0x82, 0x4a, 0xdd, 0xc1, 0x9a, 0xe2,
    0x12, 0x67, 0x16, 0x03, 0x43, 0xe9, 0x18, 0xc7,
    0x6d, 0x85, 0x66, 0xb1, 0x72, 0x29, 0xb5, 0xd5
};

#define PROS_INIT_SIGNATURE_BYTES 64u

static int init_open_regular_file(struct pros_vfs_mount *mount,
                                  const char *path,
                                  struct pros_vfs_file *file,
                                  uint64_t *length)
{
    if (!mount || !path || !file || !length)
        return PROS_INIT_EINVAL;
    *length = 0u;
    if (vfs_kernel_file_open(mount, path, PROS_VFS_O_READ, file) !=
        PROS_VFS_OK)
        return PROS_INIT_ENOENT;
    if (!file->vnode || file->vnode->type != PROS_VFS_NODE_FILE) {
        (void)vfs_file_close(file);
        return PROS_INIT_EFORMAT;
    }
    *length = file->vnode->size;
    return PROS_INIT_OK;
}

static int init_read_file(struct pros_vfs_file *file,
                          uint8_t *buffer, uint64_t length)
{
    uint64_t total = 0u;
    if (!file || !buffer || length == 0u)
        return PROS_INIT_EINVAL;
    while (total < length) {
        uint32_t want = (uint32_t)((length - total) > 65536u
                                   ? 65536u : (length - total));
        uint32_t got = 0u;
        int read_rc = vfs_file_read(file, buffer + total, want, &got);
        if (read_rc != PROS_VFS_OK || got == 0u || got > want)
            return PROS_INIT_EIO;
        total += got;
    }
    return PROS_INIT_OK;
}

static int init_verify_trusted_signature(
    const uint8_t *image, uint64_t length,
    const uint8_t *signature, uint64_t signature_length,
    struct pros_file_admission_record *admission)
{
    const struct pros_file_security_metadata metadata = {
        .format_valid = 1u,
        .signature_valid = 0u,
        .signature_present = 0u,
        .local_trusted = 0u,
        .local_denied = 0u,
        .reputation = PROS_FILE_REPUTATION_UNAVAILABLE,
        .provenance_known = 1u
    };

    if (!image || length == 0u || !signature || !admission ||
        signature_length != PROS_INIT_SIGNATURE_BYTES)
        return PROS_INIT_ESECURITY;

    if (pros_file_admission_evaluate_signed(
            image, length, PROS_SIGNATURE_ALGORITHM_ED25519,
            signature, signature_length,
            pros_init_trusted_ed25519_key,
            sizeof(pros_init_trusted_ed25519_key),
            &metadata, admission) != 0)
        return PROS_INIT_ESECURITY;

    if (admission->security.state != PROS_FILE_TRUSTED ||
        admission->security.action != PROS_FILE_ALLOW)
        return PROS_INIT_ESECURITY;
    return PROS_INIT_OK;
}

int pros_init_load(struct pros_process *process,
                   struct pros_elf_load_result *result)
{
    struct pros_rootfs_snapshot snapshot = {0};
    struct pros_vfs_file image_file = {0};
    struct pros_vfs_file signature_file = {0};
    struct pros_file_admission_record admission;
    struct pros_vfs_mount *mount;
    uint8_t signature[PROS_INIT_SIGNATURE_BYTES];
    uint8_t *image = 0;
    uint64_t image_length = 0u;
    uint64_t signature_length = 0u;
    int image_open = 0;
    int signature_open = 0;
    int rc = PROS_INIT_EINVAL;

    if (!process || !result)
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

    rc = init_open_regular_file(mount, "/init", &image_file, &image_length);
    if (rc != PROS_INIT_OK)
        goto out;
    image_open = 1;
    if (image_length == 0u || image_length > PROS_INIT_IMAGE_MAX ||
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
    rc = init_read_file(&image_file, image, image_length);
    if (rc != PROS_INIT_OK)
        goto out;
    if (vfs_file_close(&image_file) != PROS_VFS_OK) {
        image_open = 0;
        rc = PROS_INIT_EIO;
        goto out;
    }
    image_open = 0;

    rc = init_open_regular_file(mount, "/init.sig",
                                &signature_file, &signature_length);
    if (rc != PROS_INIT_OK)
        goto out;
    signature_open = 1;
    if (signature_length != PROS_INIT_SIGNATURE_BYTES) {
        rc = PROS_INIT_ESECURITY;
        goto out;
    }
    rc = init_read_file(&signature_file, signature, sizeof(signature));
    if (rc != PROS_INIT_OK)
        goto out;
    if (vfs_file_close(&signature_file) != PROS_VFS_OK) {
        signature_open = 0;
        rc = PROS_INIT_EIO;
        goto out;
    }
    signature_open = 0;

    rc = init_verify_trusted_signature(
        image, image_length, signature, sizeof(signature), &admission);
    if (rc != PROS_INIT_OK)
        goto out;

    {
        uint64_t quarantine_id = 0u;
        int exec_rc = pros_security_exec_admit(
            process, &admission, 0u, &quarantine_id);
        if (exec_rc != PROS_SECURITY_EXEC_ALLOW) {
            rc = PROS_INIT_ESECURITY;
            goto out;
        }
    }

    if (pros_elf_validate(image, image_length) != PROS_ELF_OK) {
        rc = PROS_INIT_EFORMAT;
        goto out;
    }

    if (pros_rootfs_snapshot_release(&snapshot) != PROS_ROOTFS_OK) {
        rc = PROS_INIT_EIO;
        goto out;
    }

    {
        int load_rc = pros_elf_load(process, image, image_length, result);
        rc = load_rc == PROS_ELF_OK ? PROS_INIT_OK :
             (load_rc == PROS_ELF_ENOMEM ? PROS_INIT_ENOMEM :
                                           PROS_INIT_EFORMAT);
    }

out:
    if (image_open)
        (void)vfs_file_close(&image_file);
    if (signature_open)
        (void)vfs_file_close(&signature_file);
    if (image)
        kfree(image);
    if (snapshot.active != 0u)
        (void)pros_rootfs_snapshot_release(&snapshot);
    return rc;
}

int pros_init_selftest(void)
{
    struct pros_elf_load_result result = {0};
    static const uint8_t rfc8032_empty_message_signature[64] = {
        0xe5,0x56,0x43,0x00,0xc3,0x60,0xac,0x72,
        0x90,0x86,0xe2,0xcc,0x80,0x6e,0x82,0x8a,
        0x84,0x87,0x7f,0x1e,0xb8,0xe5,0xd9,0x74,
        0xd8,0x73,0xe0,0x65,0x22,0x49,0x01,0x55,
        0x5f,0xb8,0x82,0x15,0x90,0xa3,0x3b,0xac,
        0xc6,0x1e,0x39,0x70,0x1c,0xf9,0xb4,0x6b,
        0xd2,0x5b,0xf5,0xf0,0x59,0x5b,0xbe,0x24,
        0x65,0x51,0x41,0x43,0x8e,0x7a,0x10,0x0b
    };
    enum pros_signature_result signature_result;

    /* A valid RFC vector for another key must not validate under this anchor. */
    if (pros_security_signature_verify(
            PROS_SIGNATURE_ALGORITHM_ED25519, 0, 0,
            rfc8032_empty_message_signature,
            sizeof(rfc8032_empty_message_signature),
            pros_init_trusted_ed25519_key,
            sizeof(pros_init_trusted_ed25519_key),
            &signature_result) != 0 ||
        signature_result != PROS_SIGNATURE_RESULT_INVALID)
        return -1;

    if (pros_init_load(0, &result) != PROS_INIT_EINVAL)
        return -2;
    return PROS_INIT_OK;
}
