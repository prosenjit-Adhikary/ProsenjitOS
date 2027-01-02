#include <string.h>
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
#include "heap.h"
#include "../include/abi/process.h"

extern int kernel_usb_hid_poll(void);
#include "vfs.h"
#include "prosenjitfs.h"
#include "file_object.h"
#include "directory_object.h"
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

static uint64_t syscall_map_vfs_error(int rc)
{
    switch (rc) {
        case PROS_VFS_EINVAL: return PROSENJIT_SYSCALL_EINVAL;
        case PROS_VFS_ENOENT: return PROSENJIT_SYSCALL_ENOENT;
        case PROS_VFS_EISDIR: return PROSENJIT_SYSCALL_EISDIR;
        case PROS_VFS_ENOTDIR: return PROSENJIT_SYSCALL_ENOTDIR;
        case PROS_VFS_ENOSYS: return PROSENJIT_SYSCALL_ENOSYS;
        case PROS_VFS_EIO: return PROSENJIT_SYSCALL_EIO;
        case PROS_VFS_ENOMEM: return PROSENJIT_SYSCALL_ENOMEM;
        case PROS_VFS_ENOSPC: return PROSENJIT_SYSCALL_ENOSPC;
        case PROS_VFS_EBUSY: return PROSENJIT_SYSCALL_EBUSY;
        case PROS_VFS_EOVERFLOW: return PROSENJIT_SYSCALL_EOVERFLOW;
        case PROS_VFS_EEXIST: return PROSENJIT_SYSCALL_EEXIST;
        case PROS_VFS_ENOTEMPTY: return PROSENJIT_SYSCALL_ENOTEMPTY;
        case PROS_VFS_EPERM: return PROSENJIT_SYSCALL_EPERM;
        default: return PROSENJIT_SYSCALL_EIO;
    }
}

_Static_assert(PROSENJIT_OPEN_READ == PROS_VFS_O_READ,
               "user READ flag must match the VFS ABI bit");
_Static_assert(PROSENJIT_OPEN_WRITE == PROS_VFS_O_WRITE,
               "user WRITE flag must match the VFS ABI bit");
_Static_assert(PROSENJIT_OPEN_CREATE == PROS_VFS_O_CREATE,
               "user CREATE flag must match the VFS ABI bit");
_Static_assert(PROSENJIT_OPEN_APPEND == PROS_VFS_O_APPEND,
               "user APPEND flag must match the VFS ABI bit");
_Static_assert(sizeof(struct prosenjit_dirent) ==
               sizeof(struct pros_vfs_dirent),
               "user directory-entry ABI must match the VFS record size");

static int syscall_copy_user_path(struct pros_process *process,
                                  uint64_t user_path,
                                  char path[PROS_VFS_PATH_MAX + 1u])
{
    if (!process || user_path == 0u || !path)
        return -1;

    /*
     * Copy only bytes that are actually needed, stopping at the first NUL.
     * Each byte is independently range-pinned by copy_from_user(), so an
     * invalid or concurrently unmapped user address fails closed without
     * directly dereferencing caller-controlled memory in the kernel.
     */
    for (uint32_t i = 0u; i < PROS_VFS_PATH_MAX; ++i) {
        if (user_path > UINT64_MAX - (uint64_t)i)
            return -1;
        if (copy_from_user(&process->address_space, &path[i],
                           user_path + i, 1u) != 0)
            return -1;
        if (path[i] == '\0')
            return 0;
    }
    path[PROS_VFS_PATH_MAX] = '\0';
    return 1;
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

static int syscall_spawn_span_valid(uint32_t offset,
                                      uint32_t bytes, uint32_t total)
{
    return offset >= sizeof(struct pros_process_spawn_request_v1) &&
           offset <= total && bytes <= total - offset;
}

static int syscall_spawn_string_valid(const uint8_t *copy, uint32_t total,
                                      uint32_t offset, uint32_t length,
                                      uint32_t maximum, int nonempty)
{
    if (!copy || length > maximum || (nonempty && length == 0u) ||
        !syscall_spawn_span_valid(offset, length + 1u, total) ||
        copy[offset + length] != 0u)
        return 0;
    for (uint32_t i = 0u; i < length; ++i)
        if (copy[offset + i] == 0u)
            return 0;
    return 1;
}

/* One bounded copy; all variable data are offsets into kernel-owned memory. */
static int syscall_spawn_request(struct pros_process *process,
                                 uint64_t user_request,
                                 uint64_t *pid_out,
                                 uint64_t *cleanup_out)
{
    struct pros_process_spawn_request_v1 header;
    uint8_t *allocation = 0;
    uint32_t total, vector_count, vector_bytes;
    uintptr_t vector_address;
    const char **argv;
    const char **envp;
    int rc = -1;

    if (pid_out) *pid_out = 0u;
    if (cleanup_out) *cleanup_out = 0u;
    if (!process || !user_request || !pid_out || !cleanup_out ||
        address_space_validate_user_range(&process->address_space,
            user_request, sizeof(header), 0) != 0 ||
        copy_from_user(&process->address_space, &header, user_request,
                       sizeof(header)) != 0)
        return -1;

    total = header.size;
    if (header.version != PROSENJIT_PROCESS_SPAWN_VERSION ||
        total < sizeof(header) || total > PROSENJIT_PROCESS_SPAWN_REQUEST_MAX ||
        header.image_path_length > PROS_VFS_PATH_MAX ||
        header.manifest_path_length > PROS_VFS_PATH_MAX ||
        header.flags != 0u || header.reserved != 0u ||
        header.argc > PROSENJIT_PROCESS_SPAWN_MAX_ARGS ||
        header.envc > PROSENJIT_PROCESS_SPAWN_MAX_ENVS)
        return -1;
    if (!syscall_spawn_span_valid(header.image_path_offset,
            header.image_path_length + 1u, total) ||
        !syscall_spawn_span_valid(header.manifest_path_offset,
            header.manifest_path_length + 1u, total) ||
        (header.argc && !syscall_spawn_span_valid(header.argv_offsets_offset,
            header.argc * (uint32_t)sizeof(uint32_t), total)) ||
        (header.envc && !syscall_spawn_span_valid(header.envp_offsets_offset,
            header.envc * (uint32_t)sizeof(uint32_t), total)) ||
        (!header.argc && header.argv_offsets_offset != 0u) ||
        (!header.envc && header.envp_offsets_offset != 0u))
        return -1;

    vector_count = header.argc + header.envc;
    vector_bytes = vector_count * (uint32_t)sizeof(char *);
    if ((uint64_t)total + 15u + vector_bytes > UINT32_MAX)
        return -1;
    allocation = (uint8_t *)kmalloc((uint64_t)total + 15u + vector_bytes);
    if (!allocation)
        return -2;
    if (copy_from_user(&process->address_space, allocation, user_request,
                       total) != 0)
        goto out;

    const struct pros_process_spawn_request_v1 *request =
        (const struct pros_process_spawn_request_v1 *)allocation;
    if (request->size != total ||
        request->version != PROSENJIT_PROCESS_SPAWN_VERSION ||
        request->flags != 0u || request->reserved != 0u ||
        request->argc != header.argc || request->envc != header.envc ||
        request->image_path_offset != header.image_path_offset ||
        request->image_path_length != header.image_path_length ||
        request->manifest_path_offset != header.manifest_path_offset ||
        request->manifest_path_length != header.manifest_path_length ||
        request->argv_offsets_offset != header.argv_offsets_offset ||
        request->envp_offsets_offset != header.envp_offsets_offset ||
        !syscall_spawn_string_valid(allocation, total,
            request->image_path_offset, request->image_path_length,
            PROS_VFS_PATH_MAX, 1) ||
        !syscall_spawn_string_valid(allocation, total,
            request->manifest_path_offset, request->manifest_path_length,
            PROS_VFS_PATH_MAX, 1))
        goto out;

    vector_address = ((uintptr_t)(allocation + total) + 7u) &
                     ~(uintptr_t)7u;
    argv = (const char **)vector_address;
    envp = argv + request->argc;
    for (uint32_t i = 0u; i < request->argc; ++i) {
        uint32_t offset = 0u;
        uint32_t pos = request->argv_offsets_offset +
                       i * (uint32_t)sizeof(uint32_t);
        if (!syscall_spawn_span_valid(pos, sizeof(uint32_t), total))
            goto out;
        memcpy(&offset, allocation + pos, sizeof(offset));
        if (offset < sizeof(*request) || offset >= total)
            goto out;
        uint32_t length = 0u;
        while (length <= PROSENJIT_PROCESS_SPAWN_MAX_STRING &&
               length < total - offset && allocation[offset + length] != 0u)
            ++length;
        if (length > PROSENJIT_PROCESS_SPAWN_MAX_STRING ||
            length >= total - offset)
            goto out;
        argv[i] = (const char *)(allocation + offset);
    }
    for (uint32_t i = 0u; i < request->envc; ++i) {
        uint32_t offset = 0u;
        uint32_t pos = request->envp_offsets_offset +
                       i * (uint32_t)sizeof(uint32_t);
        if (!syscall_spawn_span_valid(pos, sizeof(uint32_t), total))
            goto out;
        memcpy(&offset, allocation + pos, sizeof(offset));
        if (offset < sizeof(*request) || offset >= total)
            goto out;
        uint32_t length = 0u;
        while (length <= PROSENJIT_PROCESS_SPAWN_MAX_STRING &&
               length < total - offset && allocation[offset + length] != 0u)
            ++length;
        if (length > PROSENJIT_PROCESS_SPAWN_MAX_STRING ||
            length >= total - offset)
            goto out;
        envp[i] = (const char *)(allocation + offset);
    }
    rc = process_spawn_path(process,
        (const char *)(allocation + request->image_path_offset),
        (const char *)(allocation + request->manifest_path_offset),
        argv, request->argc, envp, request->envc,
        pid_out, cleanup_out);
out:
    kfree(allocation);
    return rc;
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

    /* Retry deferred provider closes only after entry/segment validation. */
    pros_file_object_reap_deferred();
    pros_directory_object_reap_deferred();

    struct pros_process *policy_process = process_current();
    uint64_t syscall_number = registers[0];
    if (policy_process && syscall_number >= 1 && syscall_number <= 64 &&
        (process_allowed_syscalls(policy_process) & (1ULL << (syscall_number - 1U))) == 0) {
        if (syscall_number >= PROSENJIT_SYS_CHDIR &&
            syscall_number <= PROSENJIT_SYS_RMDIR) {
            syscall_serial_write("ProsenjitOS: CPL3 RootFS syscall denied by policy nr=");
            syscall_serial_hex64(syscall_number);
            syscall_serial_write("; process=");
            syscall_serial_hex64((uint64_t)(uintptr_t)policy_process);
            syscall_serial_write("; policy=");
            syscall_serial_hex64(process_allowed_syscalls(policy_process));
            syscall_serial_write("\n");
        }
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

            /* Submit a bounded xHCI interrupt-IN poll before draining the shared queue. */
            (void)kernel_usb_hid_poll();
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

        case PROSENJIT_SYS_FILE_OPEN: {
            struct pros_process *process;
            struct pros_file_object *file = 0;
            char path[PROS_VFS_PATH_MAX + 1u];
            uint64_t handle = PROSENJIT_HANDLE_INVALID;
            uint64_t rights = 0u;
            uint32_t flags;
            int copy_rc, rc;

            if ((cpu_frame[1] & 3u) != 3u) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            if ((registers[4] >> 32) != 0u) {
                registers[0] = PROSENJIT_SYSCALL_EINVAL;
                return;
            }
            flags = (uint32_t)registers[4];
            if ((flags & ~(PROSENJIT_OPEN_READ | PROSENJIT_OPEN_WRITE |
                              PROSENJIT_OPEN_CREATE | PROSENJIT_OPEN_APPEND)) != 0u ||
                (flags & (PROSENJIT_OPEN_READ | PROSENJIT_OPEN_WRITE)) == 0u ||
                ((flags & PROSENJIT_OPEN_APPEND) != 0u &&
                 (flags & PROSENJIT_OPEN_WRITE) == 0u)) {
                registers[0] = PROSENJIT_SYSCALL_EINVAL;
                return;
            }
            process = process_current_retain();
            if (!process) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            copy_rc = syscall_copy_user_path(process, registers[5], path);
            if (copy_rc != 0) {
                (void)object_release(&process->object);
                registers[0] = copy_rc > 0
                    ? PROSENJIT_SYSCALL_ENAMETOOLONG
                    : PROSENJIT_SYSCALL_EFAULT;
                return;
            }
            if (path[0] == '\0') {
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EINVAL;
                return;
            }

            rc = pros_file_object_create(process, path, flags, &file);
            if (rc != PROS_VFS_OK) {
                (void)object_release(&process->object);
                registers[0] = syscall_map_vfs_error(rc);
                return;
            }
            if ((flags & PROSENJIT_OPEN_READ) != 0u)
                rights |= PROSENJIT_CAP_READ;
            if ((flags & PROSENJIT_OPEN_WRITE) != 0u)
                rights |= PROSENJIT_CAP_WRITE;
            if (process_grant_handle(process, pros_file_object_base(file), rights,
                                     &handle) != 0 ||
                handle == PROSENJIT_HANDLE_INVALID) {
                (void)object_release(pros_file_object_base(file));
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            /* The process handle table now owns the file object. */
            (void)object_release(pros_file_object_base(file));
            (void)object_release(&process->object);
            registers[0] = handle;
            return;
        }


        case PROSENJIT_SYS_DIR_OPEN: {
            struct pros_process *process;
            struct pros_directory_object *directory = 0;
            char path[PROS_VFS_PATH_MAX + 1u];
            uint64_t handle = PROSENJIT_HANDLE_INVALID;
            int copy_rc, rc;

            if ((cpu_frame[1] & 3u) != 3u) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            process = process_current_retain();
            if (!process) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            copy_rc = syscall_copy_user_path(process, registers[5], path);
            if (copy_rc != 0 || path[0] == '\0') {
                (void)object_release(&process->object);
                registers[0] = copy_rc > 0
                    ? PROSENJIT_SYSCALL_ENAMETOOLONG
                    : (copy_rc < 0 ? PROSENJIT_SYSCALL_EFAULT
                                   : PROSENJIT_SYSCALL_EINVAL);
                return;
            }
            rc = pros_directory_object_create(process, path, &directory);
            if (rc != PROS_VFS_OK) {
                (void)object_release(&process->object);
                registers[0] = syscall_map_vfs_error(rc);
                return;
            }
            if (process_grant_handle(process, pros_directory_object_base(directory),
                                     PROSENJIT_CAP_READ, &handle) != 0 ||
                handle == PROSENJIT_HANDLE_INVALID) {
                (void)object_release(pros_directory_object_base(directory));
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            (void)object_release(pros_directory_object_base(directory));
            (void)object_release(&process->object);
            registers[0] = handle;
            return;
        }

        case PROSENJIT_SYS_DIR_READ: {
            struct pros_process *process;
            struct pros_object *object = 0;
            struct pros_vfs_dir *directory;
            struct pros_vfs_dirent entry = {0};
            struct prosenjit_dirent user_entry;
            uint64_t handle = registers[5];
            uint64_t user_buffer = registers[4];
            int rc;

            if ((cpu_frame[1] & 3u) != 3u) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            process = process_current_retain();
            if (!process) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            if (address_space_validate_user_range(&process->address_space,
                    user_buffer, sizeof(user_entry), 1) != 0) {
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EFAULT;
                return;
            }
            if (process_acquire_handle(process, handle, PROSENJIT_CAP_READ,
                                       PROS_OBJECT_DIRECTORY, &object) != 0) {
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }
            if (pros_directory_object_io_enter(
                    (struct pros_directory_object *)object) != PROS_VFS_OK) {
                (void)object_release(object);
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EBUSY;
                return;
            }
            directory = pros_directory_object_vfs(
                (struct pros_directory_object *)object);
            if (!directory) {
                pros_directory_object_io_leave(
                    (struct pros_directory_object *)object);
                (void)object_release(object);
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }
            {
                uint64_t saved_cookie = directory->cookie;
                rc = vfs_dir_read(directory, &entry);
                if (rc == PROS_VFS_ENOENT) {
                    directory->cookie = saved_cookie;
                    registers[0] = 0u; /* End of directory. */
                } else if (rc != PROS_VFS_OK) {
                    directory->cookie = saved_cookie;
                    registers[0] = syscall_map_vfs_error(rc);
                } else {
                    memset(&user_entry, 0, sizeof(user_entry));
                    memcpy(user_entry.name, entry.name, sizeof(user_entry.name));
                    user_entry.type = (uint32_t)entry.type;
                    user_entry.size = entry.size;
                    if (copy_to_user(&process->address_space, user_buffer,
                                     &user_entry, sizeof(user_entry)) != 0) {
                        /* Do not consume a dirent when the user copy faults. */
                        directory->cookie = saved_cookie;
                        registers[0] = PROSENJIT_SYSCALL_EFAULT;
                    } else {
                        registers[0] = 1u;
                    }
                }
            }
            pros_directory_object_io_leave(
                (struct pros_directory_object *)object);
            (void)object_release(object);
            (void)object_release(&process->object);
            return;
        }


        case PROSENJIT_SYS_FILE_SEEK:
        case PROSENJIT_SYS_FILE_TRUNCATE: {
            struct pros_process *process;
            struct pros_object *object = 0;
            struct pros_file_object *file_object;
            struct pros_vfs_file *file;
            uint64_t handle = registers[5];
            uint64_t value = registers[4];
            int is_seek = registers[0] == PROSENJIT_SYS_FILE_SEEK;
            int acquire_rc;
            int rc;

            if ((cpu_frame[1] & 3u) != 3u) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            process = process_current_retain();
            if (!process) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }

            /* Seek is valid for either readable or writable descriptors. */
            if (is_seek) {
                acquire_rc = process_acquire_handle(
                    process, handle, PROSENJIT_CAP_READ,
                    PROS_OBJECT_FILE, &object);
                if (acquire_rc != 0)
                    acquire_rc = process_acquire_handle(
                        process, handle, PROSENJIT_CAP_WRITE,
                        PROS_OBJECT_FILE, &object);
            } else {
                acquire_rc = process_acquire_handle(
                    process, handle, PROSENJIT_CAP_WRITE,
                    PROS_OBJECT_FILE, &object);
            }
            if (acquire_rc != 0) {
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }

            file_object = (struct pros_file_object *)object;
            rc = pros_file_object_io_enter(file_object);
            if (rc != PROS_VFS_OK) {
                (void)object_release(object);
                (void)object_release(&process->object);
                registers[0] = syscall_map_vfs_error(rc);
                return;
            }
            file = pros_file_object_vfs(file_object);
            if (!file) {
                pros_file_object_io_leave(file_object);
                (void)object_release(object);
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }
            rc = is_seek ? vfs_file_seek(file, value)
                         : vfs_file_truncate(file, value);
            pros_file_object_io_leave(file_object);
            (void)object_release(object);
            (void)object_release(&process->object);
            registers[0] = rc == PROS_VFS_OK
                ? PROSENJIT_SYSCALL_OK : syscall_map_vfs_error(rc);
            return;
        }

        case PROSENJIT_SYS_MKDIR:
        case PROSENJIT_SYS_UNLINK:
        case PROSENJIT_SYS_RMDIR: {
            struct pros_process *process;
            char path[PROS_VFS_PATH_MAX + 1u];
            int copy_rc;
            int rc;

            if ((cpu_frame[1] & 3u) != 3u) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            process = process_current_retain();
            if (!process) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            copy_rc = syscall_copy_user_path(process, registers[5], path);
            if (copy_rc != 0) {
                (void)object_release(&process->object);
                registers[0] = copy_rc > 0
                    ? PROSENJIT_SYSCALL_ENAMETOOLONG
                    : PROSENJIT_SYSCALL_EFAULT;
                return;
            }
            if (path[0] == '\0') {
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EINVAL;
                return;
            }

            if (registers[0] == PROSENJIT_SYS_MKDIR)
                rc = process_mkdir(process, path);
            else if (registers[0] == PROSENJIT_SYS_UNLINK)
                rc = process_unlink(process, path);
            else
                rc = process_rmdir(process, path);
            if (registers[0] == PROSENJIT_SYS_MKDIR &&
                rc != PROS_VFS_OK) {
                uint32_t mkdir_stage = 0u, tx_stage = 0u, tx_count = 0u;
                int mkdir_rc = 0;
                (void)prosenjitfs_mkdir_diag_get(
                    &mkdir_stage, &mkdir_rc, &tx_stage, &tx_count);
                syscall_serial_write(
                    "ProsenjitOS: CPL3 MKDIR diagnostic rc=");
                syscall_serial_hex64((uint64_t)(int64_t)rc);
                syscall_serial_write("; PFS stage=");
                syscall_serial_hex64(mkdir_stage);
                syscall_serial_write("; PFS rc=");
                syscall_serial_hex64((uint64_t)(int64_t)mkdir_rc);
                syscall_serial_write("; TX stage=");
                syscall_serial_hex64(tx_stage);
                syscall_serial_write("; TX count=");
                syscall_serial_hex64(tx_count);
                syscall_serial_write("\\n");
            }
            (void)object_release(&process->object);
            registers[0] = rc == PROS_VFS_OK
                ? PROSENJIT_SYSCALL_OK : syscall_map_vfs_error(rc);
            return;
        }

        case PROSENJIT_SYS_FILE_READ:
        case PROSENJIT_SYS_FILE_WRITE: {
            struct pros_process *process;
            struct pros_object *object = 0;
            struct pros_vfs_file *file;
            uint8_t buffer[4096];
            uint64_t handle = registers[5];
            uint64_t user_buffer = registers[4];
            uint64_t requested = registers[3];
            uint32_t transferred = 0u;
            uint64_t required = registers[0] == PROSENJIT_SYS_FILE_READ
                ? PROSENJIT_CAP_READ : PROSENJIT_CAP_WRITE;
            int is_read = registers[0] == PROSENJIT_SYS_FILE_READ;
            int copy_fault = 0;
            int rc;

            if ((cpu_frame[1] & 3u) != 3u) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            if (requested > sizeof(buffer)) {
                registers[0] = PROSENJIT_SYSCALL_EINVAL;
                return;
            }
            process = process_current_retain();
            if (!process) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            if (requested != 0u &&
                address_space_validate_user_range(&process->address_space,
                    user_buffer, requested, is_read ? 1 : 0) != 0) {
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EFAULT;
                return;
            }
            if (process_acquire_handle(process, handle, required,
                                       PROS_OBJECT_FILE, &object) != 0) {
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }
            if (pros_file_object_io_enter(
                    (struct pros_file_object *)object) != PROS_VFS_OK) {
                (void)object_release(object);
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EBUSY;
                return;
            }
            file = pros_file_object_vfs((struct pros_file_object *)object);
            if (!file) {
                pros_file_object_io_leave((struct pros_file_object *)object);
                (void)object_release(object);
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }
            if (!is_read && requested != 0u &&
                copy_from_user(&process->address_space, buffer, user_buffer,
                               requested) != 0) {
                pros_file_object_io_leave((struct pros_file_object *)object);
                (void)object_release(object);
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EFAULT;
                return;
            }
            {
                uint64_t saved_position = file->position;
                rc = is_read
                    ? vfs_file_read(file, buffer, (uint32_t)requested, &transferred)
                    : vfs_file_write(file, buffer, (uint32_t)requested, &transferred);
                if (rc == PROS_VFS_OK && is_read && transferred != 0u &&
                    copy_to_user(&process->address_space, user_buffer, buffer,
                                 transferred) != 0) {
                    /* A failed user copy must not consume the open-file offset. */
                    file->position = saved_position;
                    copy_fault = 1;
                }
            }
            pros_file_object_io_leave((struct pros_file_object *)object);
            (void)object_release(object);
            (void)object_release(&process->object);
            if (copy_fault) {
                registers[0] = PROSENJIT_SYSCALL_EFAULT;
            } else if (rc != PROS_VFS_OK) {
                registers[0] = syscall_map_vfs_error(rc);
            } else {
                registers[0] = transferred;
            }
            return;
        }

        case PROSENJIT_SYS_CHDIR: {
            struct pros_process *process;
            char path[PROS_VFS_PATH_MAX + 1u];
            int copy_rc;

            if ((cpu_frame[1] & 3u) != 3u) {
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            process = process_current_retain();
            if (!process) {
                syscall_serial_write("ProsenjitOS: CPL3 CHDIR no current process\n");
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }

            copy_rc = syscall_copy_user_path(process, registers[5], path);
            if (copy_rc != 0) {
                syscall_serial_write("ProsenjitOS: CPL3 CHDIR user path copy failed rc=");
                syscall_serial_hex64((uint64_t)(int64_t)copy_rc);
                syscall_serial_write("; user-path=");
                syscall_serial_hex64(registers[5]);
                syscall_serial_write("\n");
                (void)object_release(&process->object);
                registers[0] = copy_rc > 0
                    ? PROSENJIT_SYSCALL_ENAMETOOLONG
                    : PROSENJIT_SYSCALL_EFAULT;
                return;
            }
            if (path[0] == '\0') {
                syscall_serial_write("ProsenjitOS: CPL3 CHDIR empty path\n");
                (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EINVAL;
                return;
            }

            {
                int chdir_rc = process_chdir(process, path);
                if (chdir_rc != 0) {
                    syscall_serial_write("ProsenjitOS: CPL3 CHDIR failed rc=");
                    syscall_serial_hex64((uint64_t)(int64_t)chdir_rc);
                    syscall_serial_write("; process=");
                    syscall_serial_hex64((uint64_t)(uintptr_t)process);
                    syscall_serial_write("; current=");
                    syscall_serial_hex64((uint64_t)(uintptr_t)process_current());
                    syscall_serial_write("; path=");
                    syscall_serial_write(path);
                    syscall_serial_write("\n");
                }
                registers[0] = chdir_rc == PROS_VFS_OK
                    ? PROSENJIT_SYSCALL_OK
                    : syscall_map_vfs_error(chdir_rc);
            }
            (void)object_release(&process->object);
            return;
        }

        case PROSENJIT_SYS_PROCESS_SPAWN: {
            struct pros_process *process = process_current_retain();
            uint64_t pid = 0u, cleanup_token = 0u;
            if ((cpu_frame[1] & 3u) != 3u || !process) {
                if (process) (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            int rc = syscall_spawn_request(process, registers[5],
                                           &pid, &cleanup_token);
            (void)object_release(&process->object);
            registers[7] = cleanup_token;
            if (rc == 0) registers[0] = pid;
            else if (cleanup_token != 0u || rc == -2 || rc == -5 ||
                     rc == -11 || rc == -13)
                registers[0] = PROSENJIT_SYSCALL_EAGAIN;
            else if (rc == -1) registers[0] = PROSENJIT_SYSCALL_EACCES;
            else registers[0] = PROSENJIT_SYSCALL_ENOEXEC;
            return;
        }

        case PROSENJIT_SYS_PROCESS_WAIT: {
            struct pros_process *process = process_current_retain();
            struct pros_thread *current = thread_current();
            int32_t exit_code = 0;
            uint8_t blocked = 0u;
            if ((cpu_frame[1] & 3u) != 3u || !process || !current) {
                if (process) (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            int rc = process_wait_block_current(process, registers[5], current,
                                                &exit_code, &blocked);
            (void)object_release(&process->object);
            if (rc != 0) {
                registers[0] = rc == -1 ? PROSENJIT_SYSCALL_ECHILD :
                                         PROSENJIT_SYSCALL_EAGAIN;
                return;
            }
            if (blocked) {
                registers[0] = PROSENJIT_SYSCALL_INTERNAL_BLOCK;
                return;
            }
            registers[3] = (uint64_t)(int64_t)exit_code;
            registers[0] = PROSENJIT_SYSCALL_OK;
            return;
        }

        case PROSENJIT_SYS_PROCESS_TERMINATE: {
            struct pros_process *process = process_current_retain();
            if ((cpu_frame[1] & 3u) != 3u || !process) {
                if (process) (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            int rc = process_terminate_child(process, registers[5],
                                              (int32_t)registers[4]);
            (void)object_release(&process->object);
            registers[0] = rc == 0 ? PROSENJIT_SYSCALL_OK :
                (rc == -1 ? PROSENJIT_SYSCALL_ECHILD :
                            PROSENJIT_SYSCALL_EAGAIN);
            return;
        }

        case PROSENJIT_SYS_PROCESS_SPAWN_CLEANUP_RETRY: {
            struct pros_process *process = process_current_retain();
            if ((cpu_frame[1] & 3u) != 3u || !process) {
                if (process) (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            int rc = process_spawn_cleanup_retry(process, registers[5]);
            (void)object_release(&process->object);
            registers[0] = rc == 0 ? PROSENJIT_SYSCALL_OK :
                (rc == -1 ? PROSENJIT_SYSCALL_EBADF :
                            PROSENJIT_SYSCALL_EAGAIN);
            return;
        }

        case PROSENJIT_SYS_PROCESS_EXIT: {
            struct pros_process *process = process_current_retain();
            if ((cpu_frame[1] & 3u) != 3u || !process) {
                if (process) (void)object_release(&process->object);
                registers[0] = PROSENJIT_SYSCALL_EPERM;
                return;
            }
            int rc = process_request_user_exit(process, (int32_t)registers[5]);
            (void)object_release(&process->object);
            registers[0] = rc == 0 ? PROSENJIT_SYSCALL_INTERNAL_BLOCK :
                (rc == -2 ? PROSENJIT_SYSCALL_EAGAIN :
                            PROSENJIT_SYSCALL_EBUSY);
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

        regs[0] = PROSENJIT_SYS_FILE_OPEN;
        syscall_dispatch(regs, frame);
        if (regs[0] != PROSENJIT_SYSCALL_EPERM) {
            process->syscall_policy = saved_policy;
            return -6;
        }
        regs[0] = PROSENJIT_SYS_FILE_READ;
        syscall_dispatch(regs, frame);
        if (regs[0] != PROSENJIT_SYSCALL_EPERM) {
            process->syscall_policy = saved_policy;
            return -7;
        }
        regs[0] = PROSENJIT_SYS_FILE_WRITE;
        syscall_dispatch(regs, frame);
        if (regs[0] != PROSENJIT_SYSCALL_EPERM) {
            process->syscall_policy = saved_policy;
            return -8;
        }

        regs[0] = PROSENJIT_SYS_DIR_OPEN;
        syscall_dispatch(regs, frame);
        if (regs[0] != PROSENJIT_SYSCALL_EPERM) {
            process->syscall_policy = saved_policy;
            return -9;
        }
        regs[0] = PROSENJIT_SYS_DIR_READ;
        syscall_dispatch(regs, frame);
        if (regs[0] != PROSENJIT_SYSCALL_EPERM) {
            process->syscall_policy = saved_policy;
            return -10;
        }

        /* The newly published RootFS chdir ABI must obey the same sandbox. */
        regs[0] = PROSENJIT_SYS_CHDIR;
        syscall_dispatch(regs, frame);
        if (regs[0] != PROSENJIT_SYSCALL_EPERM) {
            process->syscall_policy = saved_policy;
            return -5;
        }

        {
            static const uint64_t rooted_extension_syscalls[] = {
                PROSENJIT_SYS_FILE_SEEK,
                PROSENJIT_SYS_FILE_TRUNCATE,
                PROSENJIT_SYS_MKDIR,
                PROSENJIT_SYS_UNLINK,
                PROSENJIT_SYS_RMDIR
            };
            for (uint32_t i = 0u;
                 i < sizeof(rooted_extension_syscalls) /
                     sizeof(rooted_extension_syscalls[0]); ++i) {
                regs[0] = rooted_extension_syscalls[i];
                syscall_dispatch(regs, frame);
                if (regs[0] != PROSENJIT_SYSCALL_EPERM) {
                    process->syscall_policy = saved_policy;
                    return -11 - (int)i;
                }
            }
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
