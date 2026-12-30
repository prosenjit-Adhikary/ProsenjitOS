#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "file_object.h"
#include "process.h"
#include "vfs.h"

static uint32_t close_failures;
static uint32_t close_calls;
static uint32_t free_calls;
static int open_result;

void *kmalloc(uint64_t size)
{
    return malloc((size_t)size);
}

void kfree(void *address)
{
    if (address)
        ++free_calls;
    free(address);
}

int process_file_open(struct pros_process *process, const char *path,
                      uint32_t flags, struct pros_vfs_file *file)
{
    (void)process;
    (void)path;
    (void)flags;
    if (open_result != 0)
        return open_result;
    memset(file, 0, sizeof(*file));
    file->open = 1u;
    return PROS_VFS_OK;
}

int vfs_file_close(struct pros_vfs_file *file)
{
    ++close_calls;
    if (close_failures != 0u) {
        --close_failures;
        return PROS_VFS_EIO;
    }
    if (!file || !file->open)
        return PROS_VFS_EINVAL;
    file->open = 0u;
    return PROS_VFS_OK;
}

int main(void)
{
    struct pros_process process = {0};
    struct pros_file_object *file = 0;
    struct pros_vfs_file *vfs;

    assert(pros_file_object_create(&process, "/inside", PROS_VFS_O_READ,
                                   &file) == PROS_VFS_OK);
    assert(file != 0);
    vfs = pros_file_object_vfs(file);
    assert(vfs != 0 && vfs->open == 1u);
    assert(pros_file_object_io_enter(file) == PROS_VFS_OK);
    assert(pros_file_object_io_enter(file) == PROS_VFS_EBUSY);
    pros_file_object_io_leave(file);
    assert(pros_file_object_io_enter(file) == PROS_VFS_OK);
    pros_file_object_io_leave(file);
    assert(object_retain(pros_file_object_base(file)) == 0);

    close_failures = 1u;
    assert(object_release(pros_file_object_base(file)) == 0);
    assert(free_calls == 0u);
    assert(object_release(pros_file_object_base(file)) == 0);
    assert(close_calls == 1u && free_calls == 0u);

    /* A transient provider close failure must retain the wrapper for retry. */
    pros_file_object_reap_deferred();
    assert(close_calls == 2u && free_calls == 1u);

    close_failures = 0u;
    assert(pros_file_object_create(&process, "/inside", PROS_VFS_O_READ,
                                   &file) == PROS_VFS_OK);
    assert(object_release(pros_file_object_base(file)) == 0);
    assert(close_calls == 3u && free_calls == 2u);

    open_result = PROS_VFS_EPERM;
    file = 0;
    assert(pros_file_object_create(&process, "/denied", PROS_VFS_O_READ,
                                   &file) == PROS_VFS_EPERM);
    assert(file == 0 && free_calls == 3u);
    return 0;
}
