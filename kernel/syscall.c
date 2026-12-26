#include "syscall.h"
#include "address_space.h"
#include "paging.h"
#include "prosenjit.h"
#include "process.h"
#include "thread.h"
#include "segment_state.h"
#include "intent.h"
#include "ipc.h"
#include "usercopy.h"
#include "../include/abi/syscall.h"

#define COM1_PORT 0x3F8u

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
extern uint64_t cpu_get_kernel_stack(void);

static int syscall_entry_stack_verified;

static int syscall_validate_entry_stack(const volatile uint64_t *cpu_frame) {
    /*
     * syscall_selftest() and other in-kernel callers exercise the dispatcher
     * with synthetic frames. Only a frame whose saved CS has CPL3 came from
     * the privilege transition and is subject to the RSP0/IRET-tail checks.
     */
    if ((cpu_frame[1] & 3u) != 3u)
        return 0;

    struct pros_thread *thread = thread_current();
    uint64_t rsp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    if (!thread || !thread->kernel_stack_base ||
        thread->kernel_stack_size < PROS_THREAD_KERNEL_STACK_SIZE)
        return -1;

    uint64_t base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
    if (base > UINT64_MAX - thread->kernel_stack_size)
        return -1;
    uint64_t top = base + thread->kernel_stack_size;
    if (rsp < base || rsp >= top || cpu_get_kernel_stack() != top)
        return -1;

    /* CPL3 -> CPL0 entry must provide the complete hardware IRET tail. */
    if ((cpu_frame[4] & 3u) != 3u ||
        cpu_frame[3] == 0 || cpu_frame[3] >= 0x0000800000000000ULL)
        return -1;
    return 0;
}

void syscall_dispatch(volatile uint64_t *registers, volatile uint64_t *cpu_frame) {
    if (!registers || !cpu_frame) return;

    if (syscall_validate_entry_stack(cpu_frame) != 0) {
        syscall_serial_write("ProsenjitOS: ERROR CPL3 syscall did not enter on the owning RSP0 stack/frame\n");
        registers[0] = PROSENJIT_SYSCALL_EPERM;
        return;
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
                 * A blocked receive is a continuation of the operation that
                 * originally passed handle authorization. Bind the retry to
                 * that exact handle value, then take a syscall-local pin before
                 * receive retires the thread's pending object reference.
                 */
                if (!current || __atomic_load_n(&current->blocked_handle, __ATOMIC_ACQUIRE) != handle) {
                    if (current &&
                        __atomic_load_n(&pending_object->type, __ATOMIC_ACQUIRE) ==
                            PROS_OBJECT_IPC)
                        (void)ipc_channel_cancel_waiter(
                            (struct pros_ipc_channel *)pending_object, current);
                    if (process) (void)object_release(&process->object);
                    registers[0] = PROSENJIT_SYSCALL_EBADF;
                    return;
                }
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
                (channel_acquired
                    ? security_authorize_retained(process, &intent, tid, &reason)
                    : security_authorize(process, &intent, tid, &reason)) !=
                        PROS_DECISION_ALLOW) {
                if (channel_acquired && current)
                    (void)ipc_channel_cancel_waiter(
                        (struct pros_ipc_channel *)channel_object, current);
                if (channel_object) (void)object_release(channel_object);
                if (process) (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }

            uint8_t message[PROSENJIT_IPC_MESSAGE_MAX];
            uint32_t received = 0u;
ipc_receive_retry:
            ;
            int rc = ipc_channel_receive((struct pros_ipc_channel *)channel_object,
                                         message, (uint32_t)capacity, &received);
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
                __atomic_store_n(&current->blocked_handle, handle, __ATOMIC_RELEASE);
                int wait_rc = ipc_channel_wait((struct pros_ipc_channel *)channel_object,
                                               current);
                if (wait_rc == PROSENJIT_IPC_EALREADY) {
                    current->blocked_syscall = 0;
                    __atomic_store_n(&current->blocked_handle, 0u, __ATOMIC_RELEASE);
                    goto ipc_receive_retry;
                }
                if (wait_rc != PROSENJIT_IPC_OK) {
                    current->blocked_syscall = 0;
                    __atomic_store_n(&current->blocked_handle, 0u, __ATOMIC_RELEASE);
                    (void)object_release(channel_object);
                    (void)object_release(&process->object);
                    registers[0] = PROSENJIT_SYSCALL_EPERM;
                    return;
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
                    ? PROSENJIT_SYSCALL_EPERM : PROSENJIT_SYSCALL_EBADF;
                return;
            }
            if ((received && copy_to_user(&process->address_space, buffer,
                                          message, received) != 0) ||
                copy_to_user(&process->address_space, length_out,
                             &received, sizeof(received)) != 0) {
                (void)object_release(channel_object);
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }
            (void)object_release(channel_object);
            (void)object_release(&process->object);
            registers[0] = received;
            return;
        }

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
