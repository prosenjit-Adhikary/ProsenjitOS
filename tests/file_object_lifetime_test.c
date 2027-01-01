#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "file_object.h"
#include "process.h"
#include "vfs.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>


#define OBJECT_WORKERS 4u
#define OBJECT_ITERATIONS 10000u
#define DEFERRED_WORKERS 4u
#define DEFERRED_OBJECTS_PER_WORKER 256u
#define DEFERRED_OBJECT_TOTAL (DEFERRED_WORKERS * DEFERRED_OBJECTS_PER_WORKER)


static struct pros_file_object *concurrent_object;
static _Atomic uint32_t concurrent_errors;
static _Atomic uint32_t concurrent_busy;
static _Atomic uint32_t concurrent_success;

static void *object_worker(void *unused)
{
    (void)unused;
    for (uint32_t i = 0u; i < OBJECT_ITERATIONS; ++i) {
        int rc;
        if (object_retain(pros_file_object_base(concurrent_object)) != 0) {
            atomic_fetch_add_explicit(&concurrent_errors, 1u, memory_order_relaxed);
            return (void *)1;
        }
        rc = pros_file_object_io_enter(concurrent_object);
        if (rc == PROS_VFS_OK) {
            atomic_fetch_add_explicit(&concurrent_success, 1u, memory_order_relaxed);
            sched_yield();
            pros_file_object_io_leave(concurrent_object);
        } else if (rc == PROS_VFS_EBUSY) {
            atomic_fetch_add_explicit(&concurrent_busy, 1u, memory_order_relaxed);
        } else {
            atomic_fetch_add_explicit(&concurrent_errors, 1u, memory_order_relaxed);
        }
        if (object_release(pros_file_object_base(concurrent_object)) != 0) {
            atomic_fetch_add_explicit(&concurrent_errors, 1u, memory_order_relaxed);
            return (void *)1;
        }
    }
    return 0;
}

static int run_object_workers(void)
{
    pthread_t workers[OBJECT_WORKERS];
    for (uint32_t i = 0u; i < OBJECT_WORKERS; ++i)
        if (pthread_create(&workers[i], 0, object_worker, 0) != 0)
            return -1;
    for (uint32_t i = 0u; i < OBJECT_WORKERS; ++i) {
        void *result = 0;
        if (pthread_join(workers[i], &result) != 0 || result != 0)
            return -1;
    }
    return 0;
}

static int run_concurrent_file_object_test(struct pros_file_object *object)
{
    concurrent_object = object;
    atomic_store(&concurrent_errors, 0u);
    atomic_store(&concurrent_busy, 0u);
    atomic_store(&concurrent_success, 0u);

    /* Hold the I/O guard while workers retain/release and contend. This makes
     * the EBUSY path deterministic instead of relying on scheduler timing. */
    if (pros_file_object_io_enter(object) != PROS_VFS_OK)
        return -1;
    if (run_object_workers() != 0) {
        pros_file_object_io_leave(object);
        return -1;
    }
    pros_file_object_io_leave(object);
    if (atomic_load_explicit(&concurrent_errors, memory_order_acquire) != 0u ||
        atomic_load_explicit(&concurrent_busy, memory_order_acquire) !=
            OBJECT_WORKERS * OBJECT_ITERATIONS)
        return -1;

    atomic_store(&concurrent_errors, 0u);
    atomic_store(&concurrent_busy, 0u);
    atomic_store(&concurrent_success, 0u);
    if (run_object_workers() != 0 ||
        atomic_load_explicit(&concurrent_errors, memory_order_acquire) != 0u ||
        atomic_load_explicit(&concurrent_success, memory_order_acquire) == 0u)
        return -1;
    return 0;
}


static _Atomic uint32_t close_failures;
static _Atomic uint32_t close_calls;
static _Atomic uint32_t free_calls;
static _Atomic uint32_t deferred_errors;
static int open_result;

void *kmalloc(uint64_t size)
{
    return malloc((size_t)size);
}

void kfree(void *address)
{
    if (address)
        atomic_fetch_add_explicit(&free_calls, 1u, memory_order_relaxed);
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

static int consume_close_failure(void)
{
    uint32_t remaining =
        atomic_load_explicit(&close_failures, memory_order_relaxed);

    while (remaining != 0u) {
        if (atomic_compare_exchange_weak_explicit(
                &close_failures, &remaining, remaining - 1u,
                memory_order_acq_rel, memory_order_relaxed))
            return 1;
    }
    return 0;
}

int vfs_file_close(struct pros_vfs_file *file)
{
    atomic_fetch_add_explicit(&close_calls, 1u, memory_order_relaxed);
    if (consume_close_failure())
        return PROS_VFS_EIO;
    if (!file || !file->open)
        return PROS_VFS_EINVAL;
    file->open = 0u;
    return PROS_VFS_OK;
}

static void *deferred_create_worker(void *opaque)
{
    struct pros_process *process = (struct pros_process *)opaque;
    for (uint32_t i = 0u; i < DEFERRED_OBJECTS_PER_WORKER; ++i) {
        struct pros_file_object *file = 0;
        if (pros_file_object_create(process, "/deferred",
                                    PROS_VFS_O_READ, &file) != PROS_VFS_OK ||
            !file) {
            atomic_fetch_add_explicit(&deferred_errors, 1u,
                                      memory_order_relaxed);
            return (void *)1;
        }
        if (object_release(pros_file_object_base(file)) != 0) {
            atomic_fetch_add_explicit(&deferred_errors, 1u,
                                      memory_order_relaxed);
            return (void *)1;
        }
    }
    return 0;
}

static void *deferred_reap_worker(void *unused)
{
    (void)unused;
    for (uint32_t i = 0u; i < DEFERRED_OBJECTS_PER_WORKER; ++i)
        pros_file_object_reap_deferred();
    return 0;
}

static int run_concurrent_deferred_queue_test(struct pros_process *process)
{
    pthread_t producers[DEFERRED_WORKERS];
    pthread_t reapers[DEFERRED_WORKERS];
    uint32_t producers_started = 0u;
    uint32_t reapers_started = 0u;
    uint32_t close_before =
        atomic_load_explicit(&close_calls, memory_order_acquire);
    uint32_t free_before =
        atomic_load_explicit(&free_calls, memory_order_acquire);
    int failed = 0;

    atomic_store_explicit(&deferred_errors, 0u, memory_order_release);
    atomic_store_explicit(&close_failures, DEFERRED_OBJECT_TOTAL,
                          memory_order_release);
    for (; producers_started < DEFERRED_WORKERS; ++producers_started) {
        if (pthread_create(&producers[producers_started], 0,
                           deferred_create_worker, process) != 0) {
            failed = 1;
            break;
        }
    }
    for (uint32_t i = 0u; i < producers_started; ++i) {
        void *result = 0;
        if (pthread_join(producers[i], &result) != 0 || result != 0)
            failed = 1;
    }
    if (failed || producers_started != DEFERRED_WORKERS ||
        atomic_load_explicit(&deferred_errors, memory_order_acquire) != 0u ||
        atomic_load_explicit(&close_failures, memory_order_acquire) != 0u ||
        atomic_load_explicit(&close_calls, memory_order_acquire) !=
            close_before + DEFERRED_OBJECT_TOTAL) {
        atomic_store_explicit(&close_failures, 0u, memory_order_release);
        for (uint32_t i = 0u; i < DEFERRED_OBJECT_TOTAL; ++i)
            pros_file_object_reap_deferred();
        return -1;
    }

    for (; reapers_started < DEFERRED_WORKERS; ++reapers_started) {
        if (pthread_create(&reapers[reapers_started], 0,
                           deferred_reap_worker, 0) != 0) {
            failed = 1;
            break;
        }
    }
    for (uint32_t i = 0u; i < reapers_started; ++i) {
        void *result = 0;
        if (pthread_join(reapers[i], &result) != 0 || result != 0)
            failed = 1;
    }
    if (failed || reapers_started != DEFERRED_WORKERS) {
        for (uint32_t i = 0u; i < DEFERRED_OBJECT_TOTAL; ++i)
            pros_file_object_reap_deferred();
        return -1;
    }
    if (atomic_load_explicit(&close_calls, memory_order_acquire) !=
            close_before + (2u * DEFERRED_OBJECT_TOTAL) ||
        atomic_load_explicit(&free_calls, memory_order_acquire) !=
            free_before + DEFERRED_OBJECT_TOTAL)
        return -1;
    return 0;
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
    assert(run_concurrent_file_object_test(file) == 0);
    assert(object_retain(pros_file_object_base(file)) == 0);

    atomic_store(&close_failures, 1u);
    assert(object_release(pros_file_object_base(file)) == 0);
    assert(atomic_load(&free_calls) == 0u);
    assert(object_release(pros_file_object_base(file)) == 0);
    assert(atomic_load(&close_calls) == 1u && atomic_load(&free_calls) == 0u);

    /* A transient provider close failure must retain the wrapper for retry. */
    pros_file_object_reap_deferred();
    assert(atomic_load(&close_calls) == 2u && atomic_load(&free_calls) == 1u);

    atomic_store(&close_failures, 0u);
    assert(pros_file_object_create(&process, "/inside", PROS_VFS_O_READ,
                                   &file) == PROS_VFS_OK);
    assert(object_release(pros_file_object_base(file)) == 0);
    assert(atomic_load(&close_calls) == 3u && atomic_load(&free_calls) == 2u);

    open_result = PROS_VFS_EPERM;
    file = 0;
    assert(pros_file_object_create(&process, "/denied", PROS_VFS_O_READ,
                                   &file) == PROS_VFS_EPERM);
    assert(file == 0 && atomic_load(&free_calls) == 3u);
    open_result = 0;
    assert(run_concurrent_deferred_queue_test(&process) == 0);
    return 0;
}
