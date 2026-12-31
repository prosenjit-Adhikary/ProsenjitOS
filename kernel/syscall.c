#include "syscall.h"
#include "address_space.h"
#include "paging.h"
#include "prosenjit.h"
#include "process.h"
#include "thread.h"
#include "kernel_cpu.h"
#include "cpu_local.h"
#include "segment_state.h"
#include "intent.h"
#include "ipc.h"
#include "usercopy.h"
#include "input.h"
#include "process_spawn.h"
#include "heap.h"
#include "timer.h"
#include "../include/abi/process.h"
#include "../include/abi/syscall.h"

#define COM1_PORT 0x3F8u
 
static struct pros_ipc_channel *syscall_smp_ipc_test_channel;

void syscall_smp_ipc_test_configure(struct pros_ipc_channel *channel)
{
    __atomic_store_n(&syscall_smp_ipc_test_channel, channel, __ATOMIC_RELEASE);
}

static inline void syscall_io_out8(uint16_t port, uint8_t value) {
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint8_t syscall_io_in8(uint16_t port) {
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static int syscall_serial_ready(void) {
    return (syscall_io_in8(COM1_PORT + 5u) & 0x20u) != 0;
}

static void syscall_serial_putc(char c) {
    while (!syscall_serial_ready()) __asm__ volatile ("pause");
    syscall_io_out8(COM1_PORT, (uint8_t)c);
}

static void syscall_serial_write(const char *text) {
    for (uint32_t i = 0; text[i] != '\0'; ++i) {
        if (text[i] == '\n') syscall_serial_putc('\r');
        syscall_serial_putc(text[i]);
    }
}

static void syscall_serial_hex64(uint64_t value) {
    static const char hex[] = "0123456789ABCDEF";
    syscall_serial_write("0x");
    for (int shift = 60; shift >= 0; shift -= 4)
        syscall_serial_putc(hex[(value >> shift) & 0xFu]);
}

static int syscall_rights_valid(uint64_t rights) {
    return rights != 0 &&
           (rights & ~PROSENJIT_CAP_RIGHTS_ALL) == 0;
}

extern void user_mode_exit_trampoline(void);
static int syscall_entry_stack_verified;

static int syscall_validate_entry_stack(
    const volatile uint64_t *cpu_frame)
{
    /*
     * syscall_selftest() and other in-kernel callers exercise the dispatcher
     * with synthetic frames. Only a frame whose saved CS has CPL3 came from
     * the privilege transition and is subject to the RSP0/IRET-tail checks.
     */
    struct pros_thread *thread;
    uint64_t rsp, base, top;

    if ((cpu_frame[1] & 3u) != 3u)
        return 0;

    thread = thread_current();
    if (!thread)
        return -1;
    if (!thread->kernel_stack_base ||
        thread->kernel_stack_size < PROS_THREAD_KERNEL_STACK_SIZE)
        return -2;

    base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
    if (base > UINT64_MAX - thread->kernel_stack_size)
        return -3;
    top = base + thread->kernel_stack_size;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    if (rsp < base || rsp >= top)
        return -4;
    if (kernel_cpu_current_kernel_stack_top() != top)
        return -5;

    /* CPL3 -> CPL0 entry must provide the complete hardware IRET tail. */
    if ((cpu_frame[4] & 3u) != 3u)
        return -6;
    if (cpu_frame[3] == 0 ||
        cpu_frame[3] >= 0x0000800000000000ULL)
        return -7;
    return 0;
}

void syscall_dispatch(volatile uint64_t *registers, volatile uint64_t *cpu_frame) {
    if (!registers || !cpu_frame) return;

    {
        int stack_rc = syscall_validate_entry_stack(cpu_frame);
        if (stack_rc != 0) {
            struct pros_thread *thread = thread_current();
            uint64_t rsp, base = 0u, top = 0u;
            __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
            if (thread && thread->kernel_stack_base &&
                thread->kernel_stack_size <= UINT64_MAX -
                    (uint64_t)(uintptr_t)thread->kernel_stack_base) {
                base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
                top = base + thread->kernel_stack_size;
            }
            syscall_serial_write("ProsenjitOS: ERROR CPL3 syscall entry-stack validation; reason=");
            syscall_serial_hex64((uint64_t)(int64_t)stack_rc);
            syscall_serial_write("; thread=");
            syscall_serial_hex64((uint64_t)(uintptr_t)thread);
            syscall_serial_write("; RSP=");
            syscall_serial_hex64(rsp);
            syscall_serial_write("; stack-base=");
            syscall_serial_hex64(base);
            syscall_serial_write("; stack-top=");
            syscall_serial_hex64(top);
            syscall_serial_write("; TSS-RSP0=");
            syscall_serial_hex64(kernel_cpu_current_kernel_stack_top());
            syscall_serial_write("; CS=");
            syscall_serial_hex64(cpu_frame[1]);
            syscall_serial_write("; user-RSP=");
            syscall_serial_hex64(cpu_frame[3]);
            syscall_serial_write("; SS=");
            syscall_serial_hex64(cpu_frame[4]);
            syscall_serial_write("\n");
            registers[0] = PROSENJIT_SYSCALL_EPERM;
            return;
        }
    }
#ifndef PROSENJIT_HOST_TEST
    if ((cpu_frame[1] & 3u) == 3u) {
        struct pros_thread *current = thread_current();
        if (!current ||
            current->owner_kind != PROS_THREAD_OWNER_PROCESS ||
            !current->process ||
            pros_segment_state_validate_current_thread(current) !=
                PROS_SEGMENT_STATE_OK) {
            syscall_serial_write("ProsenjitOS: ERROR syscall FS/GS state does not match current thread\n");
            registers[0] = PROSENJIT_SYSCALL_EPERM;
            return;
        }
        pros_segment_state_note_user_entry();
    }
#endif
    if ((cpu_frame[1] & 3u) == 3u && !syscall_entry_stack_verified) {
        syscall_entry_stack_verified = 1;
        syscall_serial_write("ProsenjitOS: CPL3 syscall per-thread RSP0 and five-word frame validation passed\n");
    }

    struct pros_process *policy_process = process_current();
    uint64_t syscall_number = registers[0];
    if (policy_process && syscall_number >= 1 && syscall_number <= 64 &&
        (process_allowed_syscalls(policy_process) & (1ULL << (syscall_number - 1U))) == 0) {
        registers[0] = PROSENJIT_SYSCALL_EPERM;
        return;
    }

    switch (registers[0]) {
        case PROSENJIT_SYS_GET_VERSION:
            registers[0] = PROSENJIT_ABI_VERSION;
            return;

        case PROSENJIT_SYS_HANDLE_DUP: {
            struct pros_process *process = process_current();
            uint64_t source_handle = registers[5];
            uint64_t requested_rights = registers[4];
            uint16_t object_type = PROS_OBJECT_NONE;

            if (!syscall_rights_valid(requested_rights)) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            struct pros_intent intent;
            uint64_t reason = PROS_REASON_NONE;
            uint64_t tid = 0;
            struct pros_thread *current = thread_current();

            if (current) tid = current->tid;
            /*
             * A zero source handle is an explicitly tested invalid-capability
             * case. Reject it before object-type/intent construction so the
             * diagnostic identifies the actual failure instead of reporting
             * the cascading type_rc/intent_rc sentinel values as a policy
             * authorization failure. The syscall still fails closed with EPERM.
             */
            if (source_handle == PROSENJIT_HANDLE_INVALID) {
                syscall_serial_write("ProsenjitOS: DUP rejected: invalid source handle=0 rights=");
                syscall_serial_hex64(requested_rights);
                syscall_serial_write(" tid=");
                syscall_serial_hex64(tid);
                syscall_serial_write("\n");
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            int type_rc = process ? process_handle_type(process, source_handle, &object_type) : -1;
            int intent_rc = -1;
            enum pros_security_decision decision = PROS_DECISION_DENY;
            if (type_rc == 0)
                intent_rc = security_make_intent(&intent, PROS_INTENT_DUPLICATE,
                                                 object_type, source_handle,
                                                 requested_rights);
            if (intent_rc == 0)
                decision = security_authorize(process, &intent, tid, &reason);

            if (!process || type_rc != 0 || intent_rc != 0 ||
                decision != PROS_DECISION_ALLOW) {
                syscall_serial_write("ProsenjitOS: DUP denied: process=");
                syscall_serial_hex64((uint64_t)(uintptr_t)process);
                syscall_serial_write(" handle=");
                syscall_serial_hex64(source_handle);
                syscall_serial_write(" rights=");
                syscall_serial_hex64(requested_rights);
                syscall_serial_write(" type=");
                syscall_serial_hex64(object_type);
                syscall_serial_write(" type_rc=");
                syscall_serial_hex64((uint64_t)(int64_t)type_rc);
                syscall_serial_write(" intent_rc=");
                syscall_serial_hex64((uint64_t)(int64_t)intent_rc);
                syscall_serial_write(" decision=");
                syscall_serial_hex64((uint64_t)decision);
                syscall_serial_write(" reason=");
                syscall_serial_hex64(reason);
                syscall_serial_write(" tid=");
                syscall_serial_hex64(tid);
                syscall_serial_write("\n");
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }

            uint64_t new_handle = process_duplicate_handle(process,
                                                            source_handle,
                                                            requested_rights);
            if (new_handle == PROSENJIT_HANDLE_INVALID) {
                syscall_serial_write("ProsenjitOS: DUP operation failed, source=");
                syscall_serial_hex64(source_handle);
                syscall_serial_write(" rights=");
                syscall_serial_hex64(requested_rights);
                syscall_serial_write("\n");
                registers[0] = PROSENJIT_SYSCALL_EPERM;
            } else {
                registers[0] = new_handle;
            }
            return;
        }

        case PROSENJIT_SYS_HANDLE_TRANSFER: {
            /* The current-process slot owns a persistent reference; pin the
             * target independently across authorization and table transfer. */
            struct pros_process *source = process_current();
            uint64_t source_handle = registers[5];
            uint64_t target_pid = registers[4];
            uint64_t requested_rights = registers[3];
            uint64_t mode = registers[2];
            struct pros_process *target = process_lookup_retain(target_pid);
            struct pros_thread *current = thread_current();
            uint64_t tid = current ? current->tid : 0;
            uint16_t object_type = PROS_OBJECT_NONE;
            struct pros_intent intent;
            uint64_t reason = PROS_REASON_NONE;

            if (!source || !target || source == target ||
                mode > 1 || !syscall_rights_valid(requested_rights) ||
                process_handle_type(source, source_handle, &object_type) != 0 ||
                security_make_intent(&intent, PROS_INTENT_TRANSFER,
                                     object_type, source_handle,
                                     requested_rights) != 0 ||
                security_authorize(source, &intent, tid, &reason) != PROS_DECISION_ALLOW) {
                if (target)
                    (void)object_release(&target->object);
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }

            uint64_t new_handle = mode == 0
                ? process_transfer_handle_copy(source, target, source_handle, requested_rights)
                : process_transfer_handle_move(source, target, source_handle, requested_rights);
            (void)object_release(&target->object);
            registers[0] = (new_handle == PROSENJIT_HANDLE_INVALID)
                ? PROSENJIT_SYSCALL_EPERM : new_handle;
            return;
        }

        case PROSENJIT_SYS_HANDLE_CLOSE: {
            struct pros_process *process = process_current();
            uint64_t handle = registers[5];
            if (!process) {
                syscall_serial_write("ProsenjitOS: CLOSE failed: no current process, handle=");
                syscall_serial_hex64(handle);
                syscall_serial_write("\n");
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }
            if (process_close_handle(process, handle) != 0) {
                syscall_serial_write("ProsenjitOS: CLOSE failed: invalid/stale handle=");
                syscall_serial_hex64(handle);
                syscall_serial_write("\n");
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }
            registers[0] = PROSENJIT_SYSCALL_OK;
            return;
        }

        case PROSENJIT_SYS_IPC_SEND: {
            struct pros_process *process = process_current_retain();
            struct pros_object *channel_object = 0;
            uint64_t handle = registers[5], buffer = registers[4], length = registers[3];
            struct pros_thread *current = thread_current();
            uint64_t tid = current ? current->tid : 0;
            struct pros_intent intent;
            uint64_t reason = PROS_REASON_NONE;

            if (!process || length > PROSENJIT_IPC_MESSAGE_MAX ||
                address_space_validate_user_range(&process->address_space, buffer,
                                                   length ? length : 1u, 0) != 0 ||
                process_acquire_handle(process, handle, PROSENJIT_CAP_WRITE,
                                       PROS_OBJECT_IPC, &channel_object) != 0 ||
                security_make_intent(&intent, PROS_INTENT_WRITE, PROS_OBJECT_IPC,
                                     handle, PROSENJIT_CAP_WRITE) != 0 ||
                security_authorize(process, &intent, tid, &reason) != PROS_DECISION_ALLOW) {
                if (channel_object) (void)object_release(channel_object);
                if (process) (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }

            uint8_t message[PROSENJIT_IPC_MESSAGE_MAX];
            if (length && copy_from_user(&process->address_space, message,
                                         buffer, length) != 0) {
                (void)object_release(channel_object);
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }

            struct pros_ipc_channel *smp_test_channel =
                __atomic_load_n(&syscall_smp_ipc_test_channel, __ATOMIC_ACQUIRE);
            if (smp_test_channel &&
                channel_object == &smp_test_channel->object) {
                struct pros_cpu_local *cpu = kernel_cpu_current_local();
                uint64_t cpu_id = cpu ? cpu->logical_id : UINT64_MAX;
                uint64_t receiver_cpu = __atomic_load_n(
                    (volatile uint64_t *)(uintptr_t)(PROSENJIT_USER_TEST_VA + 56u),
                    __ATOMIC_ACQUIRE);
                if (cpu_id == receiver_cpu || cpu_id >= 4u) {
                    (void)object_release(channel_object);
                    (void)object_release(&process->object);
                    registers[0] = PROSENJIT_SYSCALL_EPERM;
                    return;
                }
                __atomic_store_n(
                    (volatile uint64_t *)(uintptr_t)(PROSENJIT_USER_TEST_VA + 64u),
                    cpu_id, __ATOMIC_RELEASE);
            }
            int rc = ipc_channel_send((struct pros_ipc_channel *)channel_object,
                                      message, (uint32_t)length);
            (void)object_release(channel_object);
            (void)object_release(&process->object);
            registers[0] = rc == PROSENJIT_IPC_OK ? PROSENJIT_SYSCALL_OK :
                (rc == PROSENJIT_IPC_EFULL ? PROSENJIT_SYSCALL_EPERM :
                                             PROSENJIT_SYSCALL_EBADF);
            return;
        }

        case PROSENJIT_SYS_IPC_RECEIVE: {
            struct pros_process *process = process_current_retain();
            struct pros_object *channel_object = 0;
            uint64_t handle = registers[5], buffer = registers[4];
            uint64_t capacity = registers[3], length_out = registers[2];
            struct pros_thread *current = thread_current();
            uint64_t tid = current ? current->tid : 0;
            struct pros_intent intent;
            uint64_t reason = PROS_REASON_NONE;

            struct pros_object *pending_object = current
                ? __atomic_load_n(&current->blocked_object, __ATOMIC_ACQUIRE) : 0;
            int channel_acquired = 0;
            if (pending_object) {
                /*
                 * A blocked receive already owns the channel across wakeup.
                 * Take a separate syscall-local pin before ipc_channel_receive
                 * retires the thread's pending pin. This also lets the retry
                 * finish if the original handle was closed while blocked.
                 */
                if (__atomic_load_n(&pending_object->type, __ATOMIC_ACQUIRE) !=
                        PROS_OBJECT_IPC ||
                    object_retain(pending_object) != 0) {
                    if (process) (void)object_release(&process->object);
                    registers[0] = PROSENJIT_SYSCALL_EBADF;
                    return;
                }
                channel_object = pending_object;
                channel_acquired = 1;
            }
            if (!process || capacity > PROSENJIT_IPC_MESSAGE_MAX || !capacity ||
                address_space_validate_user_range(&process->address_space, buffer,
                                                   capacity, 1) != 0 ||
                address_space_validate_user_range(&process->address_space, length_out,
                                                   sizeof(uint32_t), 1) != 0 ||
                (!channel_acquired &&
                 process_acquire_handle(process, handle, PROSENJIT_CAP_READ,
                                        PROS_OBJECT_IPC, &channel_object) != 0) ||
                security_make_intent(&intent, PROS_INTENT_READ, PROS_OBJECT_IPC,
                                     handle, PROSENJIT_CAP_READ) != 0 ||
                security_authorize(process, &intent, tid, &reason) != PROS_DECISION_ALLOW) {
                if (channel_object) (void)object_release(channel_object);
                if (process) (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }

            struct pros_ipc_receive_reservation reservation = {0};
            uint32_t received = 0u;
ipc_receive_retry:
            ;
            int rc = ipc_channel_reserve_receive(
                (struct pros_ipc_channel *)channel_object,
                (uint32_t)capacity, &reservation);
            if (rc == PROSENJIT_IPC_EEMPTY) {
                if (!current || !thread_has_runnable()) {
                    (void)object_release(channel_object);
                    (void)object_release(&process->object);
                    registers[0] = PROSENJIT_SYSCALL_EPERM;
                    return;
                }
                current->interrupt_frame = 0;
                current->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
                current->blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;
                int wait_rc = ipc_channel_wait((struct pros_ipc_channel *)channel_object,
                                               current);
                if (wait_rc == PROSENJIT_IPC_EALREADY) {
                    current->blocked_syscall = 0;
                    goto ipc_receive_retry;
                }
                if (wait_rc != PROSENJIT_IPC_OK) {
                    current->blocked_syscall = 0;
                    (void)object_release(channel_object);
                    (void)object_release(&process->object);
                    registers[0] = PROSENJIT_SYSCALL_EPERM;
                    return;
                }
                /*
                 * Publish the test gate only after successful waiter registration has
                 * linked this thread into the channel waiter queue and
                 * released the channel lock. The remote CPL3 sender may now
                 * race the still-unpublished interrupt frame; the scheduler's
                 * post-frame IPC retry must recover that early wake.
                 */
                struct pros_ipc_channel *smp_test_channel =
                    __atomic_load_n(&syscall_smp_ipc_test_channel, __ATOMIC_ACQUIRE);
                if (smp_test_channel &&
                    channel_object == &smp_test_channel->object) {
                    struct pros_cpu_local *cpu = kernel_cpu_current_local();
                    uint64_t cpu_id = cpu ? cpu->logical_id : UINT64_MAX;
                    __atomic_store_n(
                        (volatile uint64_t *)(uintptr_t)(PROSENJIT_USER_TEST_VA + 56u),
                        cpu_id, __ATOMIC_RELAXED);
                    __atomic_store_n(
                        (volatile uint8_t *)(uintptr_t)(PROSENJIT_USER_TEST_VA + 48u),
                        0xA5u, __ATOMIC_RELEASE);
                }
                /* Wait queue now owns an independent reference to the channel. */
                (void)object_release(channel_object);
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_INTERNAL_BLOCK;
                return;
            }
            if (rc != PROSENJIT_IPC_OK) {
                (void)object_release(channel_object);
                (void)object_release(&process->object);
                registers[0] = rc == PROSENJIT_IPC_EMSGSIZE
                    ? PROSENJIT_SYSCALL_E2BIG :
                    (rc == PROSENJIT_IPC_EBUSY ? PROSENJIT_SYSCALL_EAGAIN :
                                                 PROSENJIT_SYSCALL_EBADF);
                return;
            }
            received = reservation.length;
            if ((received && copy_to_user(&process->address_space, buffer,
                                          reservation.data, received) != 0) ||
                copy_to_user(&process->address_space, length_out,
                             &received, sizeof(received)) != 0) {
                ipc_channel_cancel_receive(
                    (struct pros_ipc_channel *)channel_object, &reservation);
                (void)object_release(channel_object);
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EFAULT;
                return;
            }
            rc = ipc_channel_commit_receive(
                (struct pros_ipc_channel *)channel_object, &reservation);
            if (rc != PROSENJIT_IPC_OK)
                ipc_channel_cancel_receive(
                    (struct pros_ipc_channel *)channel_object, &reservation);
            (void)object_release(channel_object);
            (void)object_release(&process->object);
            registers[0] = rc == PROSENJIT_IPC_OK
                ? PROSENJIT_SYSCALL_OK : PROSENJIT_SYSCALL_EAGAIN;
            return;
        }

        case PROSENJIT_SYS_INPUT_READ: {
            struct pros_process *process = process_current_retain();
            struct pros_input_event events[PROS_INPUT_QUEUE_CAPACITY];
            struct pros_input_batch batch;
            uint64_t user_buffer = registers[5];
            uint64_t capacity = registers[4];
            uint64_t user_count = registers[3];
            uint32_t count = 0u;
            int rc;

            if ((cpu_frame[1] & 3u) != 3u || !process ||
                capacity == 0u || capacity > PROS_INPUT_QUEUE_CAPACITY ||
                address_space_validate_user_range(
                    &process->address_space, user_buffer,
                    capacity * sizeof(struct pros_input_event), 1) != 0 ||
                address_space_validate_user_range(
                    &process->address_space, user_count,
                    sizeof(count), 1) != 0) {
                if (process)
                    (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }

            rc = pros_input_reserve_events(events, (uint32_t)capacity,
                                           &batch);
            if (rc == PROS_INPUT_ENOENT) {
                if (copy_to_user(&process->address_space, user_count,
                                 &count, sizeof(count)) != 0) {
                    (void)object_release(&process->object);
                    registers[0] = PROSENJIT_SYSCALL_EBADF;
                    return;
                }
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_OK;
                return;
            }
            if (rc != PROS_INPUT_OK) {
                (void)object_release(&process->object);
                registers[0] = rc == PROS_INPUT_EBUSY
                    ? PROSENJIT_SYSCALL_EPERM : PROSENJIT_SYSCALL_EBADF;
                return;
            }

            count = batch.count;
            if (copy_to_user(&process->address_space, user_buffer, events,
                    (uint64_t)count * sizeof(struct pros_input_event)) != 0 ||
                copy_to_user(&process->address_space, user_count,
                    &count, sizeof(count)) != 0) {
                pros_input_cancel_events(&batch);
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }

            rc = pros_input_commit_events(&batch);
            (void)object_release(&process->object);
            registers[0] = rc == PROS_INPUT_OK
                ? PROSENJIT_SYSCALL_OK : PROSENJIT_SYSCALL_EPERM;
            return;
        }

        case PROSENJIT_SYS_PROCESS_EXIT: {
            struct pros_process *process = process_current();
            int32_t exit_code = (int32_t)registers[5];
            if ((cpu_frame[1] & 3u) != 3u || !process) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            if (process_exit(process, exit_code) != 0) {
                registers[0] = PROSENJIT_SYSCALL_EBUSY;
                return;
            }
            /* The syscall assembly switches to the next runnable thread. */
            registers[0] = PROSENJIT_SYSCALL_INTERNAL_BLOCK;
            return;
        }

        case PROSENJIT_SYS_PROCESS_WAIT: {
            struct pros_process *parent = process_current_retain();
            uint64_t pid = registers[5];
            uint64_t status_out = registers[4];
            int32_t exit_code = 0;
            int status;

            if ((cpu_frame[1] & 3u) != 3u || !parent || pid == 0u ||
                address_space_validate_user_range(
                    &parent->address_space, status_out, sizeof(exit_code), 1) != 0) {
                if (parent) (void)object_release(&parent->object);
                registers[0] = PROSENJIT_SYSCALL_EFAULT;
                return;
            }
            status = process_child_wait_status(parent, pid, &exit_code);
            if (status == 0) {
                (void)object_release(&parent->object);
                registers[0] = PROSENJIT_SYSCALL_EAGAIN;
                return;
            }
            if (status < 0) {
                (void)object_release(&parent->object);
                registers[0] = PROSENJIT_SYSCALL_ENOENT;
                return;
            }
            if (process_wait(parent, pid, &exit_code) != 0) {
                (void)object_release(&parent->object);
                registers[0] = PROSENJIT_SYSCALL_EAGAIN;
                return;
            }
            pros_process_spawn_note_reaped(parent, pid);
            if (copy_to_user(&parent->address_space, status_out,
                             &exit_code, sizeof(exit_code)) != 0) {
                (void)object_release(&parent->object);
                registers[0] = PROSENJIT_SYSCALL_EFAULT;
                return;
            }
            (void)object_release(&parent->object);
            registers[0] = PROSENJIT_SYSCALL_OK;
            return;
        }

        case PROSENJIT_SYS_PROCESS_SPAWN: {
            struct pros_process *parent = process_current_retain();
            uint64_t user_blob = registers[5];
            uint64_t blob_bytes = registers[4];
            uint64_t child_pid = 0u;
            uint64_t cleanup_token = 0u;
            uint8_t *blob;
            int rc;

            registers[3] = 0u; /* RDX is the rollback token on failure. */
            if ((cpu_frame[1] & 3u) != 3u || !parent ||
                blob_bytes < sizeof(struct prosenjit_process_spawn_request_v1) ||
                blob_bytes > PROSENJIT_PROCESS_SPAWN_MAX_REQUEST_BYTES ||
                address_space_validate_user_range(
                    &parent->address_space, user_blob, blob_bytes, 0) != 0) {
                if (parent) (void)object_release(&parent->object);
                registers[0] = PROSENJIT_SYSCALL_EFAULT;
                return;
            }
            blob = (uint8_t *)kmalloc(blob_bytes);
            if (!blob) {
                (void)object_release(&parent->object);
                registers[0] = PROSENJIT_SYSCALL_ENOMEM;
                return;
            }
            if (copy_from_user(&parent->address_space, blob,
                               user_blob, blob_bytes) != 0) {
                kfree(blob);
                (void)object_release(&parent->object);
                registers[0] = PROSENJIT_SYSCALL_EFAULT;
                return;
            }
            rc = pros_process_spawn_user_blob(
                parent, blob, (uint32_t)blob_bytes,
                &child_pid, &cleanup_token);
            kfree(blob);
            (void)object_release(&parent->object);
            registers[3] = cleanup_token;
            if (rc == PROS_PROCESS_SPAWN_OK) {
                registers[0] = child_pid;
            } else if (rc == PROS_PROCESS_SPAWN_ENOMEM) {
                registers[0] = PROSENJIT_SYSCALL_ENOMEM;
            } else if (rc == PROS_PROCESS_SPAWN_E2BIG) {
                registers[0] = PROSENJIT_SYSCALL_E2BIG;
            } else if (rc == PROS_PROCESS_SPAWN_EBUSY ||
                       rc == PROS_PROCESS_SPAWN_ECLEANUP) {
                registers[0] = rc == PROS_PROCESS_SPAWN_ECLEANUP
                    ? PROSENJIT_SYSCALL_EIO : PROSENJIT_SYSCALL_EBUSY;
            } else if (rc == PROS_PROCESS_SPAWN_ESECURITY ||
                       rc == PROS_PROCESS_SPAWN_EPERM) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
            } else if (rc == PROS_PROCESS_SPAWN_ENOENT) {
                registers[0] = PROSENJIT_SYSCALL_ENOENT;
            } else if (rc == PROS_PROCESS_SPAWN_EFORMAT ||
                       rc == PROS_PROCESS_SPAWN_EINVAL) {
                registers[0] = PROSENJIT_SYSCALL_EINVAL;
            } else {
                registers[0] = PROSENJIT_SYSCALL_EIO;
            }
            return;
        }

        case PROSENJIT_SYS_PROCESS_SPAWN_CLEANUP_RETRY: {
            struct pros_process *parent = process_current_retain();
            int rc;
            if ((cpu_frame[1] & 3u) != 3u || !parent) {
                if (parent) (void)object_release(&parent->object);
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            rc = pros_process_spawn_cleanup_retry(parent, registers[5]);
            (void)object_release(&parent->object);
            registers[0] = rc == PROS_PROCESS_SPAWN_OK
                ? PROSENJIT_SYSCALL_OK :
                (rc == PROS_PROCESS_SPAWN_EBUSY
                    ? PROSENJIT_SYSCALL_EAGAIN :
                     PROSENJIT_SYSCALL_EPERM);
            return;
        }

        case PROSENJIT_SYS_PROCESS_TERMINATE: {
            struct pros_process *parent = process_current_retain();
            int rc;
            if ((cpu_frame[1] & 3u) != 3u || !parent) {
                if (parent) (void)object_release(&parent->object);
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            rc = process_terminate_child(
                parent, registers[5], (int32_t)registers[4]);
            (void)object_release(&parent->object);
            registers[0] = rc == 0 ? PROSENJIT_SYSCALL_OK :
                (rc == -2 ? PROSENJIT_SYSCALL_EAGAIN :
                            PROSENJIT_SYSCALL_EPERM);
            return;
        }

        case PROSENJIT_SYS_IPC_CREATE: {
            struct pros_process *process = process_current_retain();
            uint64_t send_handle = PROSENJIT_HANDLE_INVALID;
            uint64_t receive_handle = PROSENJIT_HANDLE_INVALID;
            int rc;
            if ((cpu_frame[1] & 3u) != 3u || !process) {
                if (process) (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            rc = ipc_channel_create_pair(process, &send_handle, &receive_handle);
            (void)object_release(&process->object);
            if (rc != PROSENJIT_IPC_OK) {
                registers[0] = rc == PROSENJIT_IPC_EFULL
                    ? PROSENJIT_SYSCALL_ENOMEM : PROSENJIT_SYSCALL_EIO;
                registers[3] = 0u;
                return;
            }
            registers[0] = send_handle;
            registers[3] = receive_handle;
            return;
        }

        case PROSENJIT_SYS_IPC_TRY_RECEIVE: {
            struct pros_process *process = process_current_retain();
            struct pros_object *channel_object = 0;
            uint64_t handle = registers[5], buffer = registers[4];
            uint64_t capacity = registers[3], length_out = registers[2];
            struct pros_intent intent;
            struct pros_thread *current = thread_current();
            uint64_t tid = current ? current->tid : 0u;
            uint64_t reason = PROS_REASON_NONE;
            struct pros_ipc_receive_reservation reservation = {0};
            uint32_t received = 0u;
            int rc;

            if ((cpu_frame[1] & 3u) != 3u || !process ||
                capacity == 0u || capacity > PROSENJIT_IPC_MESSAGE_MAX ||
                address_space_validate_user_range(
                    &process->address_space, buffer, capacity, 1) != 0 ||
                address_space_validate_user_range(
                    &process->address_space, length_out, sizeof(received), 1) != 0 ||
                process_acquire_handle(process, handle, PROSENJIT_CAP_READ,
                    PROS_OBJECT_IPC, &channel_object) != 0 ||
                security_make_intent(&intent, PROS_INTENT_READ, PROS_OBJECT_IPC,
                    handle, PROSENJIT_CAP_READ) != 0 ||
                security_authorize(process, &intent, tid, &reason) !=
                    PROS_DECISION_ALLOW) {
                if (channel_object) (void)object_release(channel_object);
                if (process) (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }

            rc = ipc_channel_reserve_receive(
                (struct pros_ipc_channel *)channel_object,
                (uint32_t)capacity, &reservation);
            if (rc == PROSENJIT_IPC_EEMPTY) {
                if (copy_to_user(&process->address_space, length_out,
                                 &received, sizeof(received)) != 0)
                    rc = PROSENJIT_IPC_EINVAL;
                else
                    rc = PROSENJIT_IPC_EEMPTY;
            } else if (rc == PROSENJIT_IPC_OK) {
                received = reservation.length;
                if ((received && copy_to_user(&process->address_space, buffer,
                                              reservation.data, received) != 0) ||
                    copy_to_user(&process->address_space, length_out,
                                 &received, sizeof(received)) != 0) {
                    ipc_channel_cancel_receive(
                        (struct pros_ipc_channel *)channel_object, &reservation);
                    rc = PROSENJIT_IPC_EINVAL;
                } else {
                    rc = ipc_channel_commit_receive(
                        (struct pros_ipc_channel *)channel_object, &reservation);
                    if (rc != PROSENJIT_IPC_OK)
                        ipc_channel_cancel_receive(
                            (struct pros_ipc_channel *)channel_object, &reservation);
                }
            }
            (void)object_release(channel_object);
            (void)object_release(&process->object);

            if (rc == PROSENJIT_IPC_OK)
                registers[0] = PROSENJIT_SYSCALL_OK;
            else if (rc == PROSENJIT_IPC_EEMPTY || rc == PROSENJIT_IPC_EBUSY)
                registers[0] = PROSENJIT_SYSCALL_EAGAIN;
            else if (rc == PROSENJIT_IPC_EMSGSIZE)
                registers[0] = PROSENJIT_SYSCALL_E2BIG;
            else
                registers[0] = PROSENJIT_SYSCALL_EFAULT;
            return;
        }

        case PROSENJIT_SYS_SCHED_YIELD:
            if ((cpu_frame[1] & 3u) != 3u) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            registers[0] = PROSENJIT_SYSCALL_INTERNAL_BLOCK;
            return;

        case PROSENJIT_SYS_CLOCK_MONOTONIC:
            if ((cpu_frame[1] & 3u) != 3u) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            registers[0] = timer_ticks();
            registers[3] = timer_frequency_hz();
            return;

        case PROSENJIT_SYS_USER_TEST_COMPLETE: {
            struct pros_process *process = process_current();
            if ((cpu_frame[1] & 3ULL) != 3ULL) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }

            if (!process ||
                address_space_validate_user_range(&process->address_space,
                                                  PROSENJIT_USER_TEST_VA, 1, 0) != 0) {
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }

            if (((volatile uint8_t *)(uintptr_t)PROSENJIT_USER_TEST_VA)[0] != 0x5A) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }

            if (__atomic_load_n(
                    (volatile uint64_t *)(uintptr_t)(PROSENJIT_USER_TEST_VA + 40u),
                    __ATOMIC_ACQUIRE) != 0u) {
                uint64_t receiver_cpu = __atomic_load_n(
                    (volatile uint64_t *)(uintptr_t)(PROSENJIT_USER_TEST_VA + 56u),
                    __ATOMIC_ACQUIRE);
                uint64_t sender_cpu = __atomic_load_n(
                    (volatile uint64_t *)(uintptr_t)(PROSENJIT_USER_TEST_VA + 64u),
                    __ATOMIC_ACQUIRE);
                uint32_t message_length = *(volatile uint32_t *)(uintptr_t)
                    (PROSENJIT_USER_TEST_VA + 88u);
                volatile uint8_t *message = (volatile uint8_t *)(uintptr_t)
                    (PROSENJIT_USER_TEST_VA + 80u);
                if (__atomic_load_n(
                        (volatile uint8_t *)(uintptr_t)(PROSENJIT_USER_TEST_VA + 48u),
                        __ATOMIC_ACQUIRE) != 0xA5u ||
                    receiver_cpu >= 4u || sender_cpu >= 4u ||
                    receiver_cpu == sender_cpu || message_length != 3u ||
                    message[0] != 'S' || message[1] != 'M' || message[2] != 'P') {
                    syscall_serial_write(
                        "ProsenjitOS: ERROR SMP cross-CPU blocked IPC wake/resume validation failed\n");
                    registers[0] = PROSENJIT_SYSCALL_EPERM;
                    return;
                }
                syscall_serial_write(
                    "ProsenjitOS: SMP cross-CPU blocked IPC wake/resume passed; receiver CPU=");
                syscall_serial_hex64(receiver_cpu);
                syscall_serial_write("; sender CPU=");
                syscall_serial_hex64(sender_cpu);
                syscall_serial_write("\n");
            }

            /*
             * INT 0x80 entered from CPL3. Do not rewrite its IRET
             * frame to a CPL0 CS: IRET is a return mechanism, not a
             * privilege-escalation mechanism. The assembly syscall exit
             * path converts this internal sentinel into a direct jump
             * to the kernel trampoline.
             */
            registers[0] = PROSENJIT_SYSCALL_INTERNAL_EXIT;
            return;
        }

        default:
            registers[0] = PROSENJIT_SYSCALL_ENOSYS;
            return;
    }
}


int syscall_selftest(struct pros_process *process) {
    volatile uint64_t regs[6] = { 0, 0, 0, 0, 0, 0 };
    volatile uint64_t frame[7] = { 0, 0, 0, 0, 0, 0, 0 };
    uint64_t saved_policy = process ? process->syscall_policy : 0;

    syscall_dispatch(regs, frame);
    if (regs[0] != PROSENJIT_SYSCALL_ENOSYS)
        return -1;

    regs[0] = PROSENJIT_SYS_GET_VERSION;
    syscall_dispatch(regs, frame);
    if (regs[0] != PROSENJIT_ABI_VERSION)
        return -2;

    if (process) {
        process->syscall_policy = 0;
        regs[0] = PROSENJIT_SYS_GET_VERSION;
        syscall_dispatch(regs, frame);
        if (regs[0] != PROSENJIT_SYSCALL_EPERM) {
            process->syscall_policy = saved_policy;
            return -3;
        }

        process->syscall_policy = saved_policy;
        regs[0] = 0xFFFFFFFFULL;
        syscall_dispatch(regs, frame);
        if (regs[0] != PROSENJIT_SYSCALL_ENOSYS)
            return -4;
    }

    syscall_dispatch(0, frame);
    syscall_dispatch(regs, 0);
    return 0;
}
