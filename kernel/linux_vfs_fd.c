#include "linux_vfs_fd.h"

#include "heap.h"
#include "process.h"

#include <stddef.h>

static void linux_vfs_description_finalizer(struct pros_object *object,
                                            void *context)
{
    (void)context;
    kfree(object);
}

static int linux_vfs_callback_begin(uint64_t *saved_flags)
{
    uint64_t flags;
    if (!saved_flags || !process_vfs_callback_context_safe())
        return PROS_VFS_EBUSY;
    __asm__ volatile ("pushfq; popq %0" : "=r"(flags) :: "memory");
    if ((flags & (1ULL << 9)) == 0u)
        __asm__ volatile ("sti" ::: "memory");
    *saved_flags = flags;
    return PROS_VFS_OK;
}

static void linux_vfs_callback_end(uint64_t saved_flags)
{
    if (saved_flags & (1ULL << 9))
        __asm__ volatile ("sti" ::: "memory");
    else
        __asm__ volatile ("cli" ::: "memory");
}

int pros_linux_vfs_description_create(
    struct pros_vfs_file *opened_file,
    struct pros_linux_vfs_description **description_out)
{
    struct pros_linux_vfs_description *description;
    if (description_out)
        *description_out = 0;
    if (!opened_file || !description_out || !opened_file->open ||
        !opened_file->mount || !opened_file->mount->active ||
        !opened_file->vnode || !opened_file->vnode->initialized ||
        opened_file->vnode->type != PROS_VFS_NODE_FILE ||
        opened_file->vnode->mount != opened_file->mount ||
        opened_file->vnode->file_ops != opened_file->ops ||
        !opened_file->ops || !opened_file->ops->close ||
        opened_file->operation_busy != 0u ||
        (opened_file->flags & ~(PROS_VFS_O_READ | PROS_VFS_O_WRITE |
                                PROS_VFS_O_CREATE | PROS_VFS_O_APPEND |
                                PROS_VFS_O_EXEC)) != 0u ||
        vfs_auth_context_validate(&opened_file->auth) != PROS_VFS_OK)
        return PROS_VFS_EINVAL;

    description = (struct pros_linux_vfs_description *)
        kmalloc(sizeof(*description));
    if (!description)
        return PROS_VFS_ENOSPC;

    for (uint64_t i = 0u; i < sizeof(*description); ++i)
        ((uint8_t *)description)[i] = 0u;
    object_init(&description->object, PROS_OBJECT_FILE);
    description->object.subtype =
        PROS_OBJECT_SUBTYPE_LINUX_VFS_DESCRIPTION;
    if (object_set_finalizer(&description->object,
                             linux_vfs_description_finalizer, 0) != 0) {
        kfree(description);
        return PROS_VFS_EIO;
    }

    description->file = *opened_file;
    description->lock.word = 0u;
    description->descriptor_refs = 0u;
    description->operation_pins = 0u;
    description->state = PROS_LINUX_VFS_DESC_LIVE;
    *opened_file = (struct pros_vfs_file){0};
    *description_out = description;
    return PROS_VFS_OK;
}

int pros_linux_vfs_description_retain_descriptor(
    struct pros_linux_vfs_description *description)
{
    uint64_t irq;
    int rc = PROS_VFS_EIO;
    if (!description)
        return PROS_VFS_EINVAL;
    irq = pros_spin_lock_irqsave(&description->lock);
    if (description->state == PROS_LINUX_VFS_DESC_LIVE &&
        description->descriptor_refs != UINT32_MAX &&
        object_retain(&description->object) == 0) {
        ++description->descriptor_refs;
        rc = PROS_VFS_OK;
    } else if (description->descriptor_refs == UINT32_MAX) {
        rc = PROS_VFS_EOVERFLOW;
    } else if (description->state == PROS_LINUX_VFS_DESC_CLOSING) {
        rc = PROS_VFS_EBUSY;
    }
    pros_spin_unlock_irqrestore(&description->lock, irq);
    return rc;
}

int pros_linux_vfs_description_operation_begin(
    struct pros_linux_vfs_description *description)
{
    uint64_t irq;
    int rc = PROS_VFS_EIO;
    if (!description)
        return PROS_VFS_EINVAL;
    irq = pros_spin_lock_irqsave(&description->lock);
    if (description->state == PROS_LINUX_VFS_DESC_LIVE &&
        description->descriptor_refs != 0u &&
        description->operation_pins != UINT32_MAX &&
        object_retain(&description->object) == 0) {
        ++description->operation_pins;
        rc = PROS_VFS_OK;
    } else if (description->operation_pins == UINT32_MAX) {
        rc = PROS_VFS_EOVERFLOW;
    } else if (description->state == PROS_LINUX_VFS_DESC_CLOSING) {
        rc = PROS_VFS_EBUSY;
    }
    pros_spin_unlock_irqrestore(&description->lock, irq);
    return rc;
}

int pros_linux_vfs_description_operation_end(
    struct pros_linux_vfs_description *description)
{
    uint64_t irq;
    int rc;
    if (!description)
        return PROS_VFS_EINVAL;
    irq = pros_spin_lock_irqsave(&description->lock);
    if (description->operation_pins == 0u ||
        description->state == PROS_LINUX_VFS_DESC_CLOSED) {
        pros_spin_unlock_irqrestore(&description->lock, irq);
        return PROS_VFS_EIO;
    }
    /*
     * Drop the generic lifetime reference before publishing pin-count zero.
     * Otherwise a concurrent final close could observe zero pins, release the
     * owner reference, and race this delayed object_release().
     */
    rc = object_release(&description->object) == 0 ?
         PROS_VFS_OK : PROS_VFS_EIO;
    if (rc == PROS_VFS_OK)
        --description->operation_pins;
    pros_spin_unlock_irqrestore(&description->lock, irq);
    return rc;
}

static int linux_vfs_description_read_impl(
    struct pros_linux_vfs_description *description,
    void *buffer, uint32_t length, uint32_t *bytes_read)
{
    uint64_t saved_flags;
    int rc = linux_vfs_callback_begin(&saved_flags);
    if (rc != PROS_VFS_OK)
        return rc;
    rc = vfs_file_read(&description->file, buffer, length, bytes_read);
    linux_vfs_callback_end(saved_flags);
    return rc;
}

static int linux_vfs_description_write_impl(
    struct pros_linux_vfs_description *description,
    const void *buffer, uint32_t length, uint32_t *bytes_written)
{
    uint64_t saved_flags;
    int rc = linux_vfs_callback_begin(&saved_flags);
    if (rc != PROS_VFS_OK)
        return rc;
    rc = vfs_file_write(&description->file, buffer, length, bytes_written);
    linux_vfs_callback_end(saved_flags);
    return rc;
}

int pros_linux_vfs_description_read(
    struct pros_linux_vfs_description *description,
    void *buffer, uint32_t length, uint32_t *bytes_read)
{
    int rc;
    if (bytes_read)
        *bytes_read = 0u;
    rc = pros_linux_vfs_description_operation_begin(description);
    if (rc != PROS_VFS_OK)
        return rc;
    rc = linux_vfs_description_read_impl(description, buffer, length,
                                         bytes_read);
    if (pros_linux_vfs_description_operation_end(description) != PROS_VFS_OK &&
        rc == PROS_VFS_OK)
        rc = PROS_VFS_EIO;
    return rc;
}

int pros_linux_vfs_description_write(
    struct pros_linux_vfs_description *description,
    const void *buffer, uint32_t length, uint32_t *bytes_written)
{
    int rc;
    if (bytes_written)
        *bytes_written = 0u;
    rc = pros_linux_vfs_description_operation_begin(description);
    if (rc != PROS_VFS_OK)
        return rc;
    rc = linux_vfs_description_write_impl(description, buffer, length,
                                          bytes_written);
    if (pros_linux_vfs_description_operation_end(description) != PROS_VFS_OK &&
        rc == PROS_VFS_OK)
        rc = PROS_VFS_EIO;
    return rc;
}

int pros_linux_vfs_description_seek(
    struct pros_linux_vfs_description *description, uint64_t position)
{
    int rc = pros_linux_vfs_description_operation_begin(description);
    if (rc != PROS_VFS_OK)
        return rc;
    rc = vfs_file_seek(&description->file, position);
    if (pros_linux_vfs_description_operation_end(description) != PROS_VFS_OK &&
        rc == PROS_VFS_OK)
        rc = PROS_VFS_EIO;
    return rc;
}

int pros_linux_vfs_description_close_begin(
    struct pros_linux_vfs_description *description)
{
    uint64_t irq;
    if (!description)
        return PROS_VFS_EINVAL;
    irq = pros_spin_lock_irqsave(&description->lock);
    if (description->state != PROS_LINUX_VFS_DESC_LIVE ||
        description->descriptor_refs == 0u) {
        pros_spin_unlock_irqrestore(&description->lock, irq);
        return PROS_VFS_EBUSY;
    }
    if (description->descriptor_refs > 1u) {
        int rc = object_release(&description->object) == 0 ?
                 PROS_VFS_OK : PROS_VFS_EIO;
        if (rc == PROS_VFS_OK)
            --description->descriptor_refs;
        pros_spin_unlock_irqrestore(&description->lock, irq);
        return rc == PROS_VFS_OK ? PROS_LINUX_VFS_CLOSE_NONFINAL : rc;
    }
    if (description->operation_pins != 0u) {
        pros_spin_unlock_irqrestore(&description->lock, irq);
        return PROS_VFS_EBUSY;
    }
    description->state = PROS_LINUX_VFS_DESC_CLOSING;
    pros_spin_unlock_irqrestore(&description->lock, irq);
    return PROS_LINUX_VFS_CLOSE_FINAL;
}

int pros_linux_vfs_description_close_finish(
    struct pros_linux_vfs_description *description)
{
    uint64_t irq;
    uint64_t saved_flags;
    int rc;
    if (!description)
        return PROS_VFS_EINVAL;
    irq = pros_spin_lock_irqsave(&description->lock);
    if (description->state != PROS_LINUX_VFS_DESC_CLOSING ||
        description->descriptor_refs != 1u ||
        description->operation_pins != 0u) {
        pros_spin_unlock_irqrestore(&description->lock, irq);
        return PROS_VFS_EBUSY;
    }
    pros_spin_unlock_irqrestore(&description->lock, irq);

    rc = linux_vfs_callback_begin(&saved_flags);
    if (rc == PROS_VFS_OK) {
        rc = vfs_file_close(&description->file);
        linux_vfs_callback_end(saved_flags);
    }

    irq = pros_spin_lock_irqsave(&description->lock);
    if (description->state == PROS_LINUX_VFS_DESC_CLOSING)
        description->state = rc == PROS_VFS_OK ?
            PROS_LINUX_VFS_DESC_CLOSED : PROS_LINUX_VFS_DESC_LIVE;
    else if (rc == PROS_VFS_OK)
        rc = PROS_VFS_EIO;
    pros_spin_unlock_irqrestore(&description->lock, irq);
    return rc;
}

int pros_linux_vfs_description_close_commit(
    struct pros_linux_vfs_description *description)
{
    uint64_t irq;
    int rc;
    if (!description)
        return PROS_VFS_EINVAL;
    irq = pros_spin_lock_irqsave(&description->lock);
    if (description->state != PROS_LINUX_VFS_DESC_CLOSED ||
        description->descriptor_refs != 1u ||
        description->operation_pins != 0u) {
        pros_spin_unlock_irqrestore(&description->lock, irq);
        return PROS_VFS_EBUSY;
    }
    rc = object_release(&description->object) == 0 ?
         PROS_VFS_OK : PROS_VFS_EIO;
    if (rc == PROS_VFS_OK)
        description->descriptor_refs = 0u;
    pros_spin_unlock_irqrestore(&description->lock, irq);
    if (rc != PROS_VFS_OK)
        return rc;
    return object_release_owner(&description->object) == 0 ?
           PROS_VFS_OK : PROS_VFS_EIO;
}

int pros_linux_vfs_description_release_descriptor(
    struct pros_linux_vfs_description *description)
{
    int rc = pros_linux_vfs_description_close_begin(description);
    if (rc == PROS_LINUX_VFS_CLOSE_NONFINAL)
        return PROS_VFS_OK;
    if (rc != PROS_LINUX_VFS_CLOSE_FINAL)
        return rc;
    rc = pros_linux_vfs_description_close_finish(description);
    if (rc != PROS_VFS_OK)
        return rc;
    return pros_linux_vfs_description_close_commit(description);
}

/* Deterministic provider used only by the typed-description lifecycle test. */
static uint32_t description_test_close_calls;
static uint8_t description_test_fail_close;
static uint64_t description_test_last_offset;
static uint8_t description_test_callback_if_seen;

static int description_test_close(struct pros_vfs_file *file)
{
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0" : "=r"(flags) :: "memory");
    description_test_callback_if_seen =
        (flags & (1ULL << 9)) != 0u ? 1u : 0u;
    ++description_test_close_calls;
    if (!file || !description_test_callback_if_seen)
        return PROS_VFS_EIO;
    if (description_test_fail_close) {
        description_test_fail_close = 0u;
        return PROS_VFS_EIO;
    }
    return PROS_VFS_OK;
}

static int description_test_read64(struct pros_vfs_file *file,
                                   uint64_t offset, uint32_t length,
                                   void *buffer)
{
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0" : "=r"(flags) :: "memory");
    description_test_callback_if_seen =
        (flags & (1ULL << 9)) != 0u ? 1u : 0u;
    if (!file || !buffer || length == 0u ||
        !description_test_callback_if_seen)
        return PROS_VFS_EIO;
    description_test_last_offset = offset;
    ((uint8_t *)buffer)[0] = 0xA5u;
    return 1;
}

int pros_linux_vfs_description_selftest(void)
{
    static const struct pros_vfs_file_ops file_ops = {
        .close = description_test_close,
        .read64 = description_test_read64
    };
    static const struct pros_vfs_vnode_ops vnode_ops = {0};
    struct pros_vfs_mount mount = {0};
    struct pros_vfs_vnode vnode;
    struct pros_vfs_file file = {0};
    struct pros_linux_vfs_description *description = 0;
    uint8_t byte = 0u;
    uint32_t bytes_read = 0u;
    const uint64_t offset = 0x100000123ULL;

    mount.active = 1u;
    description_test_close_calls = 0u;
    description_test_fail_close = 0u;
    description_test_last_offset = 0u;
    description_test_callback_if_seen = 0u;

    if (vfs_vnode_init(&vnode, &mount, 0, PROS_VFS_NODE_FILE,
                       &vnode_ops, &file_ops, 0, 1u) != PROS_VFS_OK ||
        vfs_file_init(&file, &mount, &file_ops, 0, PROS_VFS_O_READ) !=
            PROS_VFS_OK)
        return -1;
    file.vnode = &vnode;
    file.auth.uid = 0u;
    file.auth.gid = 0u;
    file.auth.valid = 1u;
    file.auth.privileged = 1u;

    if (pros_linux_vfs_description_create(&file, &description) !=
            PROS_VFS_OK ||
        file.open || !description ||
        pros_linux_vfs_description_retain_descriptor(description) !=
            PROS_VFS_OK ||
        pros_linux_vfs_description_retain_descriptor(description) !=
            PROS_VFS_OK)
        return -2;

    /* Both descriptor references address the same embedded VFS cursor. */
    if (pros_linux_vfs_description_seek(description, offset) != PROS_VFS_OK ||
        pros_linux_vfs_description_read(description, &byte, 1u,
                                        &bytes_read) != PROS_VFS_OK ||
        bytes_read != 1u || byte != 0xA5u ||
        description_test_last_offset != offset ||
        !description_test_callback_if_seen)
        return -3;

    if (pros_linux_vfs_description_operation_begin(description) !=
            PROS_VFS_OK ||
        pros_linux_vfs_description_release_descriptor(description) !=
            PROS_VFS_OK ||
        pros_linux_vfs_description_release_descriptor(description) !=
            PROS_VFS_EBUSY ||
        description_test_close_calls != 0u ||
        pros_linux_vfs_description_operation_end(description) !=
            PROS_VFS_OK)
        return -4;

    description_test_fail_close = 1u;
    if (pros_linux_vfs_description_release_descriptor(description) !=
            PROS_VFS_EIO ||
        description_test_close_calls != 1u ||
        !description_test_callback_if_seen ||
        !description->file.open ||
        description->descriptor_refs != 1u ||
        description->state != PROS_LINUX_VFS_DESC_LIVE)
        return -5;

    if (pros_linux_vfs_description_release_descriptor(description) !=
            PROS_VFS_OK ||
        description_test_close_calls != 2u ||
        !description_test_callback_if_seen)
        return -6;

    return PROS_VFS_OK;
}
