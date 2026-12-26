#include <stdint.h>
#include <stdio.h>
#include "ipc.h"
#include "thread.h"

static struct pros_thread test_thread;

struct pros_thread *thread_current(void) { return &test_thread; }

int thread_block(void *channel)
{
    if (!channel || test_thread.state != PROS_THREAD_RUNNING) return -1;
    test_thread.wait_channel = channel;
    test_thread.state = PROS_THREAD_BLOCKED;
    return 0;
}

int thread_wake(struct pros_thread *thread)
{
    if (!thread || thread->state != PROS_THREAD_BLOCKED) return -1;
    thread->state = PROS_THREAD_READY;
    thread->wait_channel = 0;
    return 0;
}

int main(void)
{
    struct pros_ipc_channel channel;
    const uint8_t payload[] = {0xA1u, 0xB2u, 0xC3u};
    uint8_t received[sizeof(payload)] = {0};
    uint32_t received_length = 0u;

    test_thread.state = PROS_THREAD_RUNNING;
    test_thread.blocked_handle = 0x101u;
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
        channel.waiter_count != 0u || test_thread.blocked_handle != 0u ||
        __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&channel.object.type, __ATOMIC_ACQUIRE) != PROS_OBJECT_NONE)
        return 3;

    test_thread.state = PROS_THREAD_RUNNING;
    test_thread.wait_channel = 0;
    test_thread.blocked_handle = 0x102u;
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
        test_thread.blocked_handle != 0x102u ||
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
        test_thread.blocked_object != 0 || test_thread.blocked_handle != 0u ||
        __atomic_load_n(&channel.object.refcount, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&channel.object.type, __ATOMIC_ACQUIRE) != PROS_OBJECT_NONE)
        return 4;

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

    puts("IPC channel and waiter lifetime tests passed");
    return 0;
}
