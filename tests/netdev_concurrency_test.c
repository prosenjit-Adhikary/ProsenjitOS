#define _POSIX_C_SOURCE 200809L
#include "netdev.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define TX_THREADS 4u
#define TX_PER_THREAD 1500u
#define FRAME_BYTES 64u

struct net_context {
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    atomic_uint starts;
    atomic_uint stops;
    atomic_uint transmissions;
    atomic_int block_next_transmit;
    atomic_int transmit_entered;
    atomic_int release_transmit;
    atomic_int try_reentrant_unregister;
    atomic_int reentrant_unregister_result;
    uint32_t id;
};

static int driver_start(void *opaque)
{
    struct net_context *ctx = (struct net_context *)opaque;
    atomic_fetch_add_explicit(&ctx->starts, 1u, memory_order_relaxed);
    return PROS_NETDEV_OK;
}

static int driver_stop(void *opaque)
{
    struct net_context *ctx = (struct net_context *)opaque;
    atomic_fetch_add_explicit(&ctx->stops, 1u, memory_order_relaxed);
    return PROS_NETDEV_OK;
}

static int driver_transmit(void *opaque, const void *frame, uint32_t length)
{
    struct net_context *ctx = (struct net_context *)opaque;
    if (!ctx || !frame || length == 0u)
        return PROS_NETDEV_EINVAL;
    atomic_fetch_add_explicit(&ctx->transmissions, 1u, memory_order_relaxed);

    if (atomic_exchange_explicit(&ctx->try_reentrant_unregister, 0,
                                 memory_order_acq_rel) != 0) {
        int rc = pros_netdev_unregister(ctx->id);
        atomic_store_explicit(&ctx->reentrant_unregister_result, rc,
                              memory_order_release);
    }
    if (atomic_exchange_explicit(&ctx->block_next_transmit, 0,
                                 memory_order_acq_rel) != 0) {
        pthread_mutex_lock(&ctx->mutex);
        atomic_store_explicit(&ctx->transmit_entered, 1, memory_order_release);
        pthread_cond_broadcast(&ctx->condition);
        while (atomic_load_explicit(&ctx->release_transmit,
                                    memory_order_acquire) == 0)
            pthread_cond_wait(&ctx->condition, &ctx->mutex);
        pthread_mutex_unlock(&ctx->mutex);
    }
    return PROS_NETDEV_OK;
}

static const struct pros_netdev_ops original_ops = {
    driver_start, driver_stop, driver_transmit
};

static int replacement_start(void *opaque)
{
    (void)opaque;
    return PROS_NETDEV_EPERM;
}

struct tx_thread_args {
    uint32_t id;
    const uint8_t *frame;
    atomic_uint *successes;
    atomic_uint *failures;
};

static void *tx_worker(void *opaque)
{
    struct tx_thread_args *args = (struct tx_thread_args *)opaque;
    for (uint32_t i = 0u; i < TX_PER_THREAD; ++i) {
        uint32_t retries = 0u;
        for (;;) {
            int rc = pros_netdev_transmit(args->id, args->frame, FRAME_BYTES);
            if (rc == PROS_NETDEV_OK) {
                atomic_fetch_add_explicit(args->successes, 1u,
                                          memory_order_relaxed);
                break;
            }
            if (rc != PROS_NETDEV_EBUSY || ++retries > 100000u) {
                atomic_fetch_add_explicit(args->failures, 1u,
                                          memory_order_relaxed);
                return 0;
            }
            sched_yield();
        }
    }
    return 0;
}

static void *blocking_tx_worker(void *opaque)
{
    struct tx_thread_args *args = (struct tx_thread_args *)opaque;
    int rc = pros_netdev_transmit(args->id, args->frame, FRAME_BYTES);
    if (rc == PROS_NETDEV_OK)
        atomic_fetch_add_explicit(args->successes, 1u, memory_order_relaxed);
    else
        atomic_fetch_add_explicit(args->failures, 1u, memory_order_relaxed);
    return 0;
}

int main(void)
{
    struct net_context ctx = {0};
    struct pros_netdev device = {0};
    struct pros_netdev duplicate = {0};
    struct pros_netdev_info info;
    struct pros_netdev_stats stats;
    char mutable_name[] = "owned-eth";
    struct pros_netdev_ops mutable_ops = original_ops;
    uint8_t frame[FRAME_BYTES] = {0};
    pthread_t blocker;
    pthread_t workers[TX_THREADS];
    atomic_uint successes = 0u;
    atomic_uint failures = 0u;
    struct tx_thread_args blocking_args;
    struct tx_thread_args worker_args;

    if (pthread_mutex_init(&ctx.mutex, 0) != 0 ||
        pthread_cond_init(&ctx.condition, 0) != 0)
        return 1;
    if (pros_netdev_init() != PROS_NETDEV_OK)
        return 2;

    device.name = mutable_name;
    device.ctx = &ctx;
    device.ops = &mutable_ops;
    if (pros_netdev_register(&device) != PROS_NETDEV_OK || device.id == 0u)
        return 3;
    ctx.id = device.id;

    /* Name and callback table must be copied, not borrowed from caller memory. */
    mutable_name[0] = 'X';
    mutable_ops.start = replacement_start;
    if (pros_netdev_get_info(device.id, &info) != PROS_NETDEV_OK ||
        strcmp(info.name, "owned-eth") != 0 || info.id != device.id)
        return 4;
    if (pros_netdev_start(device.id) != PROS_NETDEV_OK ||
        atomic_load_explicit(&ctx.starts, memory_order_relaxed) != 1u)
        return 5;

    duplicate.name = "owned-eth";
    duplicate.ctx = &ctx;
    duplicate.ops = &original_ops;
    if (pros_netdev_register(&duplicate) != PROS_NETDEV_EBUSY)
        return 6;
    if (pros_netdev_init() != PROS_NETDEV_EBUSY)
        return 7;

    /* Callback re-entry must not deadlock or allow removal of its own slot. */
    atomic_store_explicit(&ctx.try_reentrant_unregister, 1, memory_order_release);
    if (pros_netdev_transmit(device.id, frame, sizeof(frame)) != PROS_NETDEV_OK ||
        atomic_load_explicit(&ctx.reentrant_unregister_result,
                             memory_order_acquire) != PROS_NETDEV_EBUSY)
        return 8;

    /* Teardown and reinitialization must refuse while a callback is in flight. */
    atomic_store_explicit(&ctx.block_next_transmit, 1, memory_order_release);
    blocking_args = (struct tx_thread_args) {
        device.id, frame, &successes, &failures
    };
    if (pthread_create(&blocker, 0, blocking_tx_worker, &blocking_args) != 0)
        return 9;
    pthread_mutex_lock(&ctx.mutex);
    while (atomic_load_explicit(&ctx.transmit_entered, memory_order_acquire) == 0)
        pthread_cond_wait(&ctx.condition, &ctx.mutex);
    pthread_mutex_unlock(&ctx.mutex);
    if (pros_netdev_stop(device.id) != PROS_NETDEV_EBUSY ||
        pros_netdev_unregister(device.id) != PROS_NETDEV_EBUSY ||
        pros_netdev_init() != PROS_NETDEV_EBUSY)
        return 10;
    pthread_mutex_lock(&ctx.mutex);
    atomic_store_explicit(&ctx.release_transmit, 1, memory_order_release);
    pthread_cond_broadcast(&ctx.condition);
    pthread_mutex_unlock(&ctx.mutex);
    if (pthread_join(blocker, 0) != 0 ||
        atomic_load_explicit(&failures, memory_order_relaxed) != 0u)
        return 11;

    worker_args = (struct tx_thread_args) {
        device.id, frame, &successes, &failures
    };
    for (uint32_t i = 0u; i < TX_THREADS; ++i)
        if (pthread_create(&workers[i], 0, tx_worker, &worker_args) != 0)
            return 12;
    for (uint32_t i = 0u; i < TX_THREADS; ++i)
        if (pthread_join(workers[i], 0) != 0)
            return 13;
    if (atomic_load_explicit(&failures, memory_order_relaxed) != 0u)
        return 14;

    if (pros_netdev_get_stats(device.id, &stats) != PROS_NETDEV_OK)
        return 15;
    {
        uint64_t expected_packets =
            1u + atomic_load_explicit(&successes, memory_order_relaxed);
        if (stats.tx_packets != expected_packets ||
            stats.tx_bytes != stats.tx_packets * FRAME_BYTES ||
            stats.tx_errors != 0u ||
            stats.tx_packets != atomic_load_explicit(&ctx.transmissions,
                                                      memory_order_relaxed)) {
            fprintf(stderr,
                    "netdev stats mismatch: packets=%llu expected=%llu bytes=%llu errors=%llu callbacks=%u\\n",
                    (unsigned long long)stats.tx_packets,
                    (unsigned long long)expected_packets,
                    (unsigned long long)stats.tx_bytes,
                    (unsigned long long)stats.tx_errors,
                    atomic_load_explicit(&ctx.transmissions, memory_order_relaxed));
            return 16;
        }
    }

    /* Unregister of a running interface must stop it outside the registry lock. */
    if (pros_netdev_unregister(device.id) != PROS_NETDEV_OK ||
        atomic_load_explicit(&ctx.stops, memory_order_relaxed) != 1u ||
        pros_netdev_get_info(device.id, &info) != PROS_NETDEV_ENODEV)
        return 16;
    if (pros_netdev_init() != PROS_NETDEV_OK)
        return 17;

    pthread_cond_destroy(&ctx.condition);
    pthread_mutex_destroy(&ctx.mutex);
    puts("SMP-safe network-device registry tests passed: owned descriptors, callback reservation, re-entry, teardown exclusion and concurrent transmit accounting");
    return 0;
}
