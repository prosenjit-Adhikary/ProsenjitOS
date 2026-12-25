#ifndef PROSENJIT_THREAD_H
#define PROSENJIT_THREAD_H

#include <stdint.h>
#include "process.h"

struct pros_ipc_channel;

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

/* Shared assembly prefix: 15 GPRs followed by the complete long-mode IRET tail.
 * In 64-bit mode the CPU always saves and IRETQ always restores SS:RSP,
 * including same-CPL kernel interrupts/returns: 20 qwords total.
 * Timer IRQ synthetic vector/error words are before this pointer, not in it.
 */
struct pros_interrupt_frame {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rip, cs, rflags;
    uint64_t user_rsp, user_ss; /* saved SS:RSP; present for KERNEL and USER frames */
};

_Static_assert(__builtin_offsetof(struct pros_interrupt_frame, rip) == 120,
               "interrupt GPR prefix ABI changed");
_Static_assert(__builtin_offsetof(struct pros_interrupt_frame, user_rsp) == 144,
               "long-mode saved RSP offset changed");
_Static_assert(sizeof(struct pros_interrupt_frame) == 160,
               "long-mode interrupt frame must be 20 qwords");

#define PROS_THREAD_WAIT_OBJECTS_MAX 4u

enum pros_wait_mode {
    PROS_WAIT_MODE_ANY = 0,
    PROS_WAIT_MODE_ALL = 1,
};

/*
 * Per-thread wait transaction. Object-specific waiter queues still own the
 * retained references; this descriptor records the complete registration set
 * and its completion outcome. The fixed bound keeps registration allocation-
 * free and makes teardown validation deterministic.
 */
struct pros_wait_registration_entry {
    void *object;
    uint32_t kind;
    uint8_t owns_reference;
    uint8_t reserved[3];
};

struct pros_wait_registration {
    struct pros_wait_registration_entry entries[PROS_THREAD_WAIT_OBJECTS_MAX];
    uint32_t entry_count;
    uint32_t mode;
    uint32_t winner_index;
    uint32_t completed;
    uint64_t result;
};

struct pros_thread {
    uint64_t tid;
    struct pros_process *process;
    uint32_t owner_kind;
    uint32_t state;
    uint32_t priority;
    uint64_t entry;
    struct pros_cpu_context context;
    struct pros_interrupt_frame *interrupt_frame;
    /* Stable per-thread backing for a saved CPL3 IRET frame. */
    struct pros_interrupt_frame user_interrupt_frame_storage;
    uint32_t interrupt_frame_kind;
    /* Exact CPL0 idle continuation that trusted kernel code marked safe to reap. */
    uint64_t termination_safe_rip;
    void *wait_channel;
    uint32_t wait_kind;
    uint64_t blocked_syscall;
    uint64_t blocked_syscall_result;
    uint32_t blocked_syscall_resume;
    /* Zero means an infinite wait; otherwise an absolute PIT deadline. */
    uint64_t wait_deadline_tick;
    struct pros_wait_registration wait_registration;
    struct pros_thread *next;
    struct pros_thread *prev;
    struct pros_thread *registry_next;
    /* Owned supervisor-only kernel stack; released by process wait/reap. */
    void *kernel_stack_base;
    uint64_t kernel_stack_size;
    uint64_t kernel_stack_pages[4];
    uint32_t kernel_stack_slot;
    /*
     * A receive reservation transfers the IPC operation reference into the
     * owning thread until commit/cancel or process termination. User-page pins
     * are stored here so termination can release them before address-space
     * teardown.
     */
    struct pros_ipc_channel *ipc_receive_channel;
    uint64_t ipc_receive_token;
    struct pros_usercopy_pin ipc_receive_buffer_pin;
    struct pros_usercopy_pin ipc_receive_length_pin;
};

_Static_assert(__builtin_offsetof(struct pros_thread, context) +
                   __builtin_offsetof(struct pros_cpu_context, rsp) == 88,
               "thread_context_switch saved RSP offset changed");

#define PROS_THREAD_KERNEL_STACK_SIZE 16384u

int thread_manager_init(void);
/* Tear down every temporary scheduler object after process_selftest(). */
int thread_manager_selftest_reset(void);
int thread_init(struct pros_thread *thread, struct pros_process *process,
                uint64_t tid, uint64_t entry);
/* Create a supervisor-only thread with no process/address-space owner. */
int thread_init_kernel(struct pros_thread *thread, uint64_t tid, uint64_t entry);
int thread_build_initial_user_frame(struct pros_thread *thread,
                                    uint64_t entry,
                                    uint64_t user_stack_top,
                                    uint64_t initial_arg0);
/* One-shot allocator failure hook used only by the kernel spawn regression. */
void thread_test_fail_kernel_stack_allocation_once(void);
/* Test-only count of currently allocated kernel stack slots. */
uint32_t thread_test_stack_slots_in_use(void);
void thread_test_fail_enqueue_once(void);
/* Validate kernel-thread ownership, queue admission, and stack cleanup. */
int thread_kernel_selftest(void);
int thread_set_state(struct pros_thread *thread, uint32_t state);
int thread_process_is_current(const struct pros_process *process);
int thread_process_has_live(const struct pros_process *process);
int thread_process_reapable(const struct pros_process *process);
int thread_process_termination_preflight(struct pros_process *process);
int thread_mark_current_termination_safe(uint64_t safe_rip);
int thread_terminate_process(struct pros_process *process);
int thread_reap_process(struct pros_process *process);
int thread_reap_kernel(struct pros_thread *thread);
uint32_t thread_state(const struct pros_thread *thread);
int thread_is_queued(const struct pros_thread *thread);
int thread_remove_queued(struct pros_thread *thread);
/* Remove all READY run-queue entries owned by a process, preserving READY. */
uint32_t thread_process_remove_queued(struct pros_process *process);
int thread_enqueue(struct pros_thread *thread);
struct pros_thread *thread_dequeue(void);
struct pros_thread *thread_current(void);
int thread_schedule(void);
int thread_schedule_preempt(void);
enum pros_thread_wait_kind {
    PROS_THREAD_WAIT_NONE = 0,
    PROS_THREAD_WAIT_IPC = 1,
    PROS_THREAD_WAIT_EVENT = 2
};
int thread_wait_registration_matches(const struct pros_thread *thread,
                                      const void *object, uint32_t kind);
int thread_block(void *wait_channel);
int thread_block_kind(void *wait_channel, enum pros_thread_wait_kind kind);
int thread_wake(struct pros_thread *thread);
/* Complete a blocked syscall without replaying its INT 0x80 instruction. */
int thread_wake_complete(struct pros_thread *thread, uint64_t result);
/* Shared PIT/scheduler deadline worker for all typed wait registrations. */
void thread_wait_timeout_tick(void);
/* Monotonic diagnostics for timeout completion, retry and invalid registration. */
uint64_t thread_wait_timeout_completed_count(void);
uint64_t thread_wait_timeout_retry_count(void);
uint64_t thread_wait_timeout_invalid_count(void);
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
