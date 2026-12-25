#ifndef PROSENJIT_THREAD_H
#define PROSENJIT_THREAD_H

#include <stdint.h>
#include <stdatomic.h>
#include "process.h"
#include "user_segment_state.h"

enum pros_thread_owner_kind {
    PROS_THREAD_OWNER_PROCESS = 0,
    PROS_THREAD_OWNER_KERNEL = 1,
};

enum pros_thread_state {
    PROS_THREAD_NEW = 0,
    PROS_THREAD_READY = 1,
    PROS_THREAD_RUNNING = 2,
    PROS_THREAD_BLOCKED = 3,
    PROS_THREAD_DEAD = 4,
};

enum pros_interrupt_frame_kind {
    PROS_INTERRUPT_FRAME_NONE = 0,
    PROS_INTERRUPT_FRAME_KERNEL = 1,
    PROS_INTERRUPT_FRAME_USER = 2,
};

struct pros_cpu_context {
    uint64_t r15, r14, r13, r12;
    uint64_t rbx, rbp;
    uint64_t rsp, rip;
    uint64_t rflags;
};

/* Shared assembly prefix: 15 GPRs followed by the complete 64-bit IRETQ
 * tail. In 64-bit mode IRETQ always consumes RIP, CS, RFLAGS, RSP and SS,
 * including same-CPL returns. Timer IRQ vector/error words precede this
 * pointer and are not part of the saved thread frame.
 */
struct pros_interrupt_frame {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rip, cs, rflags;
    uint64_t user_rsp, user_ss; /* saved RSP/SS for both kernel and user returns */
};

_Static_assert(__builtin_offsetof(struct pros_interrupt_frame, rip) == 120,
               "interrupt GPR prefix ABI changed");
_Static_assert(__builtin_offsetof(struct pros_interrupt_frame, user_rsp) == 144,
               "64-bit IRETQ saved RSP offset changed");
_Static_assert(sizeof(struct pros_interrupt_frame) == 160,
               "64-bit IRETQ frame must always be 20 qwords");

struct pros_thread {
    uint64_t tid;
    struct pros_process *process;
    uint32_t owner_kind;
    _Atomic uint32_t state;
    uint32_t priority;
    uint64_t entry;
    struct pros_cpu_context context;
    /* Stored user FS/GS bases; not yet loaded into architectural MSRs. */
    struct pros_user_segment_state user_segments;
    struct pros_interrupt_frame *interrupt_frame;
    /* Stable per-thread backing for saved CPL3 and captured CPL0 IRET frames. */
    struct pros_interrupt_frame user_interrupt_frame_storage;
    struct pros_interrupt_frame kernel_interrupt_frame_storage;
    uint32_t interrupt_frame_kind;
    void *wait_channel;
    /*
     * Retained IPC object while registered as a waiter or while a wake is
     * outstanding and the resumed receive has not consumed its message.
     */
    struct pros_object *blocked_object;
    uint64_t blocked_syscall;
    /* State held while the owning process is security-quarantined. */
    uint32_t quarantine_saved_state;
    uint8_t quarantine_saved_valid;
    uint8_t ipc_wake_reserved;
    uint8_t quarantine_reserved[2];
    struct pros_thread *next;
    struct pros_thread *prev;
    struct pros_thread *registry_next;
    /* Owned supervisor-only kernel stack; released by process wait/reap. */
    void *kernel_stack_base;
    uint64_t kernel_stack_size;
    uint64_t kernel_stack_pages[4];
    uint32_t kernel_stack_slot;
    /*
     * Lifetime word: bit 63 seals the object against new references; the
     * low 32 bits count references. One reference belongs to the creator/
     * owning process until final reap. External users (for example IPC
     * waiter slots) must acquire/release references through the API below.
     */
    volatile uint64_t lifetime;
};

_Static_assert(__builtin_offsetof(struct pros_thread, context) +
               __builtin_offsetof(struct pros_cpu_context, rsp) == 88,
               "thread_context_switch assembly RSP offset changed");
_Static_assert(__builtin_offsetof(struct pros_thread, user_segments) == 112,
               "per-thread segment state placement changed");

#define PROS_THREAD_KERNEL_STACK_SIZE 16384u

int thread_manager_init(void);
int thread_init(struct pros_thread *thread, struct pros_process *process,
                uint64_t tid, uint64_t entry);
/* Create a supervisor-only thread with no process/address-space owner. */
int thread_init_kernel(struct pros_thread *thread, uint64_t tid, uint64_t entry);
/* Validate kernel-thread ownership, queue admission, and stack cleanup. */
int thread_kernel_selftest(void);
int thread_set_state(struct pros_thread *thread, uint32_t state);
/* Discard an explicitly identified synthetic first-run frame from a queued thread. */
int thread_reset_unstarted_ready_frame(struct pros_thread *thread,
                                       struct pros_interrupt_frame *expected_frame);
/* External lifetime references; get fails once final reap seals the object. */
int thread_reference_get(struct pros_thread *thread);
int thread_reference_put(struct pros_thread *thread);
uint32_t thread_reference_count(const struct pros_thread *thread);
int thread_process_is_current(const struct pros_process *process);
int thread_process_has_live(const struct pros_process *process);

#if defined(PROS_THREAD_TEST_HOOKS)
/* Host race fixture exercises the production thread registry ticket lock. */
int thread_test_publish_process_attachment(struct pros_process *process,
                                           struct pros_thread *thread,
                                           uint64_t tid);
int thread_test_remove_process_attachment(struct pros_thread *thread);
#endif
int thread_process_reapable(const struct pros_process *process);
int thread_terminate_process(struct pros_process *process);
int thread_reap_process(struct pros_process *process);
int thread_reap_kernel(struct pros_thread *thread);
uint32_t thread_state(const struct pros_thread *thread);
int thread_enqueue(struct pros_thread *thread);
struct pros_thread *thread_dequeue(void);
struct pros_thread *thread_current(void);
int thread_schedule(void);
int thread_schedule_preempt(void);
/* Called by switch assembly after it has moved to the incoming thread stack. */
void thread_schedule_release_outgoing(void);
int thread_block(void *wait_channel);
int thread_wake(struct pros_thread *thread);
/* Atomically quarantine/restore process threads and their run-queue ownership. */
int thread_process_quarantine(struct pros_process *process, int enable);
int thread_has_runnable(void);

/* Read-only scheduler population counters for observability. */
uint64_t thread_runnable_count(void);
uint64_t thread_blocked_count(void);
uint64_t thread_dead_count(void);

/* Save the current IRQ frame and select the next runnable thread frame. */
struct pros_interrupt_frame *thread_schedule_interrupt(
    struct pros_interrupt_frame *current_frame,
    enum pros_interrupt_frame_kind frame_kind);

/* Switches CPU execution from prev to next using their saved kernel stacks. */
void thread_context_switch(struct pros_thread *prev,
                           struct pros_thread *next);

#endif
