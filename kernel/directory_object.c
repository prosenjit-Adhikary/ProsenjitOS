#include "directory_object.h"
#include <string.h>
#include "object.h"
#include "heap.h"
#include "process.h"
#include "vfs.h"
#include "ticket_lock.h"

struct pros_directory_object {
    struct pros_object object;
    struct pros_vfs_dir vfs;
    _Atomic uint32_t operation_busy;
    struct pros_directory_object *deferred_next;
};

static struct pros_ticket_lock directory_deferred_lock =
    PROS_TICKET_LOCK_INITIALIZER;
static struct pros_directory_object *directory_deferred_head;
static struct pros_directory_object *directory_deferred_tail;

static void directory_object_defer(struct pros_directory_object *directory)
{
    uint64_t flags = pros_ticket_lock_acquire(&directory_deferred_lock);
    directory->deferred_next = 0;
    if (directory_deferred_tail)
        directory_deferred_tail->deferred_next = directory;
    else
        directory_deferred_head = directory;
    directory_deferred_tail = directory;
    pros_ticket_lock_release(&directory_deferred_lock, flags);
}

static void directory_object_destroy(struct pros_object *object)
{
    struct pros_directory_object *directory =
        (struct pros_directory_object *)object;
    if (directory->vfs.open &&
        vfs_dir_close(&directory->vfs) != PROS_VFS_OK) {
        /* Retain the vnode and wrapper until provider release can be retried. */
        directory_object_defer(directory);
        return;
    }
    kfree(directory);
}

int pros_directory_object_create(struct pros_process *process,
                                 const char *path,
                                 struct pros_directory_object **out)
{
    struct pros_directory_object *directory;
    int rc;

    if (!process || !path || !out)
        return PROS_VFS_EINVAL;
    *out = 0;
    directory = (struct pros_directory_object *)kmalloc(sizeof(*directory));
    if (!directory)
        return PROS_VFS_ENOMEM;
    memset(directory, 0, sizeof(*directory));
    atomic_init(&directory->operation_busy, 0u);
    object_init_with_destructor(&directory->object,
                                PROS_OBJECT_DIRECTORY,
                                directory_object_destroy);
    rc = process_dir_open(process, path, &directory->vfs);
    if (rc != PROS_VFS_OK) {
        (void)object_release(&directory->object);
        return rc;
    }
    *out = directory;
    return PROS_VFS_OK;
}

struct pros_object *pros_directory_object_base(
    struct pros_directory_object *directory)
{
    return directory ? &directory->object : 0;
}

struct pros_vfs_dir *pros_directory_object_vfs(
    struct pros_directory_object *directory)
{
    return directory ? &directory->vfs : 0;
}

void pros_directory_object_reap_deferred(void)
{
    struct pros_directory_object *directory;
    uint64_t flags = pros_ticket_lock_acquire(&directory_deferred_lock);
    directory = directory_deferred_head;
    if (directory) {
        directory_deferred_head = directory->deferred_next;
        if (!directory_deferred_head)
            directory_deferred_tail = 0;
        directory->deferred_next = 0;
    }
    pros_ticket_lock_release(&directory_deferred_lock, flags);

    if (!directory)
        return;
    if (vfs_dir_close(&directory->vfs) == PROS_VFS_OK) {
        kfree(directory);
        return;
    }
    directory_object_defer(directory);
}

int pros_directory_object_io_enter(struct pros_directory_object *directory)
{
    uint32_t expected = 0u;
    if (!directory)
        return PROS_VFS_EINVAL;
    if (!__atomic_compare_exchange_n(&directory->operation_busy, &expected,
                                     1u, 0, __ATOMIC_ACQUIRE,
                                     __ATOMIC_RELAXED))
        return PROS_VFS_EBUSY;
    return PROS_VFS_OK;
}

void pros_directory_object_io_leave(struct pros_directory_object *directory)
{
    if (directory)
        __atomic_store_n(&directory->operation_busy, 0u, __ATOMIC_RELEASE);
}
