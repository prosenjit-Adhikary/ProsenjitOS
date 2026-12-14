#ifndef PROSENJIT_THREAD_H
#define PROSENJIT_THREAD_H

#include <stdint.h>
#include "process.h"
#include "wait_completion.h"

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

/*
 * Authoritative saved-continuation class. This is deliberately distinct from
 * interrupt_frame_kind, which describes only the privilege/selector class of
 * an IRET frame. The scheduler restore-path integration is staged separately.
 */
enum pros_thread_continuation_kind {
    PROS_THREAD_CONTINUATION_NONE = 0,
    PROS_THREAD_CONTINUATION_FIRST_RUN_COOPERATIVE = 1,
    PROS_THREAD_CONTINUATION_FIRST_RUN_IRET = 2,
    PROS_THREAD_CONTINUATION_COOPERATIVE = 3,
    PROS_THREAD_CONTINUATION_INTERRUPT_FRAME = 4,
};

/*
 * A wait-channel pointer is never self-describing. Keep its owner type beside
 * it so scheduler retry and teardown cannot reinterpret an EVENT registration
 * as an IPC channel (or vice versa). IPC and EVENT are typed production
 * backends; their owner callbacks validate queue membership and lifetime.
 */
enum pros_thread_wait_kind {
    PROS_THREAD_WAIT_NONE = 0,
    PROS_THREAD_WAIT_IPC = 1,
    PROS_THREAD_WAIT_EVENT = 2,
    /* Internal typed owner link for finite coordinated wait deadlines. */
    PROS_THREAD_WAIT_DEADLINE = 3,
    PROS_THREAD_WAIT_PROCESS = 4,
    PROS_THREAD_WAIT_THREAD = 5,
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

struct pros_thread;
#define PROS_THREAD_WAITERS_MAX 32u
struct pros_thread_wait_ops {
    int (*validate)(struct pros_thread *thread, void *owner);
    int (*preflight_cancel)(struct pros_thread *thread, void *owner);
    int (*retry)(struct pros_thread *thread, void *owner);
    int (*cancel)(struct pros_thread *thread, void *owner);
};

struct pros_thread {
    uint64_t tid;
    struct pros_process *process;
    uint32_t owner_kind;
    uint32_t state;
    uint32_t priority;
    uint64_t entry;
    struct pros_cpu_context context;
    /* Appended after the assembly-sensitive context prefix. */
    uint32_t continuation_kind;
    struct pros_interrupt_frame *interrupt_frame;
    /* Stable per-thread backing for a saved CPL3 IRET frame. */
    struct pros_interrupt_frame user_interrupt_frame_storage;
    uint32_t interrupt_frame_kind;
    uint32_t wait_kind;
    void *wait_channel;
    const struct pros_thread_wait_ops *wait_ops;
    uint64_t wait_generation;
    struct pros_wait_completion wait_completion;
    uint64_t blocked_syscall;
    struct pros_thread *next;
    struct pros_thread *prev;
    struct pros_thread *registry_next;
    /* Owned supervisor-only kernel stack; released by process wait/reap. */
    void *kernel_stack_base;
    uint64_t kernel_stack_size;
    uint64_t kernel_stack_pages[4];
    uint32_t kernel_stack_slot;
    /* Refcounted waitable identity; appended to preserve assembly offsets. */
    struct pros_object waitable_object;
    /* External THREAD HANDLE waiters pin this descriptor through final drain. */
    uint32_t waitable_waiter_count;
    uint32_t waitable_waiter_refs;
    struct pros_wait_registration_link *waitable_waiters[PROS_THREAD_WAITERS_MAX];
    /*
     * Count of owner-queue lifetime pins for the active wait registration.
     * wait_pin_kind/owner identify the legacy primary single-owner backend.
     * Additional generation-bound links carry their own owner operations in
     * wait_registration. IPC and EVENT retain their legacy single-owner
     * syscall continuation adapters while also exposing coordinated owner
     * operations for multi-owner waits.
     */
    uint32_t wait_registration_pins;
    uint32_t wait_pin_kind;
    void *wait_pin_owner;
    /* Shared lifetime owner for all queue/deadline links in this wait. */
    struct pros_wait_registration wait_registration;
    /* Appended metadata for the optional finite-deadline owner link. */
    uint64_t wait_deadline_ticks;
    uint32_t wait_deadline_active;
    uint32_t wait_deadline_reserved;
    /* Resume-time validation for the active guest Windows wait syscall. */
    uint32_t wait_api_object_count;
    uint32_t wait_api_mode;
    /* User GS base is per-thread; zero until a mapped TEB is installed. */
    uint64_t user_gs_base;
    /* Process-owned mapped TEB; reclaimed with the address space. */
    uint64_t teb_user_va;
};

_Static_assert(__builtin_offsetof(struct pros_thread, context) +
                   __builtin_offsetof(struct pros_cpu_context, rsp) == 88,
               "thread_context_switch saved RSP offset changed");
_Static_assert(__builtin_offsetof(struct pros_thread, context) +
                   __builtin_offsetof(struct pros_cpu_context, rflags) == 104,
               "thread_context_switch saved RFLAGS offset changed");
_Static_assert(__builtin_offsetof(struct pros_thread, continuation_kind) == 112,
               "thread continuation discriminator ABI offset changed");
_Static_assert(__builtin_offsetof(struct pros_thread, interrupt_frame) == 120,
               "thread interrupt-frame pointer ABI offset changed");
_Static_assert(__builtin_offsetof(struct pros_thread, interrupt_frame_kind) == 288,
               "thread interrupt-frame kind ABI offset changed");

#define PROS_THREAD_COOPERATIVE_STARTUP_WORDS 7u
#define PROS_THREAD_KERNEL_STACK_SIZE 16384u

int thread_manager_init(void);
/* Tear down every temporary scheduler object after process_selftest(). */
int thread_manager_selftest_reset(void);
int thread_init(struct pros_thread *thread, struct pros_process *process,
                uint64_t tid, uint64_t entry);
/* Create a supervisor-only thread with no process/address-space owner. */
int thread_init_kernel(struct pros_thread *thread, uint64_t tid, uint64_t entry);
/* Install a mapped, writable user TEB page as this process thread's GS base.
 * Clear before the thread becomes reapable; process teardown owns page release. */
int thread_set_user_gs_base(struct pros_thread *thread, uint64_t teb_user_va);
/* Allocate, initialize and map a Windows x64 TEB page for a NEW process thread.
 * The mapping remains owned by the process address space until process reap. */
int thread_attach_windows_teb(struct pros_thread *thread, uint64_t teb_user_va,
                              uint64_t stack_base, uint64_t stack_limit);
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
int thread_terminate_process(struct pros_process *process);
int thread_reap_process(struct pros_process *process);
int thread_reap_kernel(struct pros_thread *thread);
/* Strong-reference callbacks for generation-tagged deferred wait tokens. */
int thread_wait_deferred_retain(void *thread);
/* Caller holds object_handle_lock; pairs with EVENT owner-lock notification. */
int thread_wait_deferred_retain_locked(void *thread);
int thread_wait_deferred_release_locked(void *thread);
void thread_wait_deferred_release(void *thread);
uint32_t thread_state(const struct pros_thread *thread);
/* Caller must hold a retained thread-object reference; 1 dead, 0 active, -1 invalid/revoked. */
int thread_object_is_signaled(const struct pros_thread *thread);
const struct pros_wait_owner_ops *thread_coordinated_wait_ops(void);
int thread_waitable_service(void);
int thread_is_queued(const struct pros_thread *thread);
int thread_remove_queued(struct pros_thread *thread);
int thread_enqueue(struct pros_thread *thread);
struct pros_thread *thread_dequeue(void);
struct pros_thread *thread_current(void);
int thread_schedule(void);
/* Enable timer interrupt scheduling after entering an owned thread stack. */
int thread_scheduler_enable_preemption(void);
int thread_schedule_preempt(void);
/* Boot self-test only: capture/repair an owned frame without scheduler dispatch. */
int thread_scheduler_selftest_capture_wait_frame(
    struct pros_thread *thread, struct pros_interrupt_frame *current_frame,
    enum pros_interrupt_frame_kind frame_kind);
/*
 * Trusted wait backends call these while holding the lock that protects
 * their condition and waiter queue. Registration itself does not call owner
 * callbacks (which could recursively acquire that lock).
 */
int thread_block_with_ops(uint32_t wait_kind, void *wait_owner,
                          const struct pros_thread_wait_ops *wait_ops);
/*
 * Returns the validated primary link before BLOCKED publication. -2 denotes
 * corrupt registration state; callers must quarantine/preserve the owner ref.
 */
int thread_block_with_ops_link(
    uint32_t wait_kind, void *wait_owner,
    const struct pros_thread_wait_ops *wait_ops,
    struct pros_wait_registration_link **published_link);
int thread_register_wait(struct pros_thread *thread, uint32_t wait_kind,
                         void *wait_owner,
                         const struct pros_thread_wait_ops *wait_ops);
/*
 * Controlled already-BLOCKED registration variant that returns the validated
 * primary link before owner-queue publication. -2 means registration corruption;
 * callers must preserve the owner reference as a quarantine pin.
 */
int thread_register_wait_link(
    struct pros_thread *thread, uint32_t wait_kind, void *wait_owner,
    const struct pros_thread_wait_ops *wait_ops,
    struct pros_wait_registration_link **published_link);
/* Begin/abort an unpublished multi-owner wait while the thread remains RUNNING. */
int thread_wait_registration_begin_coordinated(struct pros_thread *thread,
                                                uint32_t expected_links);
int thread_wait_registration_begin_coordinated_mode(
    struct pros_thread *thread, uint32_t expected_links,
    uint32_t wait_mode, uint32_t object_count);
int thread_wait_registration_abort_coordinated(struct pros_thread *thread);
/* Abort a partially published ARMING wait and drain every retained owner. */
int thread_wait_registration_abort_and_drain_coordinated(
    struct pros_thread *thread);
/* Cancel a pending coordinated wait and detach all owners without resuming. */
int thread_wait_registration_cancel_and_drain_coordinated(
    struct pros_thread *thread);
/* Compatibility wrappers for the existing IPC backend. */
int thread_block(void *wait_channel);
int thread_register_ipc_wait(struct pros_thread *thread,
                             struct pros_ipc_channel *channel);
/* Exact typed-backend identity check; does not acquire the owner lock. */
int thread_ipc_wait_ops_match(const struct pros_thread *thread);
int thread_event_wait_ops_match(const struct pros_thread *thread);
/* Owner lock held: retire a matching blocked registration as part of queue detach. */
int thread_retire_wait_from_owner(struct pros_thread *thread,
                                  uint32_t wait_kind, void *owner);
/* Owner backend calls after removing the waiter link under its queue lock. */
/* Attach/detach additional generation-bound owner links under their owner lock. */
int thread_wait_registration_attach_link(struct pros_thread *thread,
                                         uint32_t wait_kind, void *wait_owner);
/* Bind a trusted per-owner ops table; this still does not publish the owner queue link. */
int thread_wait_registration_attach_link_with_ops(
    struct pros_thread *thread, uint32_t wait_kind, void *wait_owner,
    const struct pros_wait_owner_ops *ops);
#define PROS_WAIT_OWNER_RELEASE_EMPTY 0u
#define PROS_WAIT_OWNER_RELEASE_PENDING 1u
#define PROS_WAIT_OWNER_RELEASE_CONSUMED 2u

struct pros_wait_owner_release {
    const struct pros_wait_owner_ops *ops;
    void *owner;
    uint32_t kind;
    uint32_t state;
};

/*
 * Caller holds the owner's lock across retain, metadata attach and queue
 * publication. publish_locked must be all-or-nothing: on failure it must not
 * leave an owner-queue entry. A failed publication returns a pending release
 * token that the caller dispatches only after dropping the owner lock.
 */
int thread_wait_registration_publish_link_with_ops(
    struct pros_thread *thread, uint32_t wait_kind, void *wait_owner,
    const struct pros_wait_owner_ops *ops,
    struct pros_wait_owner_release *release);
int thread_wait_registration_detach_link_deferred(
    struct pros_thread *thread, uint32_t wait_kind, void *wait_owner,
    struct pros_wait_owner_release *release);
int thread_wait_owner_release_dispatch(
    struct pros_wait_owner_release *release);
/* Arm, recheck every owner, then atomically commit RUNNING -> BLOCKED. */
int thread_wait_registration_arm_and_block_coordinated(
    struct pros_thread *thread);
/* Drain a completed/aborted coordinated wait, one owner lock at a time. */
int thread_wait_registration_drain_coordinated(struct pros_thread *thread);
/* Drain all links, then publish READY only after coordinator retirement. */
int thread_wait_registration_complete_coordinated(struct pros_thread *thread);
int thread_wait_registration_detach_link(struct pros_thread *thread,
                                         uint32_t wait_kind, void *wait_owner);
/* Compatibility wrapper for detaching the primary owner link. */
int thread_wait_registration_unpin(struct pros_thread *thread,
                                   uint32_t wait_kind, void *wait_owner);
int thread_wake(struct pros_thread *thread);
/* Trusted wait backend only: caller holds owner lock and proved queue membership. */
int thread_wake_from_wait_owner(struct pros_thread *thread,
                                uint32_t wait_kind, void *owner);
int thread_wake_from_wait_owner_outcome(struct pros_thread *thread,
                                        uint32_t wait_kind, void *owner,
                                        uint32_t outcome);
/* Multi-object wait backend: publish the winning wait-any object index. */
int thread_wake_from_wait_owner_result(struct pros_thread *thread,
                                       uint32_t wait_kind, void *owner,
                                       uint32_t outcome,
                                       uint32_t winner_index);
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
