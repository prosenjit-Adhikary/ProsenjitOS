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

int pros_linux_vfs_description_open(
    struct pros_vfs_mount *mount, const char *path, uint32_t open_flags,
    struct pros_linux_vfs_description **description_out)
{
    struct pros_linux_vfs_description *description;
    uint64_t saved_flags;
    uint64_t irq;
    int rc;
    if (description_out)
        *description_out = 0;
    if (!mount || !path || !description_out ||
        (open_flags & ~(PROS_VFS_O_READ | PROS_VFS_O_WRITE |
                        PROS_VFS_O_CREATE | PROS_VFS_O_APPEND)) != 0u ||
        (open_flags & (PROS_VFS_O_READ | PROS_VFS_O_WRITE)) == 0u ||
        ((open_flags & PROS_VFS_O_CREATE) != 0u &&
         (open_flags & PROS_VFS_O_WRITE) == 0u) ||
        ((open_flags & PROS_VFS_O_APPEND) != 0u &&
         (open_flags & PROS_VFS_O_WRITE) == 0u))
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

    /* Reserve the first descriptor reference before any provider callback. */
    irq = pros_spin_lock_irqsave(&description->lock);
    rc = object_retain(&description->object);
    if (rc == 0)
        description->descriptor_refs = 1u;
    pros_spin_unlock_irqrestore(&description->lock, irq);
    if (rc != 0) {
        (void)object_release_owner(&description->object);
        return PROS_VFS_EIO;
    }

    rc = linux_vfs_callback_begin(&saved_flags);
    if (rc == PROS_VFS_OK) {
        rc = vfs_file_open(mount, path, open_flags, &description->file);
        linux_vfs_callback_end(saved_flags);
    }
    if (rc != PROS_VFS_OK) {
        (void)object_release(&description->object);
        (void)object_release_owner(&description->object);
        return rc;
    }
    description->state = PROS_LINUX_VFS_DESC_LIVE;
    *description_out = description;
    return PROS_VFS_OK;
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

int pros_linux_vfs_description_read_commit(
    struct pros_linux_vfs_description *description,
    void *buffer, uint32_t length, uint32_t *bytes_read,
    pros_vfs_read_commit_fn commit, void *context)
{
    uint64_t saved_flags;
    int rc;
    if (bytes_read)
        *bytes_read = 0u;
    if (!commit)
        return PROS_VFS_EINVAL;
    rc = pros_linux_vfs_description_operation_begin(description);
    if (rc != PROS_VFS_OK)
        return rc;
    rc = linux_vfs_callback_begin(&saved_flags);
    if (rc == PROS_VFS_OK) {
        rc = vfs_file_read_commit(&description->file, buffer, length,
                                  bytes_read, commit, context);
        linux_vfs_callback_end(saved_flags);
    }
    if (pros_linux_vfs_description_operation_end(description) != PROS_VFS_OK &&
        rc == PROS_VFS_OK)
        rc = PROS_VFS_EIO;
    return rc;
}

int pros_linux_vfs_description_read(
    struct pros_linux_vfs_description *description,
    void *buffer, uint32_t length, uint32_t *bytes_read)
{
    uint64_t saved_flags;
    int rc;
    if (bytes_read)
        *bytes_read = 0u;
    rc = pros_linux_vfs_description_operation_begin(description);
    if (rc != PROS_VFS_OK)
        return rc;
    rc = linux_vfs_callback_begin(&saved_flags);
    if (rc == PROS_VFS_OK) {
        rc = vfs_file_read(&description->file, buffer, length, bytes_read);
        linux_vfs_callback_end(saved_flags);
    }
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
    uint64_t saved_flags;
    rc = linux_vfs_callback_begin(&saved_flags);
    if (rc == PROS_VFS_OK) {
        rc = vfs_file_write(&description->file, buffer, length,
                            bytes_written);
        linux_vfs_callback_end(saved_flags);
    }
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
    uint64_t saved_flags;
    rc = linux_vfs_callback_begin(&saved_flags);
    if (rc == PROS_VFS_OK) {
        rc = vfs_file_seek(&description->file, position);
        linux_vfs_callback_end(saved_flags);
    }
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
        description->operation_pins != 0u ||
        description->close_attempt != 0u) {
        pros_spin_unlock_irqrestore(&description->lock, irq);
        return PROS_VFS_EBUSY;
    }
    description->close_attempt = 1u;
    pros_spin_unlock_irqrestore(&description->lock, irq);

    rc = linux_vfs_callback_begin(&saved_flags);
    if (rc == PROS_VFS_OK) {
        rc = vfs_file_close(&description->file);
        linux_vfs_callback_end(saved_flags);
    }

    irq = pros_spin_lock_irqsave(&description->lock);
    description->close_attempt = 0u;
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
static struct pros_linux_vfs_description *description_test_reentrant_close;
static int description_test_reentrant_close_rc;

/* Roll back an opened fixture file if ownership transfer cannot complete. */
static int process_teardown_test_close_unowned_file(
    struct pros_vfs_file *file)
{
    uint64_t saved_flags;
    int rc;
    if (!file || !file->open)
        return PROS_VFS_OK;
    description_test_fail_close = 0u;
    rc = linux_vfs_callback_begin(&saved_flags);
    if (rc != PROS_VFS_OK)
        return rc;
    rc = vfs_file_close(file);
    linux_vfs_callback_end(saved_flags);
    return rc;
}

static int process_teardown_test_discard_description(
    struct pros_linux_vfs_description *description)
{
    if (!description ||
        pros_linux_vfs_description_retain_descriptor(description) !=
            PROS_VFS_OK)
        return PROS_VFS_EIO;
    description_test_fail_close = 0u;
    return pros_linux_vfs_description_release_descriptor(description);
}

static int description_test_close(struct pros_vfs_file *file)
{
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0" : "=r"(flags) :: "memory");
    description_test_callback_if_seen =
        (flags & (1ULL << 9)) != 0u ? 1u : 0u;
    ++description_test_close_calls;
    if (!file || !description_test_callback_if_seen)
        return PROS_VFS_EIO;
    if (description_test_reentrant_close)
        description_test_reentrant_close_rc =
            pros_linux_vfs_description_close_finish(
                description_test_reentrant_close);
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

static const struct pros_vfs_file_ops description_test_file_ops = {
    .close = description_test_close,
    .read64 = description_test_read64
};
static const struct pros_vfs_vnode_ops description_test_vnode_ops = {0};

static int description_test_open_file(
    struct pros_vfs_mount *mount, struct pros_vfs_vnode *vnode,
    struct pros_vfs_file *file)
{
    if (vfs_vnode_init(vnode, mount, 0, PROS_VFS_NODE_FILE,
                       &description_test_vnode_ops,
                       &description_test_file_ops, 0, 1u) != PROS_VFS_OK ||
        vfs_file_init(file, mount, &description_test_file_ops, 0,
                      PROS_VFS_O_READ | PROS_VFS_O_WRITE) != PROS_VFS_OK)
        return PROS_VFS_EIO;
    file->vnode = vnode;
    file->auth.uid = 0u;
    file->auth.gid = 0u;
    file->auth.valid = 1u;
    file->auth.privileged = 1u;
    return PROS_VFS_OK;
}


/*
 * Cross-layer process teardown fixture. The vnode is static because its
 * lifetime must cover process_exit()'s failed close and process_wait() retry.
 */
static struct pros_vfs_vnode process_teardown_test_vnode;

int pros_linux_vfs_process_teardown_test_install(
    struct pros_linux_fd_table *table, struct pros_vfs_mount *mount)
{
    struct pros_vfs_file file = {0};
    struct pros_linux_vfs_description *description = 0;
    int32_t fd;
    if (!table || !mount || !mount->active)
        return PROS_LINUX_FD_INVALID;
    description_test_close_calls = 0u;
    description_test_callback_if_seen = 0u;
    description_test_fail_close = 1u;
    process_teardown_test_vnode = (struct pros_vfs_vnode){0};
    if (description_test_open_file(mount, &process_teardown_test_vnode,
                                   &file) != PROS_VFS_OK)
        return PROS_LINUX_FD_INVALID;
    if (pros_linux_vfs_description_create(&file, &description) !=
        PROS_VFS_OK) {
        (void)process_teardown_test_close_unowned_file(&file);
        return PROS_LINUX_FD_INVALID;
    }
    fd = pros_linux_fd_install(table, &description->object,
        PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE, 0u, 0);
    if (fd == PROS_LINUX_FD_INVALID) {
        (void)process_teardown_test_discard_description(description);
        return PROS_LINUX_FD_INVALID;
    }
    return fd;
}

uint32_t pros_linux_vfs_process_teardown_test_close_calls(void)
{
    return description_test_close_calls;
}


int pros_linux_vfs_description_selftest(void)
{
    struct pros_vfs_mount mount = {0};
    struct pros_vfs_vnode vnode_parent, vnode_source, vnode_target, vnode_alloc;
    struct pros_vfs_vnode stress_vnode, partial_vnode;
    struct pros_vfs_file file_parent = {0}, file_source = {0}, file_target = {0};
    struct pros_vfs_file file_alloc = {0};
    struct pros_vfs_file stress_file = {0}, partial_file = {0};
    struct pros_linux_vfs_description *description = 0;
    struct pros_linux_vfs_description *alloc_description = 0;
    struct pros_linux_vfs_description *acquired = 0;
    struct pros_linux_vfs_description *source_description = 0;
    struct pros_linux_vfs_description *target_description = 0;
    struct pros_linux_vfs_description *stress_description = 0;
    struct pros_linux_vfs_description *partial_description = 0;
    struct pros_linux_fd_table parent_table, child_table, dup2_table;
    struct pros_linux_fd_table fixture_full_table;
    struct pros_linux_fd_table stress_table, partial_table;
    struct pros_object partial_generic_object;
    struct pros_object fixture_full_objects[PROS_LINUX_FD_MAX];
    uint64_t rights = 0u;
    uint32_t descriptor_flags = 0u;
    uint32_t bytes_read = 0u;
    uint8_t byte = 0u;
    int32_t parent_fd, duplicate_fd, source_fd, target_fd;
    const uint64_t offset = 0x100000123ULL;
    const uint64_t rw_rights = PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE;

    mount.active = 1u;
    description_test_close_calls = 0u;
    description_test_fail_close = 0u;
    description_test_last_offset = 0u;
    description_test_callback_if_seen = 0u;

    pros_linux_fd_table_init(&parent_table);
    pros_linux_fd_table_init(&child_table);
    pros_linux_fd_table_init(&dup2_table);

    if (description_test_open_file(&mount, &vnode_parent, &file_parent) !=
            PROS_VFS_OK ||
        pros_linux_vfs_description_create(&file_parent, &description) !=
            PROS_VFS_OK ||
        file_parent.open || !description)
        return -1;

    parent_fd = pros_linux_fd_install(
        &parent_table, &description->object, rw_rights,
        PROS_LINUX_FD_CLOEXEC, 0);
    if (parent_fd != 0)
        return -2;

    /*
     * Operation-pin underflow/overflow must fail without changing the
     * description's object lifetime reference or publishing a pin.
     */
    uint32_t object_refs_before = description->object.refcount;
    if (pros_linux_vfs_description_operation_end(description) != PROS_VFS_EIO)
        return -32;
    description->operation_pins = UINT32_MAX;
    if (pros_linux_vfs_description_operation_begin(description) !=
            PROS_VFS_EOVERFLOW ||
        description->operation_pins != UINT32_MAX ||
        description->object.refcount != object_refs_before)
        return -33;
    description->operation_pins = 0u;

    duplicate_fd = pros_linux_fd_dup(&parent_table, parent_fd, 0);
    if (duplicate_fd != 1)
        return -3;

    if (pros_linux_fd_acquire_vfs(&parent_table, parent_fd, rw_rights, &acquired,
                                  &rights, &descriptor_flags) != 0 ||
        acquired != description || rights != rw_rights ||
        descriptor_flags != PROS_LINUX_FD_CLOEXEC ||
        pros_linux_vfs_description_operation_end(acquired) != PROS_VFS_OK)
        return -4;
    acquired = description;
    rights = UINT64_MAX;
    descriptor_flags = UINT32_MAX;
    if (pros_linux_fd_acquire_vfs(&parent_table, parent_fd, 1ULL << 63,
            &acquired, &rights, &descriptor_flags) == 0 ||
        acquired != 0 || rights != 0u || descriptor_flags != 0u)
        return -34;
    acquired = description;
    rights = UINT64_MAX;
    descriptor_flags = UINT32_MAX;
    if (pros_linux_fd_acquire_vfs(&parent_table, parent_fd,
            PROSENJIT_CAP_DUPLICATE, &acquired, &rights,
            &descriptor_flags) == 0 ||
        acquired != 0 || rights != 0u || descriptor_flags != 0u)
        return -35;
    acquired = 0;
    if (pros_linux_fd_acquire_vfs(&parent_table, duplicate_fd, rw_rights, &acquired,
                                  &rights, &descriptor_flags) != 0 ||
        acquired != description || descriptor_flags != 0u ||
        pros_linux_vfs_description_operation_end(acquired) != PROS_VFS_OK)
        return -5;

    if (pros_linux_fd_table_inherit(&parent_table, &child_table) != 0 ||
        pros_linux_fd_acquire_vfs(&child_table, duplicate_fd, rw_rights, &acquired,
                                  &rights, &descriptor_flags) != 0 ||
        acquired != description ||
        pros_linux_vfs_description_operation_end(acquired) != PROS_VFS_OK)
        return -6;

    /* Parent, duplicate, and child descriptors share one 64-bit file cursor. */
    if (pros_linux_vfs_description_seek(description, offset) != PROS_VFS_OK ||
        pros_linux_vfs_description_read(description, &byte, 1u,
                                        &bytes_read) != PROS_VFS_OK ||
        bytes_read != 1u || byte != 0xA5u ||
        description_test_last_offset != offset ||
        !description_test_callback_if_seen)
        return -7;

    if (pros_linux_fd_close_on_exec(&parent_table) != 1 ||
        pros_linux_fd_acquire_vfs(&parent_table, parent_fd, rw_rights, &acquired,
                                  &rights, &descriptor_flags) == 0 ||
        pros_linux_fd_acquire_vfs(&parent_table, duplicate_fd, rw_rights, &acquired,
                                  &rights, &descriptor_flags) != 0 ||
        descriptor_flags != 0u ||
        pros_linux_vfs_description_operation_end(acquired) != PROS_VFS_OK ||
        description_test_close_calls != 0u)
        return -8;

    if (pros_linux_fd_close(&parent_table, duplicate_fd) != 0 ||
        pros_linux_fd_close(&child_table, duplicate_fd) != 0 ||
        pros_linux_fd_acquire_vfs(&child_table, parent_fd, rw_rights, &acquired,
                                  &rights, &descriptor_flags) != 0 ||
        pros_linux_fd_close(&child_table, parent_fd) == 0 ||
        pros_linux_vfs_description_operation_end(acquired) != PROS_VFS_OK)
        return -9;

    description_test_reentrant_close = description;
    description_test_reentrant_close_rc = PROS_VFS_OK;
    description_test_fail_close = 1u;
    if (pros_linux_fd_close(&child_table, parent_fd) == 0 ||
        description_test_close_calls != 1u ||
        !description_test_callback_if_seen ||
        description_test_reentrant_close_rc != PROS_VFS_EBUSY ||
        !description->file.open ||
        description->descriptor_refs != 1u ||
        description->state != PROS_LINUX_VFS_DESC_LIVE ||
        pros_linux_fd_acquire_vfs(&child_table, parent_fd, rw_rights, &acquired,
                                  &rights, &descriptor_flags) != 0 ||
        pros_linux_vfs_description_operation_end(acquired) != PROS_VFS_OK)
        return -10;
    description_test_reentrant_close = 0;
    if (pros_linux_fd_close(&child_table, parent_fd) != 0 ||
        description_test_close_calls != 2u ||
        pros_linux_fd_table_empty(&parent_table) != 0 ||
        pros_linux_fd_table_empty(&child_table) != 0)
        return -11;

    /* dup2 must preserve both entries if the target provider close fails. */
    if (description_test_open_file(&mount, &vnode_source, &file_source) !=
            PROS_VFS_OK ||
        description_test_open_file(&mount, &vnode_target, &file_target) !=
            PROS_VFS_OK ||
        pros_linux_vfs_description_create(&file_source,
                                          &source_description) != PROS_VFS_OK ||
        pros_linux_vfs_description_create(&file_target,
                                          &target_description) != PROS_VFS_OK)
        return -12;
    source_fd = pros_linux_fd_install(&dup2_table, &source_description->object,
                                      rw_rights, 0u, 0);
    target_fd = pros_linux_fd_install(&dup2_table, &target_description->object,
                                      rw_rights, 0u, 0);
    if (source_fd != 0 || target_fd != 1)
        return -13;

    /* dup2 must reject an in-flight RESERVED destination without dereference. */
    dup2_table.entries[2].state = PROS_LINUX_FD_ENTRY_RESERVED;
    if (pros_linux_fd_dup2(&dup2_table, source_fd, 2) !=
            PROS_LINUX_FD_INVALID ||
        dup2_table.entries[2].state != PROS_LINUX_FD_ENTRY_RESERVED)
        return -31;
    dup2_table.entries[2].state = PROS_LINUX_FD_ENTRY_EMPTY;

    /*
     * A description admitted for final close must reject new descriptor
     * references and operation pins until the provider close either commits
     * or rolls back. Inject one provider failure to prove rollback restores
     * the original descriptor to a usable LIVE description.
     */
    description_test_close_calls = 0u;
    description_test_callback_if_seen = 0u;
    description_test_reentrant_close = source_description;
    description_test_reentrant_close_rc = PROS_VFS_OK;
    description_test_fail_close = 1u;
    if (pros_linux_vfs_description_close_begin(source_description) !=
            PROS_LINUX_VFS_CLOSE_FINAL ||
        source_description->state != PROS_LINUX_VFS_DESC_CLOSING ||
        pros_linux_fd_dup(&dup2_table, source_fd, 2) !=
            PROS_LINUX_FD_INVALID ||
        pros_linux_fd_acquire_vfs(&dup2_table, source_fd, rw_rights,
            &acquired, &rights, &descriptor_flags) == 0 ||
        pros_linux_vfs_description_close_finish(source_description) !=
            PROS_VFS_EIO ||
        source_description->state != PROS_LINUX_VFS_DESC_LIVE ||
        description_test_close_calls != 1u ||
        !description_test_callback_if_seen ||
        description_test_reentrant_close_rc != PROS_VFS_EBUSY ||
        pros_linux_fd_acquire_vfs(&dup2_table, source_fd, rw_rights,
            &acquired, &rights, &descriptor_flags) != 0 ||
        acquired != source_description ||
        pros_linux_vfs_description_operation_end(acquired) != PROS_VFS_OK)
        return -30;
    description_test_reentrant_close = 0;

    /* Partial child inheritance must roll back every earlier retained FD. */
    {
        uint32_t saved_refs = target_description->descriptor_refs;
        target_description->descriptor_refs = UINT32_MAX;
        int inherit_rc = pros_linux_fd_table_inherit(&dup2_table, &child_table);
        target_description->descriptor_refs = saved_refs;
        if (inherit_rc == 0 ||
            pros_linux_fd_table_empty(&child_table) != 0 ||
            source_description->descriptor_refs != 1u ||
            target_description->descriptor_refs != 1u)
            return -22;
    }

    /*
     * A failed path open must release its reserved slot. This mount has no
     * root vnode, so the provider lookup fails deterministically before any
     * descriptor is published.
     */
    if (pros_linux_fd_open(&parent_table, &mount, "/open-rollback",
                           PROS_VFS_O_READ, 0u, 0) != PROS_LINUX_FD_INVALID ||
        pros_linux_fd_table_empty(&parent_table) != 0)
        return -17;

    /* Description allocation failure must leave the caller's VFS file owned. */
    if (description_test_open_file(&mount, &vnode_alloc, &file_alloc) !=
        PROS_VFS_OK)
        return -23;
    heap_test_fail_after(0u);
    int alloc_rc = pros_linux_vfs_description_create(
        &file_alloc, &alloc_description);
    int alloc_failed = heap_test_fail_was_triggered();
    heap_test_fail_clear();
    if (alloc_rc != PROS_VFS_ENOSPC || !alloc_failed ||
        alloc_description != 0 || !file_alloc.open)
        return -24;
    if (pros_linux_vfs_description_create(&file_alloc, &alloc_description) !=
            PROS_VFS_OK ||
        !alloc_description || file_alloc.open)
        return -25;
    if (pros_linux_fd_install(&parent_table, &alloc_description->object,
                              rw_rights, 0u, 0) != 0 ||
        pros_linux_fd_close(&parent_table, 0) != 0 ||
        pros_linux_fd_table_empty(&parent_table) != 0)
        return -26;
    description_test_close_calls = 0u;
    description_test_callback_if_seen = 0u;

    /* A descriptor-reference overflow must also release its reservation. */
    {
        uint32_t saved_refs = source_description->descriptor_refs;
        source_description->descriptor_refs = UINT32_MAX;
        int32_t failed_install = pros_linux_fd_install(
            &parent_table, &source_description->object, rw_rights, 0u, 0);
        source_description->descriptor_refs = saved_refs;
        if (failed_install != PROS_LINUX_FD_INVALID ||
            pros_linux_fd_table_empty(&parent_table) != 0)
            return -21;
    }

    /* Fill every descriptor slot, then prove dup/install fail without leaks. */
    for (uint32_t i = 0u; i < PROS_LINUX_FD_MAX; ++i) {
        int32_t fd = pros_linux_fd_install(
            &parent_table, &source_description->object, rw_rights, 0u, 0);
        if (fd != (int32_t)i)
            return -18;
    }
    if (pros_linux_fd_install(&parent_table, &source_description->object,
                              rw_rights, 0u, 0) != PROS_LINUX_FD_INVALID ||
        pros_linux_fd_dup(&parent_table, 0, 0) != PROS_LINUX_FD_INVALID ||
        source_description->descriptor_refs != PROS_LINUX_FD_MAX + 1u ||
        pros_linux_fd_table_can_close_all(&parent_table) != 0)
        return -19;
    if (pros_linux_fd_table_close_all(&parent_table) != 0 ||
        pros_linux_fd_table_empty(&parent_table) != 0 ||
        source_description->descriptor_refs != 1u)
        return -20;

    description_test_fail_close = 1u;
    if (pros_linux_fd_dup2(&dup2_table, source_fd, target_fd) !=
            PROS_LINUX_FD_INVALID ||
        pros_linux_fd_acquire_vfs(&dup2_table, source_fd, rw_rights, &acquired,
                                  &rights, &descriptor_flags) != 0 ||
        acquired != source_description ||
        pros_linux_vfs_description_operation_end(acquired) != PROS_VFS_OK ||
        pros_linux_fd_acquire_vfs(&dup2_table, target_fd, rw_rights, &acquired,
                                  &rights, &descriptor_flags) != 0 ||
        acquired != target_description ||
        pros_linux_vfs_description_operation_end(acquired) != PROS_VFS_OK)
        return -14;

    if (pros_linux_fd_dup2(&dup2_table, source_fd, target_fd) != target_fd ||
        pros_linux_fd_acquire_vfs(&dup2_table, target_fd, rw_rights, &acquired,
                                  &rights, &descriptor_flags) != 0 ||
        acquired != source_description ||
        pros_linux_vfs_description_operation_end(acquired) != PROS_VFS_OK)
        return -15;
    if (pros_linux_fd_close(&dup2_table, source_fd) != 0 ||
        pros_linux_fd_close(&dup2_table, target_fd) != 0 ||
        pros_linux_fd_table_empty(&dup2_table) != 0)
        return -16;

    /*
     * Bounded repeated dup/acquire/release/close cycles stress descriptor
     * references and operation pins without relying on timing or SMP.
     */
    pros_linux_fd_table_init(&stress_table);
    if (description_test_open_file(&mount, &stress_vnode, &stress_file) !=
            PROS_VFS_OK ||
        pros_linux_vfs_description_create(&stress_file,
                                          &stress_description) != PROS_VFS_OK)
        return -36;
    int32_t stress_fd = pros_linux_fd_install(
        &stress_table, &stress_description->object, rw_rights, 0u, 0);
    if (stress_fd != 0)
        return -37;
    description_test_close_calls = 0u;
    for (uint32_t i = 0u; i < 128u; ++i) {
        int32_t stress_dup = pros_linux_fd_dup(&stress_table, stress_fd, 0);
        if (stress_dup != 1 ||
            pros_linux_fd_acquire_vfs(&stress_table, stress_dup, rw_rights,
                &acquired, &rights, &descriptor_flags) != 0 ||
            acquired != stress_description ||
            pros_linux_vfs_description_operation_end(acquired) != PROS_VFS_OK ||
            pros_linux_fd_close(&stress_table, stress_dup) != 0 ||
            stress_description->descriptor_refs != 1u ||
            stress_description->operation_pins != 0u ||
            stress_description->object.refcount != 2u)
            return -38;
    }
    if (pros_linux_fd_close(&stress_table, stress_fd) != 0 ||
        pros_linux_fd_table_empty(&stress_table) != 0 ||
        description_test_close_calls != 1u)
        return -39;

    /*
     * A close-all pass may make progress before a later provider close fails.
     * The already-closed generic FD must stay empty, the failed VFS FD must
     * remain usable, and a retry must finish teardown without double release.
     */
    pros_linux_fd_table_init(&partial_table);
    object_init(&partial_generic_object, PROS_OBJECT_FILE);
    if (description_test_open_file(&mount, &partial_vnode, &partial_file) !=
            PROS_VFS_OK ||
        pros_linux_vfs_description_create(&partial_file,
                                          &partial_description) != PROS_VFS_OK ||
        pros_linux_fd_install(&partial_table, &partial_generic_object,
            PROSENJIT_CAP_READ, 0u, 0) != 0 ||
        pros_linux_fd_install(&partial_table, &partial_description->object,
            rw_rights, 0u, 0) != 1)
        return -40;
    description_test_close_calls = 0u;
    description_test_fail_close = 1u;
    if (pros_linux_fd_table_close_all(&partial_table) == 0 ||
        partial_table.entries[0].state != PROS_LINUX_FD_ENTRY_EMPTY ||
        partial_table.entries[1].state != PROS_LINUX_FD_ENTRY_OPEN ||
        pros_linux_fd_acquire_vfs(&partial_table, 1, rw_rights,
            &acquired, &rights, &descriptor_flags) != 0 ||
        pros_linux_vfs_description_operation_end(acquired) != PROS_VFS_OK ||
        description_test_close_calls != 1u ||
        partial_generic_object.refcount != 1u)
        return -41;
    if (pros_linux_fd_table_close_all(&partial_table) != 0 ||
        pros_linux_fd_table_empty(&partial_table) != 0 ||
        description_test_close_calls != 2u ||
        partial_generic_object.refcount != 1u ||
        object_release_owner(&partial_generic_object) != 0)
        return -42;

    /*
     * A full FD table forces the process teardown fixture's install rollback.
     * The newly opened provider file must still be closed exactly once.
     */
    pros_linux_fd_table_init(&fixture_full_table);
    for (uint32_t i = 0u; i < PROS_LINUX_FD_MAX; ++i) {
        object_init(&fixture_full_objects[i], PROS_OBJECT_FILE);
        if (pros_linux_fd_install(&fixture_full_table,
                &fixture_full_objects[i], PROSENJIT_CAP_READ, 0u, 0) !=
                (int32_t)i)
            return -27;
    }
    if (pros_linux_vfs_process_teardown_test_install(
            &fixture_full_table, &mount) != PROS_LINUX_FD_INVALID ||
        pros_linux_vfs_process_teardown_test_close_calls() != 1u ||
        pros_linux_fd_table_close_all(&fixture_full_table) != 0 ||
        pros_linux_fd_table_empty(&fixture_full_table) != 0)
        return -28;
    for (uint32_t i = 0u; i < PROS_LINUX_FD_MAX; ++i) {
        if (object_release_owner(&fixture_full_objects[i]) != 0)
            return -29;
    }

    return PROS_VFS_OK;
}
