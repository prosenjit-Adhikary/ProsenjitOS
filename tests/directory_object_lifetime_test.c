#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "directory_object.h"
#include "object.h"
#include "process.h"
#include "vfs.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>

#define OBJECT_WORKERS 4u
#define OBJECT_ITERATIONS 10000u

static struct pros_directory_object *concurrent_directory;
static _Atomic uint32_t concurrent_errors;
static _Atomic uint32_t concurrent_busy;
static _Atomic uint32_t concurrent_success;

static void *directory_object_worker(void *unused)
{
    (void)unused;
    for (uint32_t i = 0u; i < OBJECT_ITERATIONS; ++i) {
        int rc;
        if (object_retain(pros_directory_object_base(concurrent_directory)) != 0) {
            atomic_fetch_add_explicit(&concurrent_errors, 1u, memory_order_relaxed);
            return (void *)1;
        }
        rc = pros_directory_object_io_enter(concurrent_directory);
        if (rc == PROS_VFS_OK) {
            atomic_fetch_add_explicit(&concurrent_success, 1u, memory_order_relaxed);
            sched_yield();
            pros_directory_object_io_leave(concurrent_directory);
        } else if (rc == PROS_VFS_EBUSY) {
            atomic_fetch_add_explicit(&concurrent_busy, 1u, memory_order_relaxed);
        } else {
            atomic_fetch_add_explicit(&concurrent_errors, 1u, memory_order_relaxed);
        }
        if (object_release(pros_directory_object_base(concurrent_directory)) != 0) {
            atomic_fetch_add_explicit(&concurrent_errors, 1u, memory_order_relaxed);
            return (void *)1;
        }
    }
    return 0;
}

static int run_concurrent_directory_object_test(struct pros_directory_object *directory)
{
    pthread_t workers[OBJECT_WORKERS];
    concurrent_directory = directory;
    atomic_store(&concurrent_errors, 0u);
    atomic_store(&concurrent_busy, 0u);
    atomic_store(&concurrent_success, 0u);
    for (uint32_t i = 0u; i < OBJECT_WORKERS; ++i)
        if (pthread_create(&workers[i], 0, directory_object_worker, 0) != 0)
            return -1;
    for (uint32_t i = 0u; i < OBJECT_WORKERS; ++i) {
        void *result = 0;
        if (pthread_join(workers[i], &result) != 0 || result != 0)
            return -1;
    }
    if (atomic_load_explicit(&concurrent_errors, memory_order_acquire) != 0u ||
        atomic_load_explicit(&concurrent_success, memory_order_acquire) == 0u ||
        atomic_load_explicit(&concurrent_busy, memory_order_acquire) == 0u)
        return -1;
    return 0;
}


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
