#include "file_object.h"
#include <string.h>
#include "object.h"
#include "heap.h"
#include "process.h"
#include "vfs.h"
#include "ticket_lock.h"

struct pros_file_object {
    struct pros_object object;
    struct pros_vfs_file vfs;
    _Atomic uint32_t operation_busy;
    struct pros_file_object *deferred_next;
};

static struct pros_ticket_lock deferred_lock = PROS_TICKET_LOCK_INITIALIZER;
static struct pros_file_object *deferred_head;
static struct pros_file_object *deferred_tail;

static void file_object_defer(struct pros_file_object *file)
{
    uint64_t flags = pros_ticket_lock_acquire(&deferred_lock);
    file->deferred_next = 0;
    if (deferred_tail)
        deferred_tail->deferred_next = file;
    else
        deferred_head = file;
    deferred_tail = file;
    pros_ticket_lock_release(&deferred_lock, flags);
}

static void file_object_destroy(struct pros_object *object)
{
    struct pros_file_object *file = (struct pros_file_object *)object;

    if (file->vfs.open && vfs_file_close(&file->vfs) != PROS_VFS_OK) {
        /*
         * A failed provider close leaves the VFS file and vnode reference live.
         * Keep the wrapper allocated and retry from later syscall entry points;
         * freeing it here would create a use-after-free in the provider.
         */
        file_object_defer(file);
        return;
    }
    kfree(file);
}

int pros_file_object_create(struct pros_process *process, const char *path,
                             uint32_t flags, struct pros_file_object **out)
{
    struct pros_file_object *file;

    int rc;

    if (!process || !path || !out)
        return PROS_VFS_EINVAL;
    *out = 0;
    file = (struct pros_file_object *)kmalloc(sizeof(*file));
    if (!file)
        return PROS_VFS_ENOMEM;
    memset(file, 0, sizeof(*file));
    atomic_init(&file->operation_busy, 0u);
    object_init_with_destructor(&file->object, PROS_OBJECT_FILE,
                                file_object_destroy);
    rc = process_file_open(process, path, flags, &file->vfs);
    if (rc != 0) {
        (void)object_release(&file->object);
        return rc;
    }
    *out = file;
    return PROS_VFS_OK;
}

struct pros_vfs_file *pros_file_object_vfs(struct pros_file_object *file)
{
    return file ? &file->vfs : 0;
}

struct pros_object *pros_file_object_base(struct pros_file_object *file)
{
    return file ? &file->object : 0;
}

int pros_file_object_close(struct pros_file_object *file)
{
    if (!file)
        return PROS_VFS_EINVAL;
    return vfs_file_close(&file->vfs);
}

void pros_file_object_reap_deferred(void)
{
    struct pros_file_object *file;
    uint64_t flags = pros_ticket_lock_acquire(&deferred_lock);
    file = deferred_head;
    if (file) {
        deferred_head = file->deferred_next;
        if (!deferred_head)
            deferred_tail = 0;
        file->deferred_next = 0;
    }
    pros_ticket_lock_release(&deferred_lock, flags);

    if (!file)
        return;
    if (vfs_file_close(&file->vfs) == PROS_VFS_OK) {
        kfree(file);
        return;
    }
    file_object_defer(file);
}

int pros_file_object_io_enter(struct pros_file_object *file)
{
    uint32_t expected = 0u;
    if (!file)
        return PROS_VFS_EINVAL;
    if (!__atomic_compare_exchange_n(&file->operation_busy, &expected,
                                     1u, 0, __ATOMIC_ACQUIRE,
                                     __ATOMIC_RELAXED))
        return PROS_VFS_EBUSY;
    return PROS_VFS_OK;
}

void pros_file_object_io_leave(struct pros_file_object *file)
{
    if (file)
        __atomic_store_n(&file->operation_busy, 0u, __ATOMIC_RELEASE);
}
