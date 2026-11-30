#include "syscall.h"
#include "address_space.h"
#include "paging.h"
#include "prosenjit.h"
#include "process.h"
#include "thread.h"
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

static int syscall_iret_debug_emitted;

/* One-shot diagnostics at the final assembly-to-IRET boundary for the real
 * CPL3 IPC wake test. This verifies the exact frame consumed by IRETQ, not
 * merely the frame observed by the sender before the scheduler handoff. */
void syscall_debug_iret_frame(const struct pros_interrupt_frame *frame) {
    if (!frame || frame->cs != 0x1Bu || syscall_iret_debug_emitted)
        return;
    syscall_iret_debug_emitted = 1;
    struct pros_thread *selected = thread_current();
    syscall_serial_write("ProsenjitOS: selected IRET thread: ptr=");
    syscall_serial_hex64((uint64_t)(uintptr_t)selected);
    syscall_serial_write(" TID=");
    syscall_serial_hex64(selected ? selected->tid : 0u);
    syscall_serial_write(" STATE=");
    syscall_serial_hex64(selected ? selected->state : 0u);
    syscall_serial_write(" ENTRY=");
    syscall_serial_hex64(selected ? selected->entry : 0u);
    syscall_serial_write(" FRAME=");
    syscall_serial_hex64(selected ? (uint64_t)(uintptr_t)selected->interrupt_frame : 0u);
    syscall_serial_write(" KIND=");
    syscall_serial_hex64(selected ? selected->interrupt_frame_kind : 0u);
    syscall_serial_write("\n");
    syscall_serial_write("ProsenjitOS: CPL3 receiver IRET frame: RIP=");
    syscall_serial_hex64(frame->rip);
    syscall_serial_write(" CS=");
    syscall_serial_hex64(frame->cs);
    syscall_serial_write(" RFLAGS=");
    syscall_serial_hex64(frame->rflags);
    syscall_serial_write(" RSP=");
    syscall_serial_hex64(frame->user_rsp);
    syscall_serial_write(" SS=");
    syscall_serial_hex64(frame->user_ss);
    syscall_serial_write(" RAX=");
    syscall_serial_hex64(frame->rax);
    syscall_serial_write("\n");
}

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


typedef int (*syscall_ipc_receive_fn)(void *context, void *data,
                                      uint32_t capacity, uint32_t *length_out);
typedef int (*syscall_ipc_wait_fn)(void *context, struct pros_thread *thread);

static int syscall_ipc_receive_from_channel(void *context, void *data,
                                            uint32_t capacity,
                                            uint32_t *length_out) {
    return ipc_channel_receive((struct pros_ipc_channel *)context, data,
                               capacity, length_out);
}

static int syscall_ipc_wait_on_channel(void *context, struct pros_thread *thread) {
    return ipc_channel_wait((struct pros_ipc_channel *)context, thread);
}

/*
 * Shared by SYS_IPC_RECEIVE and its deterministic dispatcher-path regression.
 * The blocked syscall identity and stale-frame invalidation must be published
 * before waiter registration. EALREADY means a sender won the empty->wait gap:
 * clear the provisional identity and retry receive without returning to user.
 *
 * Return the IPC receive/wait status. blocked=1 means the syscall must return
 * INTERNAL_BLOCK; wait_failed distinguishes a failed waiter registration from
 * an empty channel with no runnable successor.
 */
static int syscall_ipc_receive_retry(void *context,
                                     syscall_ipc_receive_fn receive,
                                     syscall_ipc_wait_fn wait,
                                     struct pros_thread *thread,
                                     int may_block,
                                     void *message,
                                     uint32_t capacity,
                                     uint32_t *received,
                                     int *blocked,
                                     int *wait_failed) {
    if (!receive || !wait || !message || !received || !blocked || !wait_failed)
        return PROSENJIT_IPC_EINVAL;

    *blocked = 0;
    *wait_failed = 0;
    for (;;) {
        int rc = receive(context, message, capacity, received);
        if (rc != PROSENJIT_IPC_EEMPTY)
            return rc;
        if (!thread || !may_block)
            return PROSENJIT_IPC_EEMPTY;

        thread->interrupt_frame = 0;
        thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
        thread->blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;

        int wait_rc = wait(context, thread);
        if (wait_rc == PROSENJIT_IPC_EALREADY) {
            thread->blocked_syscall = 0;
            continue;
        }
        if (wait_rc != PROSENJIT_IPC_OK) {
            thread->blocked_syscall = 0;
            *wait_failed = 1;
            return wait_rc;
        }

        *blocked = 1;
        return PROSENJIT_IPC_OK;
    }
}

struct syscall_ipc_retry_test_context {
    uint32_t receive_calls;
    uint32_t wait_calls;
    uint8_t payload[4];
};

static int syscall_ipc_retry_test_receive(void *opaque, void *data,
                                          uint32_t capacity,
                                          uint32_t *length_out) {
    struct syscall_ipc_retry_test_context *test = opaque;
    if (!test || !data || !length_out || capacity < sizeof(test->payload))
        return PROSENJIT_IPC_EINVAL;
    ++test->receive_calls;
    if (test->receive_calls == 1u)
        return PROSENJIT_IPC_EEMPTY;
    for (uint32_t i = 0; i < sizeof(test->payload); ++i)
        ((uint8_t *)data)[i] = test->payload[i];
    *length_out = sizeof(test->payload);
    return PROSENJIT_IPC_OK;
}

static int syscall_ipc_retry_test_wait(void *opaque, struct pros_thread *thread) {
    struct syscall_ipc_retry_test_context *test = opaque;
    if (!test || !thread || test->wait_calls != 0u ||
        thread->blocked_syscall != PROSENJIT_SYS_IPC_RECEIVE ||
        thread->interrupt_frame != 0 ||
        thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE)
        return PROSENJIT_IPC_EINVAL;
    ++test->wait_calls;
    return PROSENJIT_IPC_EALREADY;
}

static int syscall_ipc_receive_retry_selftest(void) {
    struct syscall_ipc_retry_test_context test = {
        .receive_calls = 0u,
        .wait_calls = 0u,
        .payload = { 'R', 'E', 'T', 'Y' },
    };
    struct pros_thread thread = {0};
    struct pros_interrupt_frame stale_frame = {0};
    uint8_t message[sizeof(test.payload)] = {0};
    uint32_t received = 0u;
    int blocked = 0;
    int wait_failed = 0;

    thread.interrupt_frame = &stale_frame;
    thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    int rc = syscall_ipc_receive_retry(
        &test, syscall_ipc_retry_test_receive, syscall_ipc_retry_test_wait,
        &thread, 1, message, sizeof(message), &received, &blocked, &wait_failed);

    if (rc != PROSENJIT_IPC_OK || blocked || wait_failed ||
        test.receive_calls != 2u || test.wait_calls != 1u ||
        thread.blocked_syscall != 0u || thread.interrupt_frame != 0 ||
        thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE ||
        received != sizeof(test.payload))
        return -1;
    for (uint32_t i = 0; i < sizeof(test.payload); ++i)
        if (message[i] != test.payload[i])
            return -2;
    return 0;
}

static void syscall_dispatch_inner(volatile uint64_t *registers, volatile uint64_t *cpu_frame) {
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
            int blocked = 0;
            int wait_failed = 0;
            int rc = syscall_ipc_receive_retry(
                entry->object, syscall_ipc_receive_from_channel,
                syscall_ipc_wait_on_channel, current,
                current && thread_has_runnable(), message,
                (uint32_t)capacity, &received, &blocked, &wait_failed);
            if (blocked) {
                registers[0] = PROSENJIT_SYSCALL_INTERNAL_BLOCK;
                return;
            }
            if (wait_failed || rc == PROSENJIT_IPC_EEMPTY) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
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


/*
 * A security quarantine blocks the current thread inside the syscall
 * authorization path. Force the assembly return path through the scheduler
 * before IRET can return that still-interrupted CPL3 context to user mode.
 */
static int syscall_quarantine_requires_schedule(
    const struct pros_thread *thread) {
    return thread && thread->process && thread->process->quarantined &&
           thread->state == PROS_THREAD_BLOCKED;
}

void syscall_dispatch(volatile uint64_t *registers, volatile uint64_t *cpu_frame) {
    if (!registers || !cpu_frame)
        return;

    syscall_dispatch_inner(registers, cpu_frame);

    struct pros_thread *current = thread_current();
    if (syscall_validate_entry_stack(cpu_frame) == 0 &&
        (cpu_frame[1] & 3ULL) == 3ULL &&
        syscall_quarantine_requires_schedule(current))
        registers[0] = PROSENJIT_SYSCALL_INTERNAL_BLOCK;
}


int syscall_selftest(struct pros_process *process) {
    if (syscall_ipc_receive_retry_selftest() != 0)
        return -8;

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

    /* The quarantine return contract must force a scheduler handoff. */
    {
        struct pros_process quarantined_process = {0};
        struct pros_thread quarantined_thread = {0};
        quarantined_process.quarantined = 1u;
        quarantined_thread.process = &quarantined_process;
        quarantined_thread.state = PROS_THREAD_BLOCKED;
        if (!syscall_quarantine_requires_schedule(&quarantined_thread))
            return -5;
        quarantined_process.quarantined = 0u;
        if (syscall_quarantine_requires_schedule(&quarantined_thread))
            return -6;
        quarantined_process.quarantined = 1u;
        quarantined_thread.state = PROS_THREAD_RUNNING;
        if (syscall_quarantine_requires_schedule(&quarantined_thread))
            return -7;
    }
    return 0;
}
