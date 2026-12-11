#include "syscall.h"
#include "address_space.h"
#include "paging.h"
#include "prosenjit.h"
#include "process.h"
#include "thread.h"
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

static void syscall_event_object_finalizer(
    struct pros_object *object, void *context)
{
    (void)object;
    if (context)
        kfree(context);
}

static uint64_t syscall_event_create(
    struct pros_process *process, uint64_t manual_reset_raw,
    uint64_t initially_signaled_raw, uint64_t access_raw,
    uint64_t inheritable_raw, uint64_t reserved_raw)
{
    if (!process || !process->windows_handles ||
        manual_reset_raw > 1u || initially_signaled_raw > 1u ||
        access_raw == 0u ||
        (access_raw & ~(uint64_t)(PROS_WIN_ACCESS_SYNCHRONIZE |
                                 PROS_WIN_ACCESS_EVENT_MODIFY_STATE)) != 0u ||
        inheritable_raw > 1u || reserved_raw != 0u)
        return PROSENJIT_SYSCALL_EINVAL;

    struct pros_event_object *event =
        (struct pros_event_object *)kmalloc(sizeof(*event));
    if (!event)
        return PROSENJIT_SYSCALL_ENOMEM;
    if (object_event_init(event, (int)manual_reset_raw,
                          (int)initially_signaled_raw) != 0) {
        kfree(event);
        return PROSENJIT_SYSCALL_EINVAL;
    }
    if (object_set_finalizer(&event->object,
            syscall_event_object_finalizer, event) != 0) {
        (void)object_release_owner(&event->object);
        kfree(event);
        return PROSENJIT_SYSCALL_EIO;
    }

    uint64_t native_rights = 0u;
    if (access_raw & PROS_WIN_ACCESS_SYNCHRONIZE)
        native_rights |= PROSENJIT_CAP_READ;
    if (access_raw & PROS_WIN_ACCESS_EVENT_MODIFY_STATE)
        native_rights |= PROSENJIT_CAP_WRITE;
    uint64_t handle = pros_win_handle_install(process->windows_handles,
        &event->object, (uint32_t)access_raw, native_rights,
        (uint8_t)inheritable_raw);
    if (handle == PROS_WIN_HANDLE_INVALID) {
        (void)object_release_owner(&event->object);
        return PROSENJIT_SYSCALL_ENOMEM;
    }
    /*
     * The installed HANDLE now owns a second reference. Drop the creator's
     * reference with object_release(); owner-release is reserved for the
     * final sole reference and must not be used here.
     */
    if (object_release(&event->object) != 0) {
        (void)pros_win_handle_close(process->windows_handles, handle);
        (void)object_release_owner(&event->object);
        return PROSENJIT_SYSCALL_EIO;
    }
    return handle;
}

static uint64_t syscall_event_modify(
    struct pros_process *process, uint64_t handle, int set_event)
{
    struct pros_object *object = 0;
    uint64_t native_rights = 0u;
    if (!process || !process->windows_handles ||
        pros_win_handle_acquire(process->windows_handles, handle,
            PROS_WIN_ACCESS_EVENT_MODIFY_STATE, PROS_OBJECT_EVENT,
            &object, &native_rights) != 0)
        return PROSENJIT_SYSCALL_EBADF;
    (void)native_rights;
    int rc = set_event
        ? object_event_set((struct pros_event_object *)object)
        : object_event_reset((struct pros_event_object *)object);
    int release_rc = object_release(object);
    if (release_rc != 0)
        return PROSENJIT_SYSCALL_EIO;
    return rc == 0 ? PROSENJIT_SYSCALL_OK : PROSENJIT_SYSCALL_EPERM;
}

/*
 * Guest wait syscall: EVENT HANDLEs support coordinated blocking waits.
 * PROCESS/THREAD HANDLEs support terminal-state observation, including mixed
 * sets when already satisfied; unsignaled PROCESS/THREAD owners are not yet
 * linked into the blocking coordinator and therefore fail closed.
 *
 * ABI registers: rdi=user HANDLE array, rsi=count, rdx=waitAll,
 * rcx=DWORD timeout_ms, rbx=reserved (must be zero).
 */
static int syscall_wait_object_is_signaled(struct pros_object *object)
{
    if (!object)
        return -1;
    if (object->type == PROS_OBJECT_EVENT)
        return object_event_is_signaled((struct pros_event_object *)object);
    if (object->type == PROS_OBJECT_PROCESS)
        return process_object_is_signaled((const struct pros_process *)object);
    if (object->type == PROS_OBJECT_THREAD)
        return thread_object_is_signaled(
            (const struct pros_thread *)((uint8_t *)object -
                __builtin_offsetof(struct pros_thread, waitable_object)));
    return -1;
}

static uint64_t syscall_windows_handle_wait(
    struct pros_process *process, struct pros_thread *current,
    uint64_t user_handles, uint64_t count_raw, uint64_t wait_all_raw,
    uint64_t timeout_raw, uint64_t reserved_raw)
{
    uint64_t handles[PROS_WAIT_SET_MAX_OBJECTS];
    struct pros_object *retained[PROS_WAIT_SET_MAX_OBJECTS] = { 0 };
    struct pros_event_object *events[PROS_WAIT_SET_MAX_OBJECTS];
    struct pros_event_object *event_subset[PROS_WAIT_SET_MAX_OBJECTS];
    uint16_t object_types[PROS_WAIT_SET_MAX_OBJECTS] = { 0 };
    uint64_t deadline_tick = 0u;
    uint32_t count;
    uint32_t timeout_ms;
    uint32_t winner = PROS_WAIT_WINNER_NONE;
    uint32_t retained_count = 0u;
    uint32_t event_count = 0u;
    int has_deadline;
    uint64_t result = PROSENJIT_SYSCALL_EBADF;

    if (!process || !process->windows_handles || !current ||
        current->process != process || current->state != PROS_THREAD_RUNNING)
        return PROSENJIT_SYSCALL_EPERM;
    if (count_raw == 0u || count_raw > PROS_WAIT_SET_MAX_OBJECTS ||
        wait_all_raw > 1u || timeout_raw > UINT32_MAX || reserved_raw != 0u)
        return PROSENJIT_SYSCALL_EINVAL;
    count = (uint32_t)count_raw;
    timeout_ms = (uint32_t)timeout_raw;

    /*
     * The scheduler rewinds a completed blocking syscall to its INT
     * instruction. Consume the immutable coordinator result exactly once;
     * never re-register after an auto-reset EVENT has already been consumed.
     */
    if (__atomic_load_n(&current->wait_resume_pending, __ATOMIC_ACQUIRE)) {
        uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
        uint32_t winner = PROS_WAIT_WINNER_NONE;
        if (current->blocked_syscall != 0u ||
            current->wait_registration.state !=
                PROS_WAIT_REGISTRATION_RETIRED ||
            current->wait_registration_pins != 0u ||
            current->wait_deadline_active != 0u ||
            current->wait_kind != PROS_THREAD_WAIT_NONE ||
            current->wait_channel || current->wait_ops ||
            current->wait_completion.generation != current->wait_generation ||
            !pros_wait_registration_idle(&current->wait_registration) ||
            pros_wait_completion_read(&current->wait_completion,
                &outcome, &winner) != 1)
            return PROSENJIT_SYSCALL_EIO;
        __atomic_store_n(&current->wait_resume_pending, 0u, __ATOMIC_RELEASE);
        if (outcome == PROS_WAIT_OUTCOME_SIGNALED) {
            if (wait_all_raw)
                return winner == PROS_WAIT_WINNER_NONE
                    ? PROSENJIT_WIN32_WAIT_OBJECT_0
                    : PROSENJIT_SYSCALL_EIO;
            return winner < count
                ? PROSENJIT_WIN32_WAIT_OBJECT_0 + winner
                : PROSENJIT_SYSCALL_EIO;
        }
        if (outcome == PROS_WAIT_OUTCOME_TIMED_OUT)
            return PROSENJIT_WIN32_WAIT_TIMEOUT;
        return outcome == PROS_WAIT_OUTCOME_REVOKED
            ? PROSENJIT_SYSCALL_EBADF : PROSENJIT_SYSCALL_EPERM;
    }

    if (user_handles == 0u ||
        address_space_validate_user_range(&process->address_space,
            user_handles, (uint64_t)count * sizeof(uint64_t), 1) != 0 ||
        copy_from_user(&process->address_space, handles, user_handles,
            (uint64_t)count * sizeof(uint64_t)) != 0)
        return PROSENJIT_SYSCALL_EFAULT;

    int deadline_rc = timer_win32_timeout_deadline(timeout_ms, &deadline_tick);
    if (deadline_rc < 0)
        return PROSENJIT_SYSCALL_EINVAL;
    has_deadline = deadline_rc == 0;

    for (uint32_t i = 0u; i < count; ++i) {
        if (handles[i] == PROS_WIN_HANDLE_INVALID)
            goto cleanup;
        for (uint32_t j = 0u; j < i; ++j)
            if (handles[j] == handles[i]) {
                result = PROSENJIT_SYSCALL_EINVAL;
                goto cleanup;
            }
        uint64_t native_rights = 0u;
        if (pros_win_handle_acquire(process->windows_handles, handles[i],
                PROS_WIN_ACCESS_SYNCHRONIZE, PROS_OBJECT_NONE,
                &retained[i], &native_rights) != 0)
            goto cleanup;
        ++retained_count;
        if ((native_rights & PROSENJIT_CAP_READ) == 0u) {
            result = PROSENJIT_SYSCALL_EPERM;
            goto cleanup;
        }
        object_types[i] = retained[i]->type;
        if (object_types[i] == PROS_OBJECT_EVENT) {
            events[i] = (struct pros_event_object *)retained[i];
            event_subset[event_count++] = events[i];
        } else if (object_types[i] != PROS_OBJECT_PROCESS &&
                   object_types[i] != PROS_OBJECT_THREAD) {
            result = PROSENJIT_SYSCALL_EBADF;
            goto cleanup;
        }
        for (uint32_t j = 0u; j < i; ++j)
            if (retained[j] == retained[i]) {
                result = PROSENJIT_SYSCALL_EINVAL;
                goto cleanup;
            }
    }

    /*
     * PROCESS and THREAD terminal states are monotonic and can satisfy a
     * wait immediately, including mixed sets. If any such owner is still
     * unsignaled, a zero timeout returns WAIT_TIMEOUT; a nonzero/INFINITE
     * timeout is rejected until those owners have blocking coordinator links.
     * Never cast them to EVENT or silently omit them from a blocking set.
     */
    uint32_t ready_count = 0u;
    uint32_t ready_winner = PROS_WAIT_WINNER_NONE;
    int contains_non_event = 0;
    for (uint32_t i = 0u; i < count; ++i) {
        int signaled = syscall_wait_object_is_signaled(retained[i]);
        if (signaled < 0)
            goto cleanup;
        if (object_types[i] != PROS_OBJECT_EVENT)
            contains_non_event = 1;
        if (signaled) {
            if (ready_winner == PROS_WAIT_WINNER_NONE)
                ready_winner = i;
            ++ready_count;
        }
    }
    if (contains_non_event) {
        if ((wait_all_raw && ready_count == count) ||
            (!wait_all_raw && ready_count != 0u)) {
            /*
             * Process/thread termination is monotonic. For a mixed WaitAll,
             * atomically consume the already-ready EVENT subset before
             * reporting success. For WaitAny, consume an EVENT winner exactly
             * once; PROCESS/THREAD winners have no consumable state.
             */
            if (wait_all_raw && event_count != 0u) {
                int event_wait_rc = has_deadline
                    ? object_event_wait_all_block_until(
                        event_subset, event_count, deadline_tick)
                    : object_event_wait_all_block(event_subset, event_count);
                if (event_wait_rc != 1) {
                    result = event_wait_rc == PROS_OBJECT_WAIT_TIMED_OUT
                        ? PROSENJIT_WIN32_WAIT_TIMEOUT
                        : PROSENJIT_SYSCALL_EBUSY;
                    goto cleanup;
                }
            } else if (!wait_all_raw &&
                       object_types[ready_winner] == PROS_OBJECT_EVENT) {
                int event_acquired = object_event_try_acquire(
                    events[ready_winner]);
                if (event_acquired != 1) {
                    result = PROSENJIT_SYSCALL_EBUSY;
                    goto cleanup;
                }
            }
            result = wait_all_raw ? PROSENJIT_WIN32_WAIT_OBJECT_0 :
                PROSENJIT_WIN32_WAIT_OBJECT_0 + ready_winner;
            goto cleanup;
        }
        if (timeout_ms == 0u) {
            result = PROSENJIT_WIN32_WAIT_TIMEOUT;
            goto cleanup;
        }
        result = PROSENJIT_SYSCALL_ENOSYS;
        goto cleanup;
    }
    /* Do not suspend the only runnable context on this UP scheduler. */
    if (!thread_has_runnable()) {
        result = PROSENJIT_SYSCALL_EBUSY;
        goto cleanup;
    }

    /*
     * Publish the resume identity before registering any owner link. The
     * coordinated EVENT registration retains every event independently, so
     * the temporary HANDLE-acquire references can be dropped after return.
     */
    current->interrupt_frame = 0;
    current->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    current->blocked_syscall = PROSENJIT_SYS_HANDLE_WAIT;
    int wait_rc;
    if (wait_all_raw) {
        wait_rc = has_deadline
            ? object_event_wait_all_block_until(events, count, deadline_tick)
            : object_event_wait_all_block(events, count);
    } else {
        wait_rc = has_deadline
            ? object_event_wait_any_block_until(events, count, deadline_tick,
                                                &winner)
            : object_event_wait_any_block(events, count, &winner);
    }

    if (wait_rc == 0) {
        result = PROSENJIT_SYSCALL_INTERNAL_BLOCK;
    } else {
        current->blocked_syscall = 0u;
        if (wait_rc == 1)
            result = wait_all_raw ? PROSENJIT_WIN32_WAIT_OBJECT_0 :
                                    PROSENJIT_WIN32_WAIT_OBJECT_0 + winner;
        else if (wait_rc == PROS_OBJECT_WAIT_TIMED_OUT)
            result = PROSENJIT_WIN32_WAIT_TIMEOUT;
        else
            result = PROSENJIT_SYSCALL_EBADF;
    }

cleanup:
    for (uint32_t i = 0u; i < retained_count; ++i)
        if (retained[i] && object_release(retained[i]) != 0)
            result = PROSENJIT_SYSCALL_EIO;
    return result;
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

        case PROSENJIT_SYS_EVENT_CREATE: {
            struct pros_process *process = process_current();
            if ((cpu_frame[1] & 3u) != 3u) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            registers[0] = syscall_event_create(process, registers[5],
                registers[4], registers[3], registers[2], registers[1]);
            return;
        }

        case PROSENJIT_SYS_EVENT_SET:
        case PROSENJIT_SYS_EVENT_RESET: {
            struct pros_process *process = process_current();
            if ((cpu_frame[1] & 3u) != 3u ||
                registers[4] != 0u || registers[3] != 0u ||
                registers[2] != 0u || registers[1] != 0u) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            registers[0] = syscall_event_modify(process, registers[5],
                registers[0] == PROSENJIT_SYS_EVENT_SET);
            return;
        }

        case PROSENJIT_SYS_WIN_HANDLE_CLOSE: {
            struct pros_process *process = process_current();
            if ((cpu_frame[1] & 3u) != 3u ||
                registers[4] != 0u || registers[3] != 0u ||
                registers[2] != 0u || registers[1] != 0u) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            registers[0] = process && process->windows_handles &&
                pros_win_handle_close(process->windows_handles,
                                      registers[5]) == 0
                ? PROSENJIT_SYSCALL_OK : PROSENJIT_SYSCALL_EBADF;
            return;
        }

        case PROSENJIT_SYS_HANDLE_WAIT: {
            struct pros_process *process = process_current();
            struct pros_thread *current = thread_current();
            if ((cpu_frame[1] & 3u) != 3u) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            registers[0] = syscall_windows_handle_wait(
                process, current, registers[5], registers[4],
                registers[3], registers[2], registers[1]);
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
    static struct pros_process wait_process_probe;
    static struct pros_thread wait_thread_probe;
    volatile uint64_t regs[6] = { 0, 0, 0, 0, 0, 0 };
    volatile uint64_t frame[7] = { 0, 0, 0, 0, 0, 0, 0 };
    uint64_t saved_policy = process ? process->syscall_policy : 0;
    int32_t checked_fd = -1;

    object_init(&wait_process_probe.object, PROS_OBJECT_PROCESS);
    wait_process_probe.state = PROS_PROCESS_READY;
    object_init(&wait_thread_probe.waitable_object, PROS_OBJECT_THREAD);
    wait_thread_probe.state = PROS_THREAD_READY;
    if (syscall_wait_object_is_signaled(&wait_process_probe.object) != 0 ||
        syscall_wait_object_is_signaled(&wait_thread_probe.waitable_object) != 0) {
        (void)object_release_owner(&wait_process_probe.object);
        (void)object_release_owner(&wait_thread_probe.waitable_object);
        return -10;
    }
    wait_process_probe.state = PROS_PROCESS_ZOMBIE;
    wait_thread_probe.state = PROS_THREAD_DEAD;
    int process_done = syscall_wait_object_is_signaled(&wait_process_probe.object);
    int thread_done = syscall_wait_object_is_signaled(&wait_thread_probe.waitable_object);
    int process_release = object_release_owner(&wait_process_probe.object);
    int thread_release = object_release_owner(&wait_thread_probe.waitable_object);
    if (process_done != 1 || thread_done != 1 ||
        process_release != 0 || thread_release != 0)
        return -11;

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
        for (uint64_t number = PROSENJIT_SYS_HANDLE_WAIT;
             number <= PROSENJIT_SYS_WIN_HANDLE_CLOSE; ++number) {
            regs[0] = number;
            syscall_dispatch(regs, frame);
            if (regs[0] != PROSENJIT_SYSCALL_EPERM) {
                process->syscall_policy = saved_policy;
                return -8;
            }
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

    if (process && process->windows_handles) {
        uint64_t event_handle = syscall_event_create(
            process, 0u, 0u,
            PROS_WIN_ACCESS_SYNCHRONIZE |
                PROS_WIN_ACCESS_EVENT_MODIFY_STATE,
            0u, 0u);
        struct pros_object *event_object = 0;
        uint64_t native_rights = 0u;
        if (event_handle == PROSENJIT_SYSCALL_EINVAL ||
            event_handle == PROSENJIT_SYSCALL_ENOMEM ||
            event_handle == PROSENJIT_SYSCALL_EIO ||
            event_handle == PROSENJIT_SYSCALL_EPERM ||
            pros_win_handle_acquire(process->windows_handles, event_handle,
                PROS_WIN_ACCESS_SYNCHRONIZE, PROS_OBJECT_EVENT,
                &event_object, &native_rights) != 0 ||
            (native_rights & PROSENJIT_CAP_READ) == 0u ||
            object_event_is_signaled(
                (struct pros_event_object *)event_object) != 0 ||
            object_release(event_object) != 0 ||
            syscall_event_modify(process, event_handle, 1) !=
                PROSENJIT_SYSCALL_OK ||
            pros_win_handle_acquire(process->windows_handles, event_handle,
                PROS_WIN_ACCESS_SYNCHRONIZE, PROS_OBJECT_EVENT,
                &event_object, &native_rights) != 0 ||
            object_event_is_signaled(
                (struct pros_event_object *)event_object) != 1 ||
            object_release(event_object) != 0 ||
            syscall_event_modify(process, event_handle, 0) !=
                PROSENJIT_SYSCALL_OK ||
            pros_win_handle_close(process->windows_handles,
                                  event_handle) != 0)
            return -9;
    }

    syscall_dispatch(0, frame);
    syscall_dispatch(regs, 0);
    return 0;
}
