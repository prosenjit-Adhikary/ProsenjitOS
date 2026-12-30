#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "directory_object.h"
#include "object.h"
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

int process_dir_open(struct pros_process *process, const char *path,
                     struct pros_vfs_dir *dir)
{
    (void)process;
    (void)path;
    if (open_result != 0)
        return open_result;
    memset(dir, 0, sizeof(*dir));
    dir->open = 1u;
    return PROS_VFS_OK;
}

int vfs_dir_close(struct pros_vfs_dir *dir)
{
    ++close_calls;
    if (close_failures != 0u) {
        --close_failures;
        return PROS_VFS_EIO;
    }
    if (!dir || !dir->open)
        return PROS_VFS_EINVAL;
    dir->open = 0u;
    return PROS_VFS_OK;
}

int main(void)
{
    struct pros_process process = {0};
    struct pros_directory_object *directory = 0;
    struct pros_vfs_dir *vfs;

    assert(pros_directory_object_create(&process, "/", &directory) ==
           PROS_VFS_OK);
    assert(directory != 0);
    assert(pros_directory_object_base(directory) != 0);
    vfs = pros_directory_object_vfs(directory);
    assert(vfs != 0 && vfs->open == 1u);
    assert(pros_directory_object_io_enter(directory) == PROS_VFS_OK);
    assert(pros_directory_object_io_enter(directory) == PROS_VFS_EBUSY);
    pros_directory_object_io_leave(directory);
    assert(pros_directory_object_io_enter(directory) == PROS_VFS_OK);
    pros_directory_object_io_leave(directory);
    assert(object_retain(pros_directory_object_base(directory)) == 0);

    close_failures = 1u;
    assert(object_release(pros_directory_object_base(directory)) == 0);
    assert(free_calls == 0u);
    assert(object_release(pros_directory_object_base(directory)) == 0);
    assert(close_calls == 1u && free_calls == 0u);

    pros_directory_object_reap_deferred();
    assert(close_calls == 2u && free_calls == 1u);

    open_result = PROS_VFS_EPERM;
    directory = 0;
    assert(pros_directory_object_create(&process, "/denied", &directory) ==
           PROS_VFS_EPERM);
    assert(directory == 0 && free_calls == 2u);
    return 0;
}
