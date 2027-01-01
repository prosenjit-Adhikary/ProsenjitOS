#ifndef PROSENJIT_THREAD_H
#define PROSENJIT_THREAD_H

#include <stdint.h>
#include <stdatomic.h>
#include "process.h"
#include "user_segment_state.h"
#include "tlb_shootdown.h"

struct pros_cpu_local;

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

/* Shared assembly prefix: 15 GPRs followed by the CPU IRET tail.
 * CPL0 tail: RIP, CS, RFLAGS (18 qwords total).
 * CPL3 tail: RIP, CS, RFLAGS, user RSP, user SS (20 qwords total).
 * Timer IRQ synthetic vector/error words are before this pointer, not in it.
 */
struct pros_interrupt_frame {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rip, cs, rflags;
    uint64_t user_rsp, user_ss; /* valid only for PROS_INTERRUPT_FRAME_USER */
};

_Static_assert(__builtin_offsetof(struct pros_interrupt_frame, rip) == 120,
               "interrupt GPR prefix ABI changed");
_Static_assert(__builtin_offsetof(struct pros_interrupt_frame, user_rsp) == 144,
               "CPL3 user RSP offset changed");
_Static_assert(sizeof(struct pros_interrupt_frame) == 160,
               "maximum CPL3 interrupt frame must be 20 qwords");

struct pros_thread {
    uint64_t tid;
    _Atomic(struct pros_process *) process;
    uint32_t owner_kind;
    _Atomic uint32_t state;
    uint32_t priority;
    uint64_t entry;
    struct pros_cpu_context context;
    struct pros_interrupt_frame *interrupt_frame;
    /* Stable per-thread backing for a saved CPL3 IRET frame. */
    struct pros_interrupt_frame user_interrupt_frame_storage;
    uint32_t interrupt_frame_kind;
    _Atomic(void *) wait_channel;
    /* Holds the IPC channel through wakeup until receive retry or teardown. */
    struct pros_object *blocked_object;
    uint64_t blocked_syscall;
    struct pros_thread *next;
    struct pros_thread *prev;
    struct pros_thread *registry_next;
    /* Owned supervisor-only kernel stack; released by process wait/reap. */
    void *kernel_stack_base;
    uint64_t kernel_stack_size;
    uint64_t kernel_stack_pages[4];
    uint32_t kernel_stack_slot;
    /* Per-page teardown progress; physical frames stay owned until all TLB ACKs. */
    uint32_t kernel_stack_unmapped_mask;
    struct pros_tlb_shootdown_ticket kernel_stack_tlb_ticket;
    /* User FS_BASE/GS_BASE state is saved/restored with scheduler switches. */
    struct pros_user_segment_state user_segments;
    /* Zero permits any CPU; otherwise bit N pins scheduling to logical CPU N. */
    uint64_t cpu_affinity_mask;
};

_Static_assert(
    __builtin_offsetof(struct pros_thread, context) +
        __builtin_offsetof(struct pros_cpu_context, rsp) == 88,
    "thread_context_switch saved RSP ABI offset changed");
_Static_assert(__builtin_offsetof(struct pros_thread, kernel_stack_base) == 336,
               "thread_start_trampoline kernel stack base ABI offset changed");
_Static_assert(__builtin_offsetof(struct pros_thread, kernel_stack_size) == 344,
               "thread_start_trampoline kernel stack size ABI offset changed");

#define PROS_THREAD_KERNEL_STACK_SIZE 16384u

int thread_manager_init(void);
int thread_init(struct pros_thread *thread, struct pros_process *process,
                uint64_t tid, uint64_t entry);
/* Consume one-shot init authorization and seed a privilege-correct CPL3 IRET frame. */
int thread_init_user(struct pros_thread *thread, struct pros_process *process,
                     uint64_t tid);
/* Create a supervisor-only thread with no process/address-space owner. */
int thread_init_kernel(struct pros_thread *thread, uint64_t tid, uint64_t entry);
/* Validate kernel-thread ownership, queue admission, and stack cleanup. */
int thread_kernel_selftest(void);
int thread_set_state(struct pros_thread *thread, uint32_t state);
int thread_process_is_current(const struct pros_process *process);
int thread_process_has_live(const struct pros_process *process);
int thread_process_reapable(const struct pros_process *process);
/* True only for a registered current process thread with a saved CPL3 frame. */
int thread_cpu_has_user_process_current(const struct pros_cpu_local *cpu);
int thread_terminate_process(struct pros_process *process);
int thread_reap_process(struct pros_process *process);
int thread_reap_kernel(struct pros_thread *thread);
uint32_t thread_state(const struct pros_thread *thread);
int thread_enqueue(struct pros_thread *thread);
/* Publish a CPU-pinned bootstrap task ahead of ordinary runnable work. */
int thread_enqueue_first(struct pros_thread *thread);
int thread_is_queued(const struct pros_thread *thread);
/* Retire the bootstrap context and idle until an interrupt schedules a task. */
__attribute__((noreturn)) void thread_scheduler_idle(void);
/* Unpinned compatibility dequeue; only valid during single-CPU bootstrap. */
struct pros_thread *thread_dequeue(void);
struct pros_thread *thread_current(void);
/* Gate a CPL3 syscall IRET against the scheduler's process-admission predicate. */
int thread_current_user_return_allowed(void);
/* Park instead of falling through to an ineligible CPL3 frame after a failed switch. */
void thread_park_current_if_user_return_denied(void);
#if defined(PROSENJIT_TEST_BOOT)
/* One-shot N-17 fault injection: fail after a remote TLB generation is published. */
void thread_test_fail_next_stack_tlb_wait(void);
#endif
int thread_schedule(void);
int thread_schedule_preempt(void);
int thread_block(void *wait_channel);
int thread_wake(struct pros_thread *thread);
int thread_has_runnable(void);

/* Read-only scheduler population counters for observability. */
uint64_t thread_runnable_count(void);
uint64_t thread_blocked_count(void);
uint64_t thread_dead_count(void);
/* Count real interrupt-scheduler switches between two CPL3 threads of one process. */
uint64_t thread_user_user_handoff_count(void);
/* Publish a process-scoped, user-mapped counter for real CPL3->CPL3 handoffs. */
int thread_set_user_handoff_probe(struct pros_process *process,
                                  volatile uint64_t *counter);

/* Save the current IRQ frame and select the next runnable thread frame. */
struct pros_interrupt_frame *thread_schedule_interrupt(
    struct pros_interrupt_frame *current_frame,
    enum pros_interrupt_frame_kind frame_kind);
/* IDT-only variant: pins the outgoing thread until the IRET stack switch. */
struct pros_interrupt_frame *thread_schedule_interrupt_deferred(
    struct pros_interrupt_frame *current_frame,
    enum pros_interrupt_frame_kind frame_kind);
void thread_finish_switch(void);
uint64_t thread_switch_completion_stack_top(void);

/* Switches CPU execution from prev to next using their saved kernel stacks. */
void thread_context_switch(struct pros_thread *prev,
                           struct pros_thread *next);

#endif
