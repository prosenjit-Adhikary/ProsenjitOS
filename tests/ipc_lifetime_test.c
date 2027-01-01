#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include "ipc.h"
#include "thread.h"

static struct pros_thread test_thread;
static _Atomic int defer_next_wake;

struct pros_thread *thread_current(void) { return &test_thread; }

int thread_block(void *channel)
{
    uint32_t expected = PROS_THREAD_RUNNING;
    if (!channel ||
        !__atomic_compare_exchange_n(&test_thread.state, &expected,
                                     PROS_THREAD_BLOCKED, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return -1;
    __atomic_store_n(&test_thread.wait_channel, channel, __ATOMIC_RELEASE);
    return 0;
}

int thread_wake(struct pros_thread *thread)
{
    if (atomic_exchange_explicit(&defer_next_wake, 0, memory_order_acq_rel))
        return 1;
    uint32_t expected = PROS_THREAD_BLOCKED;
    if (!thread ||
        !__atomic_compare_exchange_n(&thread->state, &expected,
                                     PROS_THREAD_READY, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return -1;
    __atomic_store_n(&thread->wait_channel, 0, __ATOMIC_RELEASE);
    return 0;
}

struct ipc_race_args {
    struct pros_ipc_channel *channel;
    _Atomic int start;
    int send_result;
    int cancel_result;
};

static void *ipc_race_sender(void *opaque)
{
    struct ipc_race_args *args = opaque;
    const uint8_t payload[] = {0x51u, 0x62u, 0x73u};
    while (!atomic_load_explicit(&args->start, memory_order_acquire))
        sched_yield();
    args->send_result = ipc_channel_send(args->channel, payload,
                                         sizeof(payload));
    return 0;
}

static void *ipc_race_canceller(void *opaque)
{
    struct ipc_race_args *args = opaque;
    while (!atomic_load_explicit(&args->start, memory_order_acquire))
        sched_yield();
    args->cancel_result = ipc_channel_cancel_waiter(args->channel,
                                                     &test_thread);
    return 0;
}

static int ipc_send_cancel_race_test(void)
{
    const uint8_t expected_payload[] = {0x51u, 0x62u, 0x73u};
    uint8_t received[sizeof(expected_payload)] = {0};
    for (uint32_t round = 0u; round < 256u; ++round) {
        struct pros_ipc_channel channel;
        struct ipc_race_args args = { .channel = &channel };
        atomic_init(&args.start, 0);
        pthread_t sender, canceller;
        uint32_t received_length = 0u;

        test_thread.state = PROS_THREAD_RUNNING;
        test_thread.wait_channel = 0;
        test_thread.blocked_object = 0;
        if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK ||
            ipc_channel_wait(&channel, &test_thread) != PROSENJIT_IPC_OK ||
            channel.waiter_count != 1u ||
            __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 2u)
            return -1;

        if (pthread_create(&sender, 0, ipc_race_sender, &args) != 0)
            return -1;
        if (pthread_create(&canceller, 0, ipc_race_canceller, &args) != 0) {
            atomic_store_explicit(&args.start, 1, memory_order_release);
            (void)pthread_join(sender, 0);
            return -1;
        }
        atomic_store_explicit(&args.start, 1, memory_order_release);
        if (pthread_join(sender, 0) != 0 ||
            pthread_join(canceller, 0) != 0 ||
            args.send_result != PROSENJIT_IPC_OK ||
            args.cancel_result != PROSENJIT_IPC_OK)
            return -1;

        /*
         * Exactly one of send/wake or cancellation wins the channel lock.
         * In either order the waiter is detached and its independent channel
         * reference is released exactly once; the committed message remains.
         */
        if (channel.waiter_count != 0u || channel.count != 1u ||
            __atomic_load_n(&test_thread.blocked_object, __ATOMIC_ACQUIRE) != 0 ||
            __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 1u ||
            (test_thread.state != PROS_THREAD_READY &&
             test_thread.state != PROS_THREAD_BLOCKED))
            return -1;

        test_thread.wait_channel = 0;
        test_thread.state = PROS_THREAD_RUNNING;
        if (ipc_channel_receive(&channel, received, sizeof(received),
                                &received_length) != PROSENJIT_IPC_OK ||
            received_length != sizeof(expected_payload) ||
            received[0] != expected_payload[0] ||
            received[1] != expected_payload[1] ||
            received[2] != expected_payload[2] ||
            object_release(&channel.object) != 0 ||
            __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&channel.object.type, __ATOMIC_ACQUIRE) !=
                PROS_OBJECT_NONE)
            return -1;
    }
    return 0;
}

int main(void)
{
    struct pros_ipc_channel channel;
    const uint8_t payload[] = {0xA1u, 0xB2u, 0xC3u};
    uint8_t received[sizeof(payload)] = {0};
    uint32_t received_length = 0u;

    test_thread.state = PROS_THREAD_RUNNING;
    if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK ||
        ipc_channel_wait(&channel, &test_thread) != PROSENJIT_IPC_OK ||
        channel.waiter_count != 1u ||
        __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 2u)
        return 1;

    /* Simulate closing the owning handle while a waiter is still queued. */
    if (object_release(&channel.object) != 0 ||
        __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 1u ||
        __atomic_load_n(&channel.object.type, __ATOMIC_ACQUIRE) != PROS_OBJECT_IPC)
        return 2;
    if (ipc_channel_cancel_waiter(&channel, &test_thread) != PROSENJIT_IPC_OK ||
        channel.waiter_count != 0u ||
        __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&channel.object.type, __ATOMIC_ACQUIRE) != PROS_OBJECT_NONE)
        return 3;

    test_thread.state = PROS_THREAD_RUNNING;
    test_thread.wait_channel = 0;
    if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK ||
        ipc_channel_wait(&channel, &test_thread) != PROSENJIT_IPC_OK)
        return 4;

    /*
     * A stale/early reschedule notification must not wake a receiver before
     * data is committed. The queued waiter and its channel pin stay intact
     * until a sender publishes a message.
     */
    if (ipc_channel_wake_one(&channel) != PROSENJIT_IPC_EEMPTY ||
        test_thread.state != PROS_THREAD_BLOCKED ||
        test_thread.wait_channel != &channel ||
        channel.waiter_count != 1u ||
        __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 2u)
        return 4;

    if (ipc_channel_send(&channel, payload, sizeof(payload)) != PROSENJIT_IPC_OK ||
        test_thread.state != PROS_THREAD_READY ||
        test_thread.wait_channel != 0 ||
        test_thread.blocked_object != &channel.object ||
        channel.waiter_count != 0u ||
        __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 2u)
        return 4;

    /*
     * Closing the owning handle after wake must not free the channel before
     * the receiver retries the syscall and consumes its message.
     */
    if (object_release(&channel.object) != 0 ||
        __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 1u ||
        __atomic_load_n(&channel.object.type, __ATOMIC_ACQUIRE) != PROS_OBJECT_IPC ||
        ipc_channel_receive(&channel, received, sizeof(received),
                            &received_length) != PROSENJIT_IPC_OK ||
        received_length != sizeof(payload) ||
        received[0] != payload[0] || received[1] != payload[1] ||
        received[2] != payload[2] ||
        test_thread.blocked_object != 0 ||
        __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&channel.object.type, __ATOMIC_ACQUIRE) != PROS_OBJECT_NONE)
        return 4;

    /*
     * A deferred CPL3 wake (frame not published yet) must retain FIFO waiter
     * ownership and the object pin. Once the scheduler retries with a valid
     * frame, the waiter is dequeued exactly once.
     */
    test_thread.state = PROS_THREAD_RUNNING;
    test_thread.wait_channel = 0;
    test_thread.blocked_object = 0;
    if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK ||
        ipc_channel_wait(&channel, &test_thread) != PROSENJIT_IPC_OK)
        return 5;
    atomic_store_explicit(&defer_next_wake, 1, memory_order_release);
    if (ipc_channel_send(&channel, payload, sizeof(payload)) != PROSENJIT_IPC_OK ||
        test_thread.state != PROS_THREAD_BLOCKED ||
        channel.waiter_count != 1u || channel.waiters[0] != &test_thread ||
        test_thread.blocked_object != &channel.object ||
        __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 2u)
        return 5;
    if (ipc_channel_wake_one(&channel) != PROSENJIT_IPC_OK ||
        test_thread.state != PROS_THREAD_READY ||
        channel.waiter_count != 0u || test_thread.blocked_object != &channel.object ||
        __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 2u)
        return 5;
    test_thread.state = PROS_THREAD_RUNNING;
    test_thread.wait_channel = 0;
    if (ipc_channel_receive(&channel, received, sizeof(received),
                            &received_length) != PROSENJIT_IPC_OK ||
        received_length != sizeof(payload) ||
        object_release(&channel.object) != 0)
        return 5;

    /* A failed wake must leave the waiter and its pin available for cancellation. */
    test_thread.state = PROS_THREAD_RUNNING;
    if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK ||
        ipc_channel_wait(&channel, &test_thread) != PROSENJIT_IPC_OK)
        return 5;
    test_thread.state = PROS_THREAD_READY;
    if (ipc_channel_send(&channel, payload, sizeof(payload)) != PROSENJIT_IPC_OK ||
        channel.waiter_count != 1u ||
        __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 2u ||
        ipc_channel_cancel_waiter(&channel, &test_thread) != PROSENJIT_IPC_OK ||
        __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 1u ||
        ipc_channel_receive(&channel, received, sizeof(received),
                            &received_length) != PROSENJIT_IPC_OK ||
        received_length != sizeof(payload) ||
        object_release(&channel.object) != 0)
        return 5;

    /*
     * The failed-wake simulation deliberately leaves scheduler wait metadata
     * intact after cancellation. Model the scheduler/termination cleanup
     * before reusing this synthetic thread in the next fixture.
     */
    test_thread.wait_channel = 0;
    test_thread.state = PROS_THREAD_RUNNING;
    if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK ||
        ipc_channel_wait(&channel, &test_thread) != PROSENJIT_IPC_OK ||
        ipc_channel_cancel_waiter(&channel, &test_thread) != PROSENJIT_IPC_OK ||
        ipc_channel_cancel_waiter(&channel, &test_thread) != PROSENJIT_IPC_EEMPTY ||
        test_thread.blocked_object != 0 ||
        __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 1u ||
        object_release(&channel.object) != 0)
        return 5;

    /* The scheduler owns clearing wait_channel after cancellation. */
    test_thread.wait_channel = 0;
    test_thread.state = PROS_THREAD_RUNNING;

    /*
     * A process may exit after wake but before its receive retry. Teardown
     * must release the pending pin even though the waiter left the queue.
     */
    test_thread.state = PROS_THREAD_RUNNING;
    if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK ||
        ipc_channel_wait(&channel, &test_thread) != PROSENJIT_IPC_OK ||
        ipc_channel_send(&channel, payload, sizeof(payload)) != PROSENJIT_IPC_OK ||
        test_thread.state != PROS_THREAD_READY ||
        channel.waiter_count != 0u ||
        test_thread.blocked_object != &channel.object ||
        object_release(&channel.object) != 0 ||
        __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 1u ||
        ipc_channel_cancel_waiter(&channel, &test_thread) != PROSENJIT_IPC_OK ||
        test_thread.blocked_object != 0 ||
        __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&channel.object.type, __ATOMIC_ACQUIRE) != PROS_OBJECT_NONE)
        return 6;

    /*
     * A stale READY waiter at the FIFO head must not hide a later live
     * receiver. The stale fixture has no object pin; the live receiver owns
     * exactly one pin through its blocked_object until receive retry.
     */
    {
        struct pros_thread stale_waiter = {0};
        stale_waiter.state = PROS_THREAD_READY;
        test_thread.state = PROS_THREAD_RUNNING;
        test_thread.wait_channel = 0;
        test_thread.blocked_object = 0;
        if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK ||
            ipc_channel_wait(&channel, &test_thread) != PROSENJIT_IPC_OK)
            return 7;
        channel.waiters[1] = channel.waiters[0];
        channel.waiters[0] = &stale_waiter;
        channel.waiter_count = 2u;
        if (ipc_channel_send(&channel, payload, sizeof(payload)) !=
                PROSENJIT_IPC_OK ||
            test_thread.state != PROS_THREAD_READY ||
            channel.waiter_count != 1u ||
            channel.waiters[0] != &stale_waiter ||
            channel.waiters[1] != 0 ||
            test_thread.blocked_object != &channel.object ||
            __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 2u)
            return 8;
        /* Retire the deliberately unpinned stale fixture before destruction. */
        channel.waiters[0] = 0;
        channel.waiter_count = 0u;
        if (ipc_channel_receive(&channel, received, sizeof(received),
                                &received_length) != PROSENJIT_IPC_OK ||
            received_length != sizeof(payload) ||
            object_release(&channel.object) != 0 ||
            __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 0u)
            return 9;
    }

    if (ipc_send_cancel_race_test() != 0) {
        fprintf(stderr, "IPC send/cancel waiter race failed\n");
        return 7;
    }

    puts("IPC channel and waiter lifetime tests passed");
    return 0;
}
