#include "syscall.h"
#include "address_space.h"
#include "paging.h"
#include "prosenjit.h"
#include "process.h"
#include "thread.h"
#include "intent.h"
#include "ipc.h"
#include "usercopy.h"
#include "heap.h"
#include "vfs.h"
#include "input.h"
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

/*
 * A woken IPC receiver owns one continuation reference until it reacquires
 * the same channel through its capability. Clear the thread field only after
 * a successful release; on failure preserve the pin so termination preflight
 * can reject the damaged ownership state instead of silently losing it.
 */
static int syscall_release_ipc_resume_pin(struct pros_thread *thread,
                                          struct pros_object *pin) {
    if (!thread || !pin || thread->blocked_object != pin ||
        thread->wait_channel || thread->blocked_syscall != 0u ||
        pin->type != PROS_OBJECT_IPC)
        return -1;

    thread->blocked_object = 0;
    if (object_release(pin) != 0) {
        thread->blocked_object = pin;
        return -1;
    }
    return 0;
}

/*
 * EALREADY means the channel already contains a message, so no waiter edge
 * was published. Transfer the retained channel reference back to the receive
 * loop and clear only the matching continuation metadata.
 */
static int syscall_take_ipc_retry_pin(struct pros_thread *thread,
                                     struct pros_object **object) {
    if (!thread || !object || *object || !thread->blocked_object ||
        thread->blocked_object->type != PROS_OBJECT_IPC ||
        thread->wait_channel ||
        thread->blocked_syscall != PROSENJIT_SYS_IPC_RECEIVE)
        return -1;
    *object = thread->blocked_object;
    thread->blocked_object = 0;
    thread->blocked_syscall = 0u;
    return 0;
}

#define PROS_SYSCALL_FILE_READ_MAX 4096u

#define PROS_SYSCALL_INPUT_READ_MAX PROSENJIT_INPUT_READ_MAX

/*
 * Read the shared native input stream into a bounded kernel staging buffer
 * before copying to userspace. Range validation precedes queue consumption;
 * current address-space policy has no concurrent userspace unmap syscall.
 */
static uint64_t syscall_input_read(struct pros_process *process,
                                   uint64_t user_buffer,
                                   uint64_t requested)
{
    struct pros_input_event events[PROS_SYSCALL_INPUT_READ_MAX];
    uint32_t count = 0u;
    uint64_t bytes;
    int rc;

    if (!process)
        return PROSENJIT_SYSCALL_EPERM;
    /* Input is a shared, privacy-sensitive device stream: require an
     * explicit per-process READ grant before even checking queue state. */
    if (pros_input_check_read_access(process->pid) != PROS_INPUT_OK)
        return PROSENJIT_SYSCALL_EPERM;
    if (requested == 0u || requested > PROS_SYSCALL_INPUT_READ_MAX)
        return PROSENJIT_SYSCALL_EBADF;
    bytes = requested * sizeof(events[0]);
    if (address_space_validate_user_range(&process->address_space,
                                          user_buffer, bytes, 1) != 0)
        return PROSENJIT_SYSCALL_EBADF;

    rc = pros_input_read_begin(events, (uint32_t)requested, &count);
    if (rc == PROS_INPUT_ENOENT)
        return 0u;
    if (rc != PROS_INPUT_OK || count == 0u ||
        count > PROS_SYSCALL_INPUT_READ_MAX)
        return PROSENJIT_SYSCALL_EBADF;
    if (copy_to_user(&process->address_space, user_buffer, events,
                     (uint64_t)count * sizeof(events[0])) != 0) {
        /* Abort leaves every event queued for a later successful read. */
        pros_input_read_abort();
        return PROSENJIT_SYSCALL_EBADF;
    }
    if (pros_input_read_commit(count) != PROS_INPUT_OK) {
        pros_input_read_abort();
        return PROSENJIT_SYSCALL_EBADF;
    }
    return count;
}


struct syscall_file_object {
    struct pros_object object;
    struct pros_vfs_file file;
    /* Serialize read/copy/rollback as one logical operation per open handle. */
    uint8_t read_busy;
};

static void syscall_file_destroy(struct pros_object *object) {
    struct syscall_file_object *file =
        (struct syscall_file_object *)object;
    /*
     * A provider close failure leaves the allocation intact rather than
     * freeing storage that the provider may still reference. The object is
     * already unreachable, so this is a fail-safe leak, not a use-after-free.
     */
    if (vfs_file_close(&file->file) == PROS_VFS_OK)
        kfree(file);
}

static int syscall_copy_user_path(struct pros_process *process,
                                  uint64_t user_path,
                                  char path[PROS_VFS_PATH_MAX + 1u]) {
    if (!process || user_path == 0u)
        return -1;
    for (uint32_t i = 0u; i <= PROS_VFS_PATH_MAX; ++i) {
        uint8_t byte = 0u;
        if (user_path > UINT64_MAX - i ||
            copy_from_user(&process->address_space, &byte,
                           user_path + i, sizeof(byte)) != 0)
            return -1;
        path[i] = (char)byte;
        if (byte == 0u)
            return i == 0u ? -1 : 0;
    }
    return -1;
}

static uint64_t syscall_file_open(struct pros_process *process,
                                  uint64_t user_path) {
    char path[PROS_VFS_PATH_MAX + 1u];
    struct syscall_file_object *file;
    uint64_t handle = PROSENJIT_HANDLE_INVALID;
    struct pros_intent intent;
    struct pros_thread *thread = thread_current();
    uint64_t reason = PROS_REASON_NONE;
    uint64_t tid = thread ? thread->tid : 0u;

    if (!process || syscall_copy_user_path(process, user_path, path) != 0)
        return PROSENJIT_SYSCALL_EBADF;

    file = (struct syscall_file_object *)kmalloc(sizeof(*file));
    if (!file)
        return PROSENJIT_SYSCALL_EPERM;
    for (uint64_t i = 0u; i < sizeof(*file); ++i)
        ((uint8_t *)file)[i] = 0u;

    if (process_vfs_file_open(process, path, PROS_VFS_O_READ,
                              &file->file) != PROS_VFS_OK) {
        kfree(file);
        return PROSENJIT_SYSCALL_EPERM;
    }

    object_init(&file->object, PROS_OBJECT_FILE);
    if (object_set_destructor(&file->object, syscall_file_destroy) != 0) {
        (void)vfs_file_close(&file->file);
        kfree(file);
        return PROSENJIT_SYSCALL_EPERM;
    }
    if (process_grant_handle(process, &file->object,
                             PROSENJIT_CAP_READ | PROSENJIT_CAP_DUPLICATE,
                             &handle) != 0) {
        (void)object_release(&file->object);
        return PROSENJIT_SYSCALL_EPERM;
    }
    /* The handle now owns the only remaining reference. */
    (void)object_release(&file->object);

    if (security_make_intent(&intent, PROS_INTENT_READ, PROS_OBJECT_FILE,
                             handle, PROSENJIT_CAP_READ) != 0 ||
        security_authorize(process, &intent, tid, &reason) !=
            PROS_DECISION_ALLOW) {
        (void)process_close_handle(process, handle);
        return PROSENJIT_SYSCALL_EPERM;
    }
    return handle;
}

static uint64_t syscall_file_read(struct pros_process *process,uint64_t handle,uint64_t user_buffer,uint64_t requested) {
    uint8_t bounce[PROS_SYSCALL_FILE_READ_MAX]; uint32_t bytes_read=0u;
    struct pros_object *object=0; struct syscall_file_object *file;
    struct pros_intent intent; struct pros_thread *thread=thread_current();
    uint64_t reason=PROS_REASON_NONE,tid=thread?thread->tid:0u; int rc;
    if (!process || requested>PROS_SYSCALL_FILE_READ_MAX ||
        (requested!=0u && address_space_validate_user_range(&process->address_space,user_buffer,requested,1)!=0) ||
        process_check_handle(process,handle,PROSENJIT_CAP_READ,PROS_OBJECT_FILE)!=0) return PROSENJIT_SYSCALL_EBADF;
    if (security_make_intent(&intent,PROS_INTENT_READ,PROS_OBJECT_FILE,handle,PROSENJIT_CAP_READ)!=0 ||
        security_authorize(process,&intent,tid,&reason)!=PROS_DECISION_ALLOW) return PROSENJIT_SYSCALL_EPERM;
    if (handle_acquire(&process->handles,handle,PROSENJIT_CAP_READ,PROS_OBJECT_FILE,&object,0)!=0) return PROSENJIT_SYSCALL_EBADF;
    file=(struct syscall_file_object *)object;
    if (requested==0u) { (void)object_release(object); return 0u; }

    /*
     * Keep the VFS cursor stable across the provider read and user copy. If
     * copy_to_user rejects the destination, restore the original cursor before
     * another syscall can read from this same open-file description.
     */
    if (__atomic_test_and_set(&file->read_busy, __ATOMIC_ACQUIRE)) {
        (void)object_release(object);
        return PROSENJIT_SYSCALL_EPERM;
    }
    uint64_t original_position = file->file.position;
    rc=vfs_file_read(&file->file,bounce,(uint32_t)requested,&bytes_read);
    if (rc==PROS_VFS_OK &&
        copy_to_user(&process->address_space,user_buffer,bounce,bytes_read)!=0) {
        rc = vfs_file_seek(&file->file, original_position);
        if (rc != PROS_VFS_OK)
            syscall_serial_write("ProsenjitOS: FILE_READ failed to restore cursor after user-copy fault\\n");
        rc = PROS_VFS_EIO;
    }
    __atomic_clear(&file->read_busy, __ATOMIC_RELEASE);
    (void)object_release(object);
    return rc==PROS_VFS_OK?(uint64_t)bytes_read:PROSENJIT_SYSCALL_EBADF;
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


        case PROSENJIT_SYS_FILE_OPEN: {
            struct pros_process *process = process_current();
            registers[0] = process
                ? syscall_file_open(process, registers[5])
                : PROSENJIT_SYSCALL_EPERM;
            return;
        }

        case PROSENJIT_SYS_FILE_READ: {
            struct pros_process *process = process_current();
            registers[0] = process
                ? syscall_file_read(process, registers[5], registers[4],
                                    registers[3])
                : PROSENJIT_SYSCALL_EPERM;
            return;
        }

        case PROSENJIT_SYS_INPUT_READ: {
            struct pros_process *process = process_current();
            registers[0] = process
                ? syscall_input_read(process, registers[5], registers[4])
                : PROSENJIT_SYSCALL_EPERM;
            return;
        }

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
                syscall_serial_write("ProsenjitOS: CLOSE rejected with EBADF (invalid/stale handle)=");
                syscall_serial_hex64(handle);
                syscall_serial_write("\n");
                registers[0] = PROSENJIT_SYSCALL_EBADF;
                return;
            }
            registers[0] = PROSENJIT_SYSCALL_OK;
            return;
        }

        case PROSENJIT_SYS_IPC_SEND: {
            struct pros_process *process=process_current();
            uint64_t handle=registers[5],buffer=registers[4],length=registers[3];
            struct pros_thread *current=thread_current();
            uint64_t tid=current?current->tid:0,reason=PROS_REASON_NONE;
            struct pros_intent intent; struct pros_object *object=0; uint16_t object_type=PROS_OBJECT_NONE;
            if (!process || length>PROSENJIT_IPC_MESSAGE_MAX ||
                address_space_validate_user_range(&process->address_space,buffer,length?length:1,0)!=0 ||
                process_handle_type(process,handle,&object_type)!=0 || object_type!=PROS_OBJECT_IPC ||
                security_make_intent(&intent,PROS_INTENT_WRITE,PROS_OBJECT_IPC,handle,PROSENJIT_CAP_WRITE)!=0 ||
                security_authorize(process,&intent,tid,&reason)!=PROS_DECISION_ALLOW ||
                handle_acquire(&process->handles,handle,PROSENJIT_CAP_WRITE,PROS_OBJECT_IPC,&object,0)!=0) {
                registers[0]=PROSENJIT_SYSCALL_EPERM; return;
            }
            uint8_t message[PROSENJIT_IPC_MESSAGE_MAX];
            if (length!=0 && copy_from_user(&process->address_space,message,buffer,length)!=0) {
                (void)object_release(object); registers[0]=PROSENJIT_SYSCALL_EBADF; return;
            }
            int rc=ipc_channel_send((struct pros_ipc_channel *)object,message,(uint32_t)length);
            (void)object_release(object);
            registers[0]=(rc==PROSENJIT_IPC_OK)?PROSENJIT_SYSCALL_OK:
                (rc==PROSENJIT_IPC_EFULL?PROSENJIT_SYSCALL_EPERM:PROSENJIT_SYSCALL_EBADF);
            return;
        }

        case PROSENJIT_SYS_IPC_RECEIVE: {
            struct pros_process *process=process_current();
            uint64_t handle=registers[5],buffer=registers[4],capacity=registers[3],length_out=registers[2];
            struct pros_thread *current=thread_current();
            uint64_t tid=current?current->tid:0,reason=PROS_REASON_NONE;
            struct pros_intent intent; struct pros_object *object=0; uint16_t object_type=PROS_OBJECT_NONE;
            /*
             * A blocked receiver retains its channel until this continuation
             * reacquires the caller's capability. Keep that pin during lookup:
             * dropping it first could destroy the channel in the interval
             * before handle_acquire(), if another thread closed the last handle.
             */
            struct pros_object *resume_pin = current ? current->blocked_object : 0;
            if (resume_pin &&
                (resume_pin->type != PROS_OBJECT_IPC ||
                 current->wait_channel || current->blocked_syscall != 0u)) {
                /* Preserve inconsistent ownership for fail-closed teardown. */
                registers[0]=PROSENJIT_SYSCALL_EPERM; return;
            }
            if (!process || capacity>PROSENJIT_IPC_MESSAGE_MAX || capacity==0 ||
                address_space_validate_user_range(&process->address_space,buffer,capacity,1)!=0 ||
                address_space_validate_user_range(&process->address_space,length_out,sizeof(uint32_t),1)!=0 ||
                process_handle_type(process,handle,&object_type)!=0 || object_type!=PROS_OBJECT_IPC ||
                security_make_intent(&intent,PROS_INTENT_READ,PROS_OBJECT_IPC,handle,PROSENJIT_CAP_READ)!=0 ||
                security_authorize(process,&intent,tid,&reason)!=PROS_DECISION_ALLOW ||
                handle_acquire(&process->handles,handle,PROSENJIT_CAP_READ,PROS_OBJECT_IPC,&object,0)!=0) {
                if (resume_pin)
                    (void)syscall_release_ipc_resume_pin(current, resume_pin);
                registers[0]=PROSENJIT_SYSCALL_EPERM; return;
            }
            if (resume_pin) {
                /*
                 * The numeric handle must still resolve to the exact channel
                 * that originally blocked this thread. A different object
                 * indicates a stale/corrupt continuation, not a valid retry.
                 */
                if (resume_pin != object) {
                    (void)object_release(object);
                    (void)syscall_release_ipc_resume_pin(current, resume_pin);
                    registers[0]=PROSENJIT_SYSCALL_EPERM; return;
                }
                if (syscall_release_ipc_resume_pin(current, resume_pin) != 0) {
                    (void)object_release(object);
                    registers[0]=PROSENJIT_SYSCALL_EPERM; return;
                }
            }
            uint8_t message[PROSENJIT_IPC_MESSAGE_MAX]; uint32_t received=0;
            for (;;) {
                int rc=ipc_channel_receive((struct pros_ipc_channel *)object,message,(uint32_t)capacity,&received);
                if (rc==PROSENJIT_IPC_EEMPTY) {
                    if (!current || !thread_has_runnable()) { (void)object_release(object); registers[0]=PROSENJIT_SYSCALL_EPERM; return; }
                    current->interrupt_frame=0; current->interrupt_frame_kind=PROS_INTERRUPT_FRAME_NONE;
                    current->blocked_syscall=PROSENJIT_SYS_IPC_RECEIVE;
                    current->blocked_object=object; object=0;
                    int wait_rc=ipc_channel_wait((struct pros_ipc_channel *)current->blocked_object,current);
                    if (wait_rc==PROSENJIT_IPC_EALREADY) {
                        if (syscall_take_ipc_retry_pin(current, &object) != 0) {
                            registers[0]=PROSENJIT_SYSCALL_EPERM; return;
                        }
                        continue;
                    }
                    if (wait_rc!=PROSENJIT_IPC_OK) {
                        current->blocked_syscall=0;
                        if (syscall_release_ipc_resume_pin(
                                current, current->blocked_object) != 0) {
                            registers[0]=PROSENJIT_SYSCALL_EPERM; return;
                        }
                        registers[0]=PROSENJIT_SYSCALL_EPERM; return;
                    }
                    registers[0]=PROSENJIT_SYSCALL_INTERNAL_BLOCK; return;
                }
                if (rc!=PROSENJIT_IPC_OK) {
                    (void)object_release(object);
                    registers[0]=(rc==PROSENJIT_IPC_EMSGSIZE)?PROSENJIT_SYSCALL_EPERM:PROSENJIT_SYSCALL_EBADF; return;
                }
                if ((received!=0 && copy_to_user(&process->address_space,buffer,message,received)!=0) ||
                    copy_to_user(&process->address_space,length_out,&received,sizeof(received))!=0) {
                    (void)object_release(object); registers[0]=PROSENJIT_SYSCALL_EBADF; return;
                }
                (void)object_release(object); registers[0]=received; return;
            }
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

    /*
     * The IPC receive retry must retain its continuation pin if releasing
     * that reference fails. Also reject a stale waiter/syscall marker rather
     * than erasing ownership that no longer matches the post-wake state.
     */
    struct pros_thread resume_pin_probe = {0};
    struct pros_object resume_pin_object;
    object_init(&resume_pin_object, PROS_OBJECT_IPC);
    if (object_retain(&resume_pin_object) != 0)
        return -10;
    resume_pin_probe.blocked_object = &resume_pin_object;
    if (syscall_release_ipc_resume_pin(&resume_pin_probe,
                                       &resume_pin_object) != 0 ||
        resume_pin_probe.blocked_object != 0 ||
        __atomic_load_n(&resume_pin_object.refcount, __ATOMIC_ACQUIRE) != 1u)
        return -10;

    object_init(&resume_pin_object, PROS_OBJECT_IPC);
    /* Preserve the IPC type while simulating a corrupted zero reference count. */
    __atomic_store_n(&resume_pin_object.refcount, 0u, __ATOMIC_RELEASE);
    resume_pin_probe.blocked_object = &resume_pin_object;
    if (syscall_release_ipc_resume_pin(&resume_pin_probe,
                                       &resume_pin_object) == 0 ||
        resume_pin_probe.blocked_object != &resume_pin_object)
        return -10;
    resume_pin_probe.blocked_object = 0;

    object_init(&resume_pin_object, PROS_OBJECT_IPC);
    resume_pin_probe.blocked_object = &resume_pin_object;
    resume_pin_probe.blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;
    if (syscall_release_ipc_resume_pin(&resume_pin_probe,
                                       &resume_pin_object) == 0 ||
        resume_pin_probe.blocked_object != &resume_pin_object ||
        __atomic_load_n(&resume_pin_object.refcount, __ATOMIC_ACQUIRE) != 1u)
        return -10;

    /*
     * EALREADY has no registered waiter: reclaim the retained channel pin
     * and clear only the matching retry metadata before receiving again.
     */
    struct pros_thread retry_pin_probe = {0};
    struct pros_object retry_pin_object;
    struct pros_object *retry_pin_out = 0;
    object_init(&retry_pin_object, PROS_OBJECT_IPC);
    retry_pin_probe.blocked_object = &retry_pin_object;
    retry_pin_probe.blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;
    if (syscall_take_ipc_retry_pin(&retry_pin_probe, &retry_pin_out) != 0 ||
        retry_pin_out != &retry_pin_object ||
        retry_pin_probe.blocked_object != 0 ||
        retry_pin_probe.blocked_syscall != 0u ||
        retry_pin_probe.wait_channel != 0)
        return -12;

    /* A malformed waiter edge must remain intact and fail closed. */
    retry_pin_out = 0;
    retry_pin_probe.blocked_object = &retry_pin_object;
    retry_pin_probe.blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;
    retry_pin_probe.wait_channel = &retry_pin_probe;
    if (syscall_take_ipc_retry_pin(&retry_pin_probe, &retry_pin_out) == 0 ||
        retry_pin_out != 0 ||
        retry_pin_probe.blocked_object != &retry_pin_object ||
        retry_pin_probe.blocked_syscall != PROSENJIT_SYS_IPC_RECEIVE ||
        retry_pin_probe.wait_channel != &retry_pin_probe)
        return -12;

    /*
     * Exercise the FILE ABI's fail-closed argument boundaries without
     * requiring a mounted process root or consuming any VFS state. The
     * initial process is not yet a userspace-running process at this point,
     * so these checks intentionally cover malformed/null inputs only.
     */
    if (syscall_file_open(0, 0) != PROSENJIT_SYSCALL_EBADF)
        return -5;
    if (syscall_file_open(process, 0) != PROSENJIT_SYSCALL_EBADF)
        return -6;
    if (syscall_file_read(0, PROSENJIT_HANDLE_INVALID, 0, 0) !=
            PROSENJIT_SYSCALL_EBADF)
        return -7;
    if (syscall_file_read(process, PROSENJIT_HANDLE_INVALID, 0,
                          PROS_SYSCALL_FILE_READ_MAX + 1u) !=
            PROSENJIT_SYSCALL_EBADF)
        return -8;
    if (syscall_file_read(process, PROSENJIT_HANDLE_INVALID, 0, 0) !=
            PROSENJIT_SYSCALL_EBADF)
        return -9;

    /*
     * No process is granted access to the shared input device during boot.
     * The authorization gate therefore precedes argument/range validation:
     * every probe here must fail closed with EPERM.
     */
    if (syscall_input_read(0, 0u, 1u) != PROSENJIT_SYSCALL_EPERM ||
        syscall_input_read(process, 0u, 0u) != PROSENJIT_SYSCALL_EPERM ||
        syscall_input_read(process, 0u,
                           PROS_SYSCALL_INPUT_READ_MAX + 1u) !=
            PROSENJIT_SYSCALL_EPERM ||
        syscall_input_read(process, 0u, 1u) != PROSENJIT_SYSCALL_EPERM)
        return -11;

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
