#include "syscall.h"
#include "address_space.h"
#include "paging.h"
#include "prosenjit.h"
#include "process.h"
#include "thread.h"
#include "wait_worker.h"
#include "heap.h"
#include "linux_vfs_fd.h"

extern uint64_t cpu_get_kernel_stack(void);
#include "intent.h"
#include "ipc.h"
#include "usercopy.h"
#include "timer.h"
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

void syscall_debug_selected_frame(struct pros_interrupt_frame *next_frame) {
    static uint32_t schedule_diag_count;
    if (schedule_diag_count < 16u) {
        struct pros_thread *owner = thread_current();
        struct pros_process *owner_process = process_current();
        syscall_serial_write("ProsenjitOS: syscall schedule diag next_frame=");
        syscall_serial_hex64((uint64_t)(uintptr_t)next_frame);
        syscall_serial_write(" next_cs=");
        syscall_serial_hex64(next_frame ? next_frame->cs : 0u);
        syscall_serial_write(" next_rip=");
        syscall_serial_hex64(next_frame ? next_frame->rip : 0u);
        syscall_serial_write(" current_thread=");
        syscall_serial_hex64((uint64_t)(uintptr_t)owner);
        syscall_serial_write(" tid=");
        syscall_serial_hex64(owner ? owner->tid : 0u);
        syscall_serial_write(" owner_kind=");
        syscall_serial_hex64(owner ? owner->owner_kind : 0u);
        syscall_serial_write(" state=");
        syscall_serial_hex64(owner ? owner->state : 0u);
        syscall_serial_write(" process_pid=");
        syscall_serial_hex64(owner_process ? owner_process->pid : 0u);
        syscall_serial_write(" rsp0=");
        syscall_serial_hex64(cpu_get_kernel_stack());
        syscall_serial_write(" stack_top=");
        syscall_serial_hex64(owner && owner->kernel_stack_base
            ? (uint64_t)(uintptr_t)owner->kernel_stack_base + owner->kernel_stack_size
            : 0u);
        syscall_serial_write("\n");
        ++schedule_diag_count;
    }
}

#define PROSENJIT_SYSCALL_FD_IO_MAX (64u * 1024u)

static int syscall_fd_number(uint64_t raw, int32_t *fd_out)
{
    if (!fd_out || raw >= PROS_LINUX_FD_MAX)
        return -1;
    *fd_out = (int32_t)raw;
    return 0;
}

/*
 * Commit read bytes to guest memory before publishing the shared file cursor.
 * The VFS keeps its operation gate held during this callback and rolls the
 * cursor back if usercopy reports a fault.
 */
struct syscall_fd_copyout_context {
    struct pros_process *process;
    uint64_t user_destination;
    uint8_t failed;
};

static int syscall_fd_copyout_commit(void *opaque, const void *buffer,
                                     uint32_t length)
{
    struct syscall_fd_copyout_context *context =
        (struct syscall_fd_copyout_context *)opaque;
    if (!context || !context->process || !buffer || length == 0u ||
        copy_to_user(&context->process->address_space,
                     context->user_destination, buffer, length) != 0) {
        if (context)
            context->failed = 1u;
        return -1;
    }
    return 0;
}

/*
 * FD read/write syscall staging. User memory is copied only through the
 * validated usercopy layer; provider callbacks receive kernel buffers.
 * The first FD acquire pins the description across usercopy and VFS I/O.
 */
static uint64_t syscall_fd_read_write(struct pros_process *process,
                                      int32_t fd, uint64_t user_buffer,
                                      uint64_t length, int write_operation)
{
    struct pros_linux_vfs_description *description = 0;
    uint64_t native_rights = 0u;
    uint32_t descriptor_flags = 0u;
    uint32_t transferred = 0u;
    uint8_t usercopy_failed = 0u;
    uint8_t *buffer;
    uint64_t required = write_operation ? PROSENJIT_CAP_WRITE :
                                          PROSENJIT_CAP_READ;
    if (!process || !process->linux_fds)
        return PROSENJIT_SYSCALL_EBADF;
    if (length > PROSENJIT_SYSCALL_FD_IO_MAX)
        return PROSENJIT_SYSCALL_EINVAL;
    if (length != 0u &&
        address_space_validate_user_range(&process->address_space,
            user_buffer, length, write_operation ? 0 : 1) != 0)
        return PROSENJIT_SYSCALL_EFAULT;

    buffer = (uint8_t *)kmalloc(length ? length : 1u);
    if (!buffer)
        return PROSENJIT_SYSCALL_ENOMEM;
    if (pros_linux_fd_acquire_vfs(process->linux_fds, fd, required,
            &description, &native_rights, &descriptor_flags) != 0) {
        kfree(buffer);
        return PROSENJIT_SYSCALL_EBADF;
    }
    (void)native_rights;
    (void)descriptor_flags;

    int rc = PROS_VFS_OK;
    if (write_operation) {
        if (length != 0u &&
            copy_from_user(&process->address_space, buffer,
                           user_buffer, length) != 0) {
            usercopy_failed = 1u;
            rc = PROS_VFS_EIO;
        } else {
            rc = pros_linux_vfs_description_write(description, buffer,
                (uint32_t)length, &transferred);
        }
    } else if (length != 0u) {
        struct syscall_fd_copyout_context copyout = {
            .process = process,
            .user_destination = user_buffer,
            .failed = 0u
        };
        rc = pros_linux_vfs_description_read_commit(description, buffer,
            (uint32_t)length, &transferred,
            syscall_fd_copyout_commit, &copyout);
        if (copyout.failed)
            usercopy_failed = 1u;
    }
    int pin_rc = pros_linux_vfs_description_operation_end(description);
    if (rc == PROS_VFS_OK && pin_rc != PROS_VFS_OK)
        rc = PROS_VFS_EIO;
    if (rc == PROS_VFS_OK && transferred > length)
        rc = PROS_VFS_EIO;
    kfree(buffer);
    if (rc != PROS_VFS_OK)
        return usercopy_failed ? PROSENJIT_SYSCALL_EFAULT :
                                 PROSENJIT_SYSCALL_EIO;
    return transferred;
}

void syscall_dispatch(volatile uint64_t *registers, volatile uint64_t *cpu_frame) {
    if (!registers || !cpu_frame) return;

    if (syscall_validate_entry_stack(cpu_frame) != 0) {
        syscall_serial_write("ProsenjitOS: ERROR CPL3 syscall did not enter on the owning RSP0 stack/frame\n");
        registers[0] = PROSENJIT_SYSCALL_EPERM;
        return;
    }
    if (!syscall_entry_stack_verified) {
        syscall_entry_stack_verified = 1;
        syscall_serial_write("ProsenjitOS: CPL3 syscall per-thread RSP0 and five-word frame validation passed\n");
    }
    {
        static uint32_t syscall_entry_diag_count;
        if (syscall_entry_diag_count < 32u) {
            struct pros_thread *owner = thread_current();
            struct pros_process *owner_process = process_current();
            syscall_serial_write("ProsenjitOS: syscall entry diag cs=");
            syscall_serial_hex64(cpu_frame[1]);
            syscall_serial_write(" tid=");
            syscall_serial_hex64(owner ? owner->tid : 0u);
            syscall_serial_write(" thread=");
            syscall_serial_hex64((uint64_t)(uintptr_t)owner);
            syscall_serial_write(" owner_kind=");
            syscall_serial_hex64(owner ? owner->owner_kind : 0u);
            syscall_serial_write(" state=");
            syscall_serial_hex64(owner ? owner->state : 0u);
            syscall_serial_write(" user_rsp=");
            syscall_serial_hex64((cpu_frame[1] & 3u) ? cpu_frame[3] : 0u);
            syscall_serial_write(" user_ss=");
            syscall_serial_hex64((cpu_frame[1] & 3u) ? cpu_frame[4] : 0u);
            syscall_serial_write(" process_pid=");
            syscall_serial_hex64(owner_process ? owner_process->pid : 0u);
            syscall_serial_write(" rsp0=");
            syscall_serial_hex64(cpu_get_kernel_stack());
            syscall_serial_write(" thread_stack_top=");
            syscall_serial_hex64(owner && owner->kernel_stack_base
                ? (uint64_t)(uintptr_t)owner->kernel_stack_base + owner->kernel_stack_size
                : 0u);
            syscall_serial_write("\n");
            ++syscall_entry_diag_count;
        }
    }

    /*
     * A coordinated HANDLE wait resumes through this private syscall token.
     * The completion record was published only after every owner link drained;
     * reading it here avoids re-entering the wait and consuming an auto-reset
     * EVENT a second time.
     */
    if (registers[0] == PROSENJIT_SYSCALL_INTERNAL_WAIT_COMPLETE) {
        struct pros_thread *current = thread_current();
        uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
        uint32_t winner_index = PROS_WAIT_WINNER_NONE;
        if (!current || current->wait_api_object_count == 0u ||
            current->wait_api_object_count > PROS_WAIT_SET_MAX_OBJECTS ||
            current->wait_api_mode < 1u || current->wait_api_mode > 3u ||
            pros_wait_completion_read(
                &current->wait_completion, &outcome, &winner_index) != 1) {
            if (current) {
                current->wait_api_object_count = 0u;
                current->wait_api_mode = 0u;
            }
            registers[0] = PROSENJIT_WIN_WAIT_FAILED;
            return;
        }
        if (outcome == PROS_WAIT_OUTCOME_SIGNALED &&
            (((current->wait_api_mode == 1u ||
               current->wait_api_mode == 3u) &&
              winner_index == PROS_WAIT_WINNER_NONE) ||
             (current->wait_api_mode == 2u &&
              winner_index < current->wait_api_object_count)))
            registers[0] = PROSENJIT_WIN_WAIT_OBJECT_0 +
                (winner_index == PROS_WAIT_WINNER_NONE ? 0u : winner_index);
        else if (outcome == PROS_WAIT_OUTCOME_TIMED_OUT &&
                 winner_index == PROS_WAIT_WINNER_NONE)
            registers[0] = PROSENJIT_WIN_WAIT_TIMEOUT;
        else
            registers[0] = PROSENJIT_WIN_WAIT_FAILED;
        current->wait_api_object_count = 0u;
        current->wait_api_mode = 0u;
        return;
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
            struct pros_process *source = process_current();
            uint64_t source_handle = registers[5];
            uint64_t target_pid = registers[4];
            uint64_t requested_rights = registers[3];
            uint64_t mode = registers[2];
            struct pros_process *target = process_lookup(target_pid);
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
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }

            uint64_t new_handle = mode == 0
                ? process_transfer_handle_copy(source, target, source_handle, requested_rights)
                : process_transfer_handle_move(source, target, source_handle, requested_rights);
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

        case PROSENJIT_SYS_WIN_HANDLE_CLOSE: {
            struct pros_process *process = process_current();
            uint64_t handle = registers[5];
            if (!process || !process->windows_handles ||
                pros_win_handle_close(process->windows_handles, handle) != 0) {
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }
            registers[0] = PROSENJIT_SYSCALL_OK;
            return;
        }

        case PROSENJIT_SYS_IPC_SEND: {
            struct pros_process *process = process_current();
            uint64_t handle = registers[5];
            uint64_t buffer = registers[4];
            uint64_t length = registers[3];
            struct pros_thread *current = thread_current();
            uint64_t tid = current ? current->tid : 0;
            uint16_t object_type = PROS_OBJECT_NONE;
            struct pros_intent intent;
            uint64_t reason = PROS_REASON_NONE;

            int validation_stage = 0;
            if (!process) validation_stage = 1;
            else if (length > PROSENJIT_IPC_MESSAGE_MAX) validation_stage = 2;
            else if (address_space_validate_user_range(&process->address_space,
                                                        buffer, length ? length : 1, 0) != 0)
                validation_stage = 3;
            else if (process_handle_type(process, handle, &object_type) != 0)
                validation_stage = 4;
            else if (object_type != PROS_OBJECT_IPC) validation_stage = 5;
            else if (security_make_intent(&intent, PROS_INTENT_WRITE,
                                          PROS_OBJECT_IPC, handle,
                                          PROSENJIT_CAP_WRITE) != 0)
                validation_stage = 6;
            else if (security_authorize(process, &intent, tid, &reason) != PROS_DECISION_ALLOW)
                validation_stage = 7;
            if (validation_stage != 0) {
                syscall_serial_write("ProsenjitOS: IPC SEND rejected stage=");
                syscall_serial_hex64(validation_stage);
                syscall_serial_write(" handle=");
                syscall_serial_hex64(handle);
                syscall_serial_write(" buffer=");
                syscall_serial_hex64(buffer);
                syscall_serial_write(" length=");
                syscall_serial_hex64(length);
                syscall_serial_write(" type=");
                syscall_serial_hex64(object_type);
                syscall_serial_write(" reason=");
                syscall_serial_hex64(reason);
                syscall_serial_write("\n");
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }

            uint32_t slot = (uint32_t)(handle & 0xFFULL);
            uint16_t generation = (uint16_t)(handle >> 8);
            struct pros_handle_entry *entry = &process->handles.entries[slot];
            if (slot == 0 || slot >= PROSENJIT_HANDLE_MAX ||
                generation == 0 || !entry->object ||
                entry->generation != generation) {
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }

            uint8_t message[PROSENJIT_IPC_MESSAGE_MAX];
            if (length != 0 && copy_from_user(&process->address_space, message,
                                              buffer, length) != 0) {
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }
            int rc = ipc_channel_send((struct pros_ipc_channel *)entry->object,
                                      message, (uint32_t)length);
            registers[0] = (rc == PROSENJIT_IPC_OK) ? PROSENJIT_SYSCALL_OK :
                           (rc == PROSENJIT_IPC_EFULL ? PROSENJIT_SYSCALL_EPERM :
                            PROSENJIT_SYSCALL_EBADF);
            return;
        }

        case PROSENJIT_SYS_IPC_RECEIVE: {
            struct pros_process *process = process_current();
            uint64_t handle = registers[5];
            uint64_t buffer = registers[4];
            uint64_t capacity = registers[3];
            uint64_t length_out = registers[2];
            struct pros_thread *current = thread_current();
            uint64_t tid = current ? current->tid : 0;
            uint16_t object_type = PROS_OBJECT_NONE;
            struct pros_intent intent;
            uint64_t reason = PROS_REASON_NONE;

            if (!process || capacity > PROSENJIT_IPC_MESSAGE_MAX ||
                capacity == 0 ||
                address_space_validate_user_range(&process->address_space,
                                                  buffer, capacity, 1) != 0 ||
                address_space_validate_user_range(&process->address_space,
                                                  length_out, sizeof(uint32_t), 1) != 0 ||
                process_handle_type(process, handle, &object_type) != 0 ||
                object_type != PROS_OBJECT_IPC ||
                security_make_intent(&intent, PROS_INTENT_READ,
                                     PROS_OBJECT_IPC, handle,
                                     PROSENJIT_CAP_READ) != 0 ||
                security_authorize(process, &intent, tid, &reason) != PROS_DECISION_ALLOW) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }

            uint32_t slot = (uint32_t)(handle & 0xFFULL);
            uint16_t generation = (uint16_t)(handle >> 8);
            struct pros_handle_entry *entry = &process->handles.entries[slot];
            if (slot == 0 || slot >= PROSENJIT_HANDLE_MAX ||
                generation == 0 || !entry->object ||
                entry->generation != generation) {
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }

            uint8_t message[PROSENJIT_IPC_MESSAGE_MAX];
            uint32_t received = 0;
ipc_receive_retry: ;
            int rc = ipc_channel_receive((struct pros_ipc_channel *)entry->object,
                                          message, (uint32_t)capacity, &received);
            if (rc == PROSENJIT_IPC_EEMPTY) {
                /*
                 * Do not block if there is no runnable successor. Until the
                 * kernel has a dedicated idle thread, returning an error is
                 * safer than suspending the only runnable execution context.
                 */
                if (!current || !thread_has_runnable()) {
                    registers[0] = PROSENJIT_SYSCALL_EPERM;
                    return;
                }
                /*
                 * Publish the resume identity before registering the waiter.
                 * ipc_channel_wait() releases the channel lock before it
                 * returns; a sender on another CPU may wake us immediately.
                 * The wake path must therefore never observe a blocked
                 * receiver with blocked_syscall still unset.
                 */
                /*
                 * A thread may retain the frame from an earlier interrupt.
                 * Invalidate it before publishing this wait so an early sender
                 * cannot rewind RIP in a stale frame. The scheduler publishes
                 * the fresh syscall frame before retrying any pending wakeup.
                 */
                current->interrupt_frame = 0;
                current->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
                current->blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;
                int wait_rc = ipc_channel_wait((struct pros_ipc_channel *)entry->object,
                                               current);
                if (wait_rc == PROSENJIT_IPC_EALREADY) {
                    current->blocked_syscall = 0;
                    /*
                     * A sender published a message after the empty receive
                     * but before waiter registration. Retry receive instead
                     * of returning an error and leaving the queued message
                     * stranded for this syscall.
                     */
                    goto ipc_receive_retry;
                }
                if (wait_rc != PROSENJIT_IPC_OK) {
                    current->blocked_syscall = 0;
                    registers[0] = PROSENJIT_SYSCALL_EPERM;
                    return;
                }
                registers[0] = PROSENJIT_SYSCALL_INTERNAL_BLOCK;
                return;
            }
            if (rc != PROSENJIT_IPC_OK) {
                registers[0] = (rc == PROSENJIT_IPC_EMSGSIZE)
                               ? PROSENJIT_SYSCALL_EPERM
                               : PROSENJIT_SYSCALL_EBADF;
                return;
            }
            if (received != 0 && copy_to_user(&process->address_space,
                                               buffer, message, received) != 0) {
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }
            if (copy_to_user(&process->address_space, length_out,
                             &received, sizeof(received)) != 0) {
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }
            registers[0] = received;
            return;
        }

        case PROSENJIT_SYS_HANDLE_WAIT_MANY: {
            struct pros_process *process = process_current();
            struct pros_thread *current = thread_current();
            uint64_t user_handles = registers[5];
            uint64_t count_value = registers[4];
            uint64_t wait_all_value = registers[3];
            uint64_t timeout_value = registers[2];
            uint64_t guest_handles[PROS_WAIT_SET_MAX_OBJECTS];
            struct pros_object *objects[PROS_WAIT_SET_MAX_OBJECTS];
            uint32_t count = (uint32_t)count_value;
            uint32_t wait_mode;
            uint32_t winner = PROS_WAIT_WINNER_NONE;
            uint64_t deadline = 0u;
            uint64_t generation_before_wait;
            int deadline_kind;
            int wait_rc;
            uint32_t acquired = 0u;
            static uint32_t cpl3_wait_many_trace_count;
            int trace_wait_many = (cpu_frame[1] & 3u) == 3u &&
                                  cpl3_wait_many_trace_count < 4u;
            if (trace_wait_many)
                ++cpl3_wait_many_trace_count;

            if (!process || !current || !process->windows_handles ||
                count_value == 0u ||
                count_value > PROS_WAIT_SET_MAX_OBJECTS ||
                wait_all_value > 1u || timeout_value > UINT32_MAX ||
                !user_handles ||
                copy_from_user(&process->address_space, guest_handles,
                    user_handles, (uint64_t)count * sizeof(guest_handles[0])) != 0) {
                registers[0] = PROSENJIT_WIN_WAIT_FAILED;
                return;
            }
            /*
             * Win32 WaitForMultipleObjects requires distinct HANDLE values.
             * Reject duplicates before acquiring references or publishing any
             * wait link, so an invalid array cannot consume an auto-reset event.
             */
            for (uint32_t i = 0u; i < count; ++i) {
                for (uint32_t j = i + 1u; j < count; ++j) {
                    if (guest_handles[i] == guest_handles[j]) {
                        registers[0] = PROSENJIT_WIN_WAIT_FAILED;
                        return;
                    }
                }
            }

            wait_mode = wait_all_value ? PROS_WAIT_SET_ALL : PROS_WAIT_SET_ANY;
            for (; acquired < count; ++acquired) {
                struct pros_object *object = 0;
                uint64_t native_rights = 0u;
                if (pros_win_handle_acquire(process->windows_handles,
                        guest_handles[acquired], PROS_WIN_ACCESS_SYNCHRONIZE,
                        PROS_OBJECT_NONE, &object, &native_rights) != 0 ||
                    !object || (native_rights & PROSENJIT_CAP_READ) == 0u) {
                    if (object)
                        (void)object_release(object);
                    break;
                }
                objects[acquired] = object;
            }
            if (acquired != count) {
                while (acquired != 0u) {
                    --acquired;
                    (void)object_release(objects[acquired]);
                }
                registers[0] = PROSENJIT_WIN_WAIT_FAILED;
                return;
            }

            deadline_kind = timer_win32_timeout_deadline(
                (uint32_t)timeout_value, &deadline);
            if (deadline_kind < 0) {
                for (uint32_t i = 0u; i < count; ++i)
                    (void)object_release(objects[i]);
                registers[0] = PROSENJIT_WIN_WAIT_FAILED;
                return;
            }

            generation_before_wait = current->wait_generation;
            if (trace_wait_many) {
                syscall_serial_write("ProsenjitOS: CPL3 HANDLE_WAIT_MANY entered count=");
                syscall_serial_hex64(count);
                syscall_serial_write(" mode=");
                syscall_serial_hex64(wait_mode);
                syscall_serial_write(" handles=");
                syscall_serial_hex64(guest_handles[0]);
                syscall_serial_write(",");
                syscall_serial_hex64(guest_handles[1]);
                syscall_serial_write("\\n");
            }
            current->wait_api_object_count = count;
            current->wait_api_mode = wait_mode == PROS_WAIT_SET_ALL ? 3u : 2u;
            current->interrupt_frame = 0;
            current->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
            current->blocked_syscall =
                PROSENJIT_SYSCALL_INTERNAL_WAIT_COMPLETE;
            if (deadline_kind == 1)
                wait_rc = object_waitable_wait_many(objects, count, wait_mode,
                    0u, 0u, &winner);
            else
                wait_rc = object_waitable_wait_many(objects, count, wait_mode,
                    1u, deadline, &winner);

            if (trace_wait_many) {
                syscall_serial_write("ProsenjitOS: CPL3 HANDLE_WAIT_MANY registration rc=");
                syscall_serial_hex64((uint64_t)(int64_t)wait_rc);
                syscall_serial_write(" state=");
                syscall_serial_hex64(current->state);
                syscall_serial_write(" links=");
                syscall_serial_hex64(current->wait_registration.link_count);
                syscall_serial_write(" deadline_active=");
                syscall_serial_hex64(current->wait_deadline_active);
                syscall_serial_write("\\n");
            }
            int release_failed = 0;
            for (uint32_t i = 0u; i < count; ++i)
                if (object_release(objects[i]) != 0)
                    release_failed = 1;
            if (wait_rc == 0) {
                /* Every published object/deadline link retained its own owner. */
                registers[0] = PROSENJIT_SYSCALL_INTERNAL_BLOCK;
                return;
            }
            current->blocked_syscall = 0u;
            current->wait_api_object_count = 0u;
            current->wait_api_mode = 0u;
            if (wait_rc < 0 || release_failed) {
                registers[0] = PROSENJIT_WIN_WAIT_FAILED;
                return;
            }
            if (current->wait_generation != generation_before_wait) {
                uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
                uint32_t completed_winner = PROS_WAIT_WINNER_NONE;
                if (pros_wait_completion_read(&current->wait_completion,
                        &outcome, &completed_winner) != 1) {
                    registers[0] = PROSENJIT_WIN_WAIT_FAILED;
                    return;
                }
                if (outcome == PROS_WAIT_OUTCOME_TIMED_OUT)
                    registers[0] = PROSENJIT_WIN_WAIT_TIMEOUT;
                else if (outcome == PROS_WAIT_OUTCOME_SIGNALED &&
                         (wait_mode == PROS_WAIT_SET_ALL ||
                          completed_winner < count))
                    registers[0] = PROSENJIT_WIN_WAIT_OBJECT_0 +
                        (wait_mode == PROS_WAIT_SET_ANY ? completed_winner : 0u);
                else
                    registers[0] = PROSENJIT_WIN_WAIT_FAILED;
                if (trace_wait_many) {
                    syscall_serial_write("ProsenjitOS: CPL3 HANDLE_WAIT_MANY completion outcome=");
                    syscall_serial_hex64(outcome);
                    syscall_serial_write(" winner=");
                    syscall_serial_hex64(completed_winner);
                    syscall_serial_write(" result=");
                    syscall_serial_hex64(registers[0]);
                    syscall_serial_write("\\n");
                }
                return;
            }
            if (wait_mode == PROS_WAIT_SET_ALL || winner < count)
                registers[0] = PROSENJIT_WIN_WAIT_OBJECT_0 +
                    (wait_mode == PROS_WAIT_SET_ANY ? winner : 0u);
            else
                registers[0] = PROSENJIT_WIN_WAIT_FAILED;
            if (trace_wait_many) {
                syscall_serial_write("ProsenjitOS: CPL3 HANDLE_WAIT_MANY immediate winner=");
                syscall_serial_hex64(winner);
                syscall_serial_write(" result=");
                syscall_serial_hex64(registers[0]);
                syscall_serial_write("\\n");
            }
            return;
        }

        case PROSENJIT_SYS_HANDLE_WAIT: {
            static uint32_t cpl3_wait_trace_count;
            struct pros_process *process = process_current();
            struct pros_thread *current = thread_current();
            uint64_t guest_handle = registers[5];
            uint64_t timeout_value = registers[4];
            uint64_t deadline = 0u;
            struct pros_object *object = 0;
            uint64_t native_rights = 0u;
            int trace_wait = (cpu_frame[1] & 3u) == 3u &&
                             cpl3_wait_trace_count < 4u;
            if (trace_wait) {
                ++cpl3_wait_trace_count;
                syscall_serial_write("ProsenjitOS: CPL3 HANDLE_WAIT entered handle=");
                syscall_serial_hex64(guest_handle);
                syscall_serial_write(" timeout_ms=");
                syscall_serial_hex64(timeout_value);
                syscall_serial_write(" tid=");
                syscall_serial_hex64(current ? current->tid : 0u);
                syscall_serial_write("\\n");
            }
            if (!process || !current || !process->windows_handles ||
                timeout_value > UINT32_MAX ||
                pros_win_handle_acquire(process->windows_handles, guest_handle,
                    PROS_WIN_ACCESS_SYNCHRONIZE, PROS_OBJECT_NONE,
                    &object, &native_rights) != 0 ||
                (native_rights & PROSENJIT_CAP_READ) == 0u) {
                if (object)
                    (void)object_release(object);
                registers[0] = PROSENJIT_WIN_WAIT_FAILED;
                return;
            }

            uint64_t generation_before_wait = current->wait_generation;
            struct pros_object *wait_objects[1] = { object };
            uint32_t winner = PROS_WAIT_WINNER_NONE;
            int wait_rc;
            int deadline_kind = timer_win32_timeout_deadline(
                (uint32_t)timeout_value, &deadline);
            if (deadline_kind < 0) {
                (void)object_release(object);
                registers[0] = PROSENJIT_WIN_WAIT_FAILED;
                return;
            }
            if (trace_wait) {
                syscall_serial_write("ProsenjitOS: CPL3 HANDLE_WAIT deadline_kind=");
                syscall_serial_hex64((uint64_t)(int64_t)deadline_kind);
                syscall_serial_write(" now_ticks=");
                syscall_serial_hex64(timer_ticks());
                syscall_serial_write(" deadline_ticks=");
                syscall_serial_hex64(deadline);
                syscall_serial_write("\\n");
            }

            current->wait_api_object_count = 1u;
            current->wait_api_mode = 2u;
            /*
             * Publish the private continuation token before the owner links.
             * A signal/timeout may win during ARMING; the coordinator then
             * completes synchronously and this token is cleared below.
             */
            current->interrupt_frame = 0;
            current->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
            current->blocked_syscall =
                PROSENJIT_SYSCALL_INTERNAL_WAIT_COMPLETE;
            wait_rc = object_waitable_wait_many(wait_objects, 1u,
                PROS_WAIT_SET_ANY, deadline_kind == 0 ? 1u : 0u,
                deadline, &winner);

            int release_rc = object_release(object);
            if (trace_wait) {
                syscall_serial_write("ProsenjitOS: CPL3 HANDLE_WAIT registration rc=");
                syscall_serial_hex64((uint64_t)(int64_t)wait_rc);
                syscall_serial_write(" thread_state=");
                syscall_serial_hex64(current->state);
                syscall_serial_write(" deadline_active=");
                syscall_serial_hex64(current->wait_deadline_active);
                syscall_serial_write(" deadline_next=");
                syscall_serial_hex64(object_wait_deadline_debug_next());
                syscall_serial_write(" link_count=");
                syscall_serial_hex64(current->wait_registration.link_count);
                syscall_serial_write(" worker_pending=");
                syscall_serial_hex64(thread_wait_worker_debug_pending());
                syscall_serial_write("\\n");
            }
            if (wait_rc == 0) {
                /* The object/deadline registration now owns its own references. */
                registers[0] = PROSENJIT_SYSCALL_INTERNAL_BLOCK;
                return;
            }
            current->blocked_syscall = 0u;
            current->wait_api_object_count = 0u;
            current->wait_api_mode = 0u;
            if (release_rc != 0 || wait_rc < 0) {
                registers[0] = PROSENJIT_WIN_WAIT_FAILED;
                return;
            }
            if (current->wait_generation != generation_before_wait) {
                uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
                uint32_t completed_winner = PROS_WAIT_WINNER_NONE;
                if (pros_wait_completion_read(
                        &current->wait_completion, &outcome,
                        &completed_winner) != 1) {
                    registers[0] = PROSENJIT_WIN_WAIT_FAILED;
                    return;
                }
                registers[0] =
                    outcome == PROS_WAIT_OUTCOME_SIGNALED &&
                    completed_winner == 0u
                        ? PROSENJIT_WIN_WAIT_OBJECT_0
                    : outcome == PROS_WAIT_OUTCOME_TIMED_OUT &&
                      completed_winner == PROS_WAIT_WINNER_NONE
                        ? PROSENJIT_WIN_WAIT_TIMEOUT
                        : PROSENJIT_WIN_WAIT_FAILED;
                if (trace_wait) {
                    syscall_serial_write("ProsenjitOS: CPL3 HANDLE_WAIT completion outcome=");
                    syscall_serial_hex64(outcome);
                    syscall_serial_write(" winner=");
                    syscall_serial_hex64(completed_winner);
                    syscall_serial_write(" result=");
                    syscall_serial_hex64(registers[0]);
                    syscall_serial_write("\\n");
                }
                return;
            }
            registers[0] = winner == 0u
                ? PROSENJIT_WIN_WAIT_OBJECT_0 : PROSENJIT_WIN_WAIT_FAILED;
            if (trace_wait) {
                syscall_serial_write("ProsenjitOS: CPL3 HANDLE_WAIT immediate winner=");
                syscall_serial_hex64(winner);
                syscall_serial_write(" result=");
                syscall_serial_hex64(registers[0]);
                syscall_serial_write("\\n");
            }
            return;
        }

        case PROSENJIT_SYS_FD_OPEN: {
            struct pros_process *process = process_current();
            char path[PROS_VFS_PATH_MAX];
            uint64_t user_path = registers[5];
            uint64_t user_flags = registers[4];
            uint32_t vfs_flags = 0u;
            uint32_t descriptor_flags = 0u;
            if (!process || !process->linux_fds || !process->root_mount ||
                (user_flags & ~((uint64_t)PROSENJIT_FD_OPEN_FLAGS_ALL)) != 0u ||
                (user_flags & (PROSENJIT_FD_OPEN_READ |
                               PROSENJIT_FD_OPEN_WRITE)) == 0u ||
                ((user_flags & PROSENJIT_FD_OPEN_CREATE) != 0u &&
                 (user_flags & PROSENJIT_FD_OPEN_WRITE) == 0u) ||
                ((user_flags & PROSENJIT_FD_OPEN_APPEND) != 0u &&
                 (user_flags & PROSENJIT_FD_OPEN_WRITE) == 0u)) {
                registers[0] = PROSENJIT_SYSCALL_EINVAL;
                return;
            }
            if ((user_flags & PROSENJIT_FD_OPEN_READ) != 0u)
                vfs_flags |= PROS_VFS_O_READ;
            if ((user_flags & PROSENJIT_FD_OPEN_WRITE) != 0u)
                vfs_flags |= PROS_VFS_O_WRITE;
            if ((user_flags & PROSENJIT_FD_OPEN_CREATE) != 0u)
                vfs_flags |= PROS_VFS_O_CREATE;
            if ((user_flags & PROSENJIT_FD_OPEN_APPEND) != 0u)
                vfs_flags |= PROS_VFS_O_APPEND;
            if ((user_flags & PROSENJIT_FD_OPEN_CLOEXEC) != 0u)
                descriptor_flags |= PROS_LINUX_FD_CLOEXEC;

            uint32_t path_length = 0u;
            for (; path_length < PROS_VFS_PATH_MAX; ++path_length) {
                if (user_path > UINT64_MAX - path_length ||
                    copy_from_user(&process->address_space,
                        &path[path_length], user_path + path_length, 1u) != 0) {
                    registers[0] = PROSENJIT_SYSCALL_EFAULT;
                    return;
                }
                if (path[path_length] == '\0')
                    break;
            }
            if (path_length == 0u || path_length >= PROS_VFS_PATH_MAX) {
                registers[0] = PROSENJIT_SYSCALL_EINVAL;
                return;
            }
            int32_t fd = pros_linux_fd_open(process->linux_fds,
                process->root_mount, path, vfs_flags, descriptor_flags, 0);
            registers[0] = fd < 0 ? PROSENJIT_SYSCALL_EIO :
                                    (uint64_t)(uint32_t)fd;
            return;
        }

        case PROSENJIT_SYS_FD_CLOSE: {
            struct pros_process *process = process_current();
            int32_t fd;
            if (!process || !process->linux_fds ||
                syscall_fd_number(registers[5], &fd) != 0 ||
                pros_linux_fd_close(process->linux_fds, fd) != 0) {
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }
            registers[0] = PROSENJIT_SYSCALL_OK;
            return;
        }

        case PROSENJIT_SYS_FD_DUP: {
            struct pros_process *process = process_current();
            int32_t old_fd;
            if (!process || !process->linux_fds ||
                syscall_fd_number(registers[5], &old_fd) != 0) {
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }
            int32_t fd = pros_linux_fd_dup(process->linux_fds, old_fd, 0);
            registers[0] = fd < 0 ? PROSENJIT_SYSCALL_EBADF :
                                    (uint64_t)(uint32_t)fd;
            return;
        }

        case PROSENJIT_SYS_FD_DUP2: {
            struct pros_process *process = process_current();
            int32_t old_fd, new_fd;
            if (!process || !process->linux_fds ||
                syscall_fd_number(registers[5], &old_fd) != 0 ||
                syscall_fd_number(registers[4], &new_fd) != 0) {
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }
            int32_t fd = pros_linux_fd_dup2(process->linux_fds,
                old_fd, new_fd);
            registers[0] = fd < 0 ? PROSENJIT_SYSCALL_EBADF :
                                    (uint64_t)(uint32_t)fd;
            return;
        }

        case PROSENJIT_SYS_FD_READ:
        case PROSENJIT_SYS_FD_WRITE: {
            struct pros_process *process = process_current();
            int32_t fd;
            if (syscall_fd_number(registers[5], &fd) != 0) {
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }
            registers[0] = syscall_fd_read_write(process,
                fd, registers[4], registers[3],
                registers[0] == PROSENJIT_SYS_FD_WRITE);
            return;
        }

        case PROSENJIT_SYS_FD_SEEK: {
            struct pros_process *process = process_current();
            struct pros_linux_vfs_description *description = 0;
            uint64_t native_rights = 0u;
            uint32_t descriptor_flags = 0u;
            int32_t fd;
            if (!process || !process->linux_fds ||
                syscall_fd_number(registers[5], &fd) != 0 ||
                pros_linux_fd_acquire_vfs(process->linux_fds,
                    fd, 0u, &description,
                    &native_rights, &descriptor_flags) != 0) {
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }
            int rc = pros_linux_vfs_description_seek(description, registers[4]);
            int pin_rc = pros_linux_vfs_description_operation_end(description);
            registers[0] = (rc == PROS_VFS_OK && pin_rc == PROS_VFS_OK) ?
                PROSENJIT_SYSCALL_OK : PROSENJIT_SYSCALL_EIO;
            return;
        }

        case PROSENJIT_SYS_PROCESS_EXIT: {
            struct pros_process *process = process_current();
            struct pros_thread *current = thread_current();
            if ((cpu_frame[1] & 3ULL) != 3ULL ||
                !process || !current || current->process != process ||
                current->state != PROS_THREAD_RUNNING) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }

            /*
             * Once process_exit publishes ZOMBIE, the current thread has
             * already been terminated. A provider-close failure leaves
             * cleanup retryable for the parent; it must not return to the
             * terminated guest thread as an ordinary syscall error.
             */
            int exit_rc = process_exit(process, (int32_t)registers[5]);
            if (exit_rc != 0 &&
                process_state(process) != PROS_PROCESS_ZOMBIE) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            registers[0] = PROSENJIT_SYSCALL_INTERNAL_BLOCK;
            return;
        }

        case PROSENJIT_SYS_USER_TEST_COMPLETE: {
            syscall_serial_write("ProsenjitOS: USER_TEST_COMPLETE entered\\n");
            struct pros_process *process = process_current();
            if ((cpu_frame[1] & 3ULL) != 3ULL) {
                syscall_serial_write("ProsenjitOS: ERROR USER_TEST_COMPLETE rejected non-CPL3 caller\\n");
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }

            if (!process ||
                address_space_validate_user_range(&process->address_space,
                                                  PROSENJIT_USER_TEST_VA, 1, 0) != 0) {
                syscall_serial_write("ProsenjitOS: ERROR USER_TEST_COMPLETE process/user mapping invalid process=");
                syscall_serial_hex64((uint64_t)(uintptr_t)process);
                syscall_serial_write(" current_thread=");
                syscall_serial_hex64((uint64_t)(uintptr_t)thread_current());
                syscall_serial_write(" thread_process=");
                syscall_serial_hex64((uint64_t)(uintptr_t)(thread_current() ? thread_current()->process : 0));
                syscall_serial_write("\\n");
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }

            if (((volatile uint8_t *)(uintptr_t)PROSENJIT_USER_TEST_VA)[0] != 0x5A) {
                syscall_serial_write("ProsenjitOS: ERROR USER_TEST_COMPLETE marker mismatch value=");
                syscall_serial_hex64(((volatile uint8_t *)(uintptr_t)PROSENJIT_USER_TEST_VA)[0]);
                syscall_serial_write(" process=");
                syscall_serial_hex64((uint64_t)(uintptr_t)process);
                syscall_serial_write("\\n");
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
            syscall_serial_write("ProsenjitOS: USER_TEST_COMPLETE accepted; internal exit sentinel set\\n");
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
    int32_t checked_fd = -1;

    if (syscall_fd_number(0u, &checked_fd) != 0 || checked_fd != 0 ||
        syscall_fd_number(PROS_LINUX_FD_MAX, &checked_fd) == 0 ||
        syscall_fd_number(UINT64_MAX, &checked_fd) == 0)
        return -5;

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
        for (uint64_t number = PROSENJIT_SYS_FD_CLOSE;
             number <= PROSENJIT_SYS_FD_OPEN; ++number) {
            regs[0] = number;
            syscall_dispatch(regs, frame);
            if (regs[0] != PROSENJIT_SYSCALL_EPERM) {
                process->syscall_policy = saved_policy;
                return -6;
            }
        }
        regs[0] = PROSENJIT_SYS_HANDLE_WAIT;
        syscall_dispatch(regs, frame);
        if (regs[0] != PROSENJIT_SYSCALL_EPERM) {
            process->syscall_policy = saved_policy;
            return -8;
        }
        regs[0] = PROSENJIT_SYS_HANDLE_WAIT_MANY;
        syscall_dispatch(regs, frame);
        if (regs[0] != PROSENJIT_SYSCALL_EPERM) {
            process->syscall_policy = saved_policy;
            return -9;
        }

        process->syscall_policy = saved_policy;

        /*
         * A synthetic CPL0 caller must never terminate a process through the
         * guest PROCESS_EXIT syscall. This intentionally tests only the
         * privilege gate; the CPL3 retry path requires a real scheduled guest
         * continuation and is covered by a separate integration gate.
         */
        process->syscall_policy = saved_policy |
            (1ULL << (PROSENJIT_SYS_PROCESS_EXIT - 1u));
        regs[0] = PROSENJIT_SYS_PROCESS_EXIT;
        regs[5] = 73u;
        frame[1] = 0u;
        syscall_dispatch(regs, frame);
        process->syscall_policy = saved_policy;
        if (regs[0] != PROSENJIT_SYSCALL_EPERM ||
            process_state(process) == PROS_PROCESS_ZOMBIE)
            return -7;

        regs[0] = 0xFFFFFFFFULL;
        syscall_dispatch(regs, frame);
        if (regs[0] != PROSENJIT_SYSCALL_ENOSYS)
            return -4;
    }

    syscall_dispatch(0, frame);
    syscall_dispatch(regs, 0);
    return 0;
}
