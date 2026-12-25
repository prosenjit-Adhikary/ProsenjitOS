#include <stddef.h>
#include "thread.h"
#include "user_iret_frame.h"
#include "kernel_iret_frame.h"
#include "ipc.h"
#include "heap.h"
#include "memory.h"
#include "paging.h"
#include "kernel_cpu.h"
#include "cpu_local.h"
#include "segment_state.h"
#include "irq_state.h"
#include "ticket_lock.h"
#include "thread_lifetime.h"

extern void thread_exit_to_bootstrap_stack(struct pros_thread *thread)
    __attribute__((noreturn));
extern char __kernel_text_start[];
extern char __kernel_text_end[];
extern char stack_bottom[];
extern char stack_top[];

static struct pros_thread *runq_head;
static struct pros_thread *runq_tail;
static struct pros_thread *thread_registry;

/* Protects registry links and membership transitions. A lookup that needs to
 * retain a node beyond this lock must acquire a lifetime reference. Lock order
 * is registry -> scheduler queue; IPC paths use channel -> scheduler queue. */
static struct pros_ticket_lock thread_registry_lock =
    PROS_TICKET_LOCK_INITIALIZER;

/* Caller holds thread_registry_lock; shared by production init and host race fixture. */
static void thread_registry_publish_locked(struct pros_thread *thread)
{
    thread->registry_next = thread_registry;
    thread_registry = thread;
}

#if defined(PROS_THREAD_TEST_HOOKS)
/*
 * Host fixture hook: perform the exact same registry insertion used by
 * thread_initialize(), with the caller retaining process_registry_lock.
 * No stack mapping or privileged CPU state is fabricated by this helper.
 */
int thread_test_publish_process_attachment(struct pros_process *process,
                                           struct pros_thread *thread,
                                           uint64_t tid)
{
    if (!process || !thread || tid == 0u)
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&thread_registry_lock);
    for (struct pros_thread *it = thread_registry; it; it = it->registry_next) {
        if (it == thread ||
            (it->tid == tid && it->state != PROS_THREAD_DEAD)) {
            pros_ticket_lock_release(&thread_registry_lock, flags);
            return -1;
        }
    }
    thread->tid = tid;
    thread->process = process;
    thread->owner_kind = PROS_THREAD_OWNER_PROCESS;
    thread->state = PROS_THREAD_NEW;
    pros_thread_lifetime_init(&thread->lifetime);
    thread_registry_publish_locked(thread);
    pros_ticket_lock_release(&thread_registry_lock, flags);
    return 0;
}

int thread_test_remove_process_attachment(struct pros_thread *thread)
{
    if (!thread)
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&thread_registry_lock);
    struct pros_thread **link = &thread_registry;
    while (*link && *link != thread)
        link = &(*link)->registry_next;
    if (!*link || thread->owner_kind != PROS_THREAD_OWNER_PROCESS) {
        pros_ticket_lock_release(&thread_registry_lock, flags);
        return -1;
    }
    thread->state = PROS_THREAD_DEAD;
    *link = thread->registry_next;
    thread->registry_next = 0;
    pros_ticket_lock_release(&thread_registry_lock, flags);
    return 0;
}
#endif

_Static_assert(sizeof(_Atomic uint32_t) == sizeof(uint32_t),
               "atomic thread state must preserve the scheduler ABI");

static uint32_t thread_ineligible_state(const struct pros_thread *thread);
static int thread_saved_interrupt_frame_valid(
    const struct pros_thread *thread,
    const struct pros_interrupt_frame *frame,
    enum pros_interrupt_frame_kind frame_kind);

static int thread_claim_running(struct pros_thread *thread) {
    if (!thread) return 0;
    uint32_t expected = PROS_THREAD_READY;
    return __atomic_compare_exchange_n(&thread->state, &expected,
                                       PROS_THREAD_RUNNING, 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static void thread_mark_ineligible(struct pros_thread *thread) {
    if (!thread) return;
    uint32_t value = __atomic_load_n(&thread->state, __ATOMIC_ACQUIRE);
    while (value != PROS_THREAD_DEAD) {
        uint32_t desired = thread_ineligible_state(thread);
        if (__atomic_compare_exchange_n(&thread->state, &value, desired, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return;
    }
}

/*
 * The initial reference is owned by the creator/process. A caller may only
 * acquire an external reference while it already has a valid protected path
 * to the object (registry lock, queue lock, or an existing owned reference).
 */
int thread_reference_get(struct pros_thread *thread) {
    return thread ? pros_thread_lifetime_get(&thread->lifetime) : -1;
}

/* External references may never consume the creator's final owning reference. */
int thread_reference_put(struct pros_thread *thread) {
    return thread ? pros_thread_lifetime_put(&thread->lifetime) : -1;
}

uint32_t thread_reference_count(const struct pros_thread *thread) {
    return thread ? pros_thread_lifetime_count(&thread->lifetime) : 0u;
}

static int thread_lifetime_seal(struct pros_thread *thread) {
    return thread ? pros_thread_lifetime_seal(&thread->lifetime) : 0;
}

static void thread_lifetime_unseal(struct pros_thread *thread) {
    if (thread)
        pros_thread_lifetime_unseal(&thread->lifetime);
}

static int thread_lifetime_is_unreferenced(const struct pros_thread *thread) {
    return thread &&
        pros_thread_lifetime_is_unreferenced(&thread->lifetime);
}

/*
 * Serializes run-queue links and READY/BLOCKED publication across CPUs.
 * Lock order is IPC channel lock -> scheduler queue lock. Scheduler code
 * must release this lock before calling IPC cancellation or switching CR3.
 * Queue membership owns one lifetime reference; dequeue transfers it to the
 * scheduler candidate. Registry membership is protected separately.
 */
static struct pros_ticket_lock scheduler_queue_lock =
    PROS_TICKET_LOCK_INITIALIZER;

/*
 * The current execution owner is CPU-local. Global run-queue link changes and
 * READY/BLOCKED queue publication use scheduler_queue_lock. Queue and CPU
 * execution ownership now hold explicit references; the outgoing CPU reference
 * is dropped only after assembly has switched stacks. Thread state is atomic,
 * and wake/termination/final scheduler publication serialize through this
 * lock. Remote reschedule and address-space/TLB quiescence remain incomplete.
 */
static struct pros_thread *thread_current_local(void) {
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    return cpu ? (struct pros_thread *)(uintptr_t)cpu->current_thread : 0;
}

static int thread_set_current_local(struct pros_thread *thread) {
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu) return -1;
    cpu->current_thread = (uint64_t)(uintptr_t)thread;
    return 0;
}

/* The outgoing CPU reference is released only after assembly has switched RSP. */
static int thread_defer_cpu_reference_release(
    struct pros_cpu_local *cpu, struct pros_thread *thread) {
    if (!cpu || !thread) return thread ? -1 : 0;
    uint64_t expected = 0u;
    return __atomic_compare_exchange_n(
        &cpu->pending_thread_release, &expected,
        (uint64_t)(uintptr_t)thread, 0,
        __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

static void thread_cancel_deferred_cpu_reference_release(
    struct pros_cpu_local *cpu, struct pros_thread *thread) {
    if (!cpu || !thread) return;
    uint64_t expected = (uint64_t)(uintptr_t)thread;
    (void)__atomic_compare_exchange_n(&cpu->pending_thread_release,
        &expected, 0u, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

/* Reclaim the same thread's deferred CPU reference when an idle CPU resumes it. */
static int thread_take_deferred_cpu_reference(
    struct pros_cpu_local *cpu, struct pros_thread *thread) {
    if (!cpu || !thread) return 0;
    uint64_t expected = (uint64_t)(uintptr_t)thread;
    return __atomic_compare_exchange_n(&cpu->pending_thread_release,
        &expected, 0u, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

/* Called by context-switch/interrupt assembly only after RSP is on the new stack. */
void thread_schedule_release_outgoing(void) {
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu || cpu->current_thread == 0u)
        return; /* Still parked on the outgoing stack; wait for a real resume. */
    uint64_t value = __atomic_exchange_n(&cpu->pending_thread_release, 0u,
                                         __ATOMIC_ACQ_REL);
    if (value)
        (void)thread_reference_put((struct pros_thread *)(uintptr_t)value);
}

/*
 * Called only after switching to the per-CPU bootstrap stack. A process exit
 * may already have placed this same current thread in the deferred slot, so
 * release the pending marker and current CPU owner exactly once.
 */
void thread_schedule_release_exit(struct pros_thread *thread) {
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    uint64_t pending = cpu
        ? __atomic_exchange_n(&cpu->pending_thread_release, 0u,
                              __ATOMIC_ACQ_REL)
        : 0u;
    if (pending && pending != (uint64_t)(uintptr_t)thread)
        (void)thread_reference_put(
            (struct pros_thread *)(uintptr_t)pending);
    if (thread)
        (void)thread_reference_put(thread);
}

/* Called only after the current RSP has moved to a safe incoming/bootstrap stack. */
void thread_schedule_release_pending(void) {
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu) return;
    uint64_t pending = __atomic_exchange_n(&cpu->pending_thread_release, 0u,
                                            __ATOMIC_ACQ_REL);
    if (pending)
        (void)thread_reference_put((struct pros_thread *)(uintptr_t)pending);
}

extern char stack_top[];

#define PROS_THREAD_STACK_ARENA_BASE 0xFFFF800800000000ULL
#define PROS_THREAD_STACK_SLOT_PAGES 6ULL
#define PROS_THREAD_STACK_SLOT_COUNT 64u
#define PROS_THREAD_STACK_PAGE_COUNT 4u

/*
 * Slot reservation is a short metadata-only critical section. Never hold this
 * lock while allocating pages or entering paging/PMM locks.
 */
static struct pros_ticket_lock thread_stack_slot_lock =
    PROS_TICKET_LOCK_INITIALIZER;
static uint64_t thread_stack_slots[(PROS_THREAD_STACK_SLOT_COUNT + 63u) / 64u];

static int thread_kernel_stack_allocate(struct pros_thread *thread) {
    uint32_t slot = PROS_THREAD_STACK_SLOT_COUNT;
    uint64_t slot_irq_flags =
        pros_ticket_lock_acquire(&thread_stack_slot_lock);
    for (uint32_t i = 0; i < PROS_THREAD_STACK_SLOT_COUNT; ++i) {
        uint64_t mask = 1ULL << (i & 63u);
        if (!(thread_stack_slots[i >> 6] & mask)) {
            thread_stack_slots[i >> 6] |= mask;
            slot = i;
            break;
        }
    }
    pros_ticket_lock_release(&thread_stack_slot_lock, slot_irq_flags);
    if (slot == PROS_THREAD_STACK_SLOT_COUNT) return -1;

    uint64_t slot_base = PROS_THREAD_STACK_ARENA_BASE +
                         (uint64_t)slot * PROS_THREAD_STACK_SLOT_PAGES *
                         PROSENJIT_PAGE_SIZE;
    uint64_t stack_base = slot_base + PROSENJIT_PAGE_SIZE;
    uint64_t pages[PROS_THREAD_STACK_PAGE_COUNT] = {0};
    uint32_t mapped = 0u;

    for (uint32_t i = 0; i < PROS_THREAD_STACK_PAGE_COUNT; ++i) {
        pages[i] = physical_page_alloc();
        if (!pages[i]) goto rollback;
        if (paging_map_page(stack_base + (uint64_t)i * PROSENJIT_PAGE_SIZE,
                            pages[i],
                            PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0)
            goto rollback;
        ++mapped;
    }

    thread->kernel_stack_base = (void *)(uintptr_t)stack_base;
    thread->kernel_stack_size = PROS_THREAD_KERNEL_STACK_SIZE;
    thread->kernel_stack_slot = slot;
    for (uint32_t i = 0; i < PROS_THREAD_STACK_PAGE_COUNT; ++i)
        thread->kernel_stack_pages[i] = pages[i];
    return 0;

rollback:
    while (mapped != 0u) {
        --mapped;
        paging_unmap_page(stack_base + (uint64_t)mapped * PROSENJIT_PAGE_SIZE);
    }
    for (uint32_t i = 0; i < PROS_THREAD_STACK_PAGE_COUNT; ++i)
        if (pages[i]) physical_page_free(pages[i]);
    slot_irq_flags = pros_ticket_lock_acquire(&thread_stack_slot_lock);
    thread_stack_slots[slot >> 6] &= ~(1ULL << (slot & 63u));
    pros_ticket_lock_release(&thread_stack_slot_lock, slot_irq_flags);
    return -1;
}

static int thread_kernel_stack_valid(const struct pros_thread *thread) {
    if (!thread || thread->kernel_stack_slot >= PROS_THREAD_STACK_SLOT_COUNT ||
        !thread->kernel_stack_base ||
        thread->kernel_stack_size != PROS_THREAD_KERNEL_STACK_SIZE)
        return 0;

    uint32_t slot = thread->kernel_stack_slot;
    /* Allocation, release, and ownership checks must observe the bitmap under
     * the same lock; an unlocked read races with slot reuse on another CPU. */
    uint64_t slot_irq_flags =
        pros_ticket_lock_acquire(&thread_stack_slot_lock);
    int slot_owned =
        (thread_stack_slots[slot >> 6] & (1ULL << (slot & 63u))) != 0u;
    pros_ticket_lock_release(&thread_stack_slot_lock, slot_irq_flags);
    if (!slot_owned)
        return 0;

    uint64_t slot_base = PROS_THREAD_STACK_ARENA_BASE +
                         (uint64_t)slot * PROS_THREAD_STACK_SLOT_PAGES *
                         PROSENJIT_PAGE_SIZE;
    uint64_t expected_base = slot_base + PROSENJIT_PAGE_SIZE;
    uint64_t lower_guard_flags = 0u;
    uint64_t upper_guard_flags = 0u;
    if ((uint64_t)(uintptr_t)thread->kernel_stack_base != expected_base ||
        paging_translate(slot_base) != 0u ||
        paging_translate(slot_base + 5u * PROSENJIT_PAGE_SIZE) != 0u ||
        paging_query_page(slot_base, &lower_guard_flags) == 0 ||
        paging_query_page(slot_base + 5u * PROSENJIT_PAGE_SIZE,
                          &upper_guard_flags) == 0)
        return 0;

    for (uint32_t i = 0; i < PROS_THREAD_STACK_PAGE_COUNT; ++i) {
        uint64_t va = expected_base + (uint64_t)i * PROSENJIT_PAGE_SIZE;
        uint64_t flags = 0u;
        if (!thread->kernel_stack_pages[i] ||
            paging_translate(va) != thread->kernel_stack_pages[i] ||
            !physical_page_is_allocated(thread->kernel_stack_pages[i]) ||
            paging_query_page(va, &flags) != 0 ||
            (flags & (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE |
                      PROSENJIT_PAGE_NX)) !=
                (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE |
                 PROSENJIT_PAGE_NX) ||
            (flags & (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITE_THROUGH |
                      PROSENJIT_PAGE_CACHE_DISABLE)) != 0u)
            return 0;
    }
    return 1;
}

static int thread_kernel_stack_release(struct pros_thread *thread) {
    if (!thread_kernel_stack_valid(thread)) return -1;
    uint32_t slot = thread->kernel_stack_slot;
    uint64_t stack_base = (uint64_t)(uintptr_t)thread->kernel_stack_base;

    for (uint32_t i = 0; i < PROS_THREAD_STACK_PAGE_COUNT; ++i) {
        uint64_t va = stack_base + (uint64_t)i * PROSENJIT_PAGE_SIZE;
        paging_unmap_page(va);
        physical_page_free(thread->kernel_stack_pages[i]);
        thread->kernel_stack_pages[i] = 0u;
    }
    uint64_t slot_irq_flags =
        pros_ticket_lock_acquire(&thread_stack_slot_lock);
    thread_stack_slots[slot >> 6] &= ~(1ULL << (slot & 63u));
    pros_ticket_lock_release(&thread_stack_slot_lock, slot_irq_flags);
    thread->kernel_stack_base = 0;
    thread->kernel_stack_size = 0;
    thread->kernel_stack_slot = PROS_THREAD_STACK_SLOT_COUNT;
    return 0;
}

/*
 * Publish only a validated, owned supervisor stack as the TSS privilege-entry
 * stack. CPL3 INT 0x80 now uses IST=0 and therefore enters through this RSP0;
 * the timer IRQ remains on its current interrupt-entry path.
 */
static int thread_activate_kernel_stack(const struct pros_thread *thread) {
    /*
     * Revalidate allocator ownership, both unmapped guard pages, every
     * backing physical page, and the complete stack mapping immediately
     * before publishing its top as the privilege-transition RSP0.
     */
    if (!thread_kernel_stack_valid(thread))
        return -1;

    uint64_t base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
    if (base > UINT64_MAX - thread->kernel_stack_size)
        return -1;
    uint64_t top = base + thread->kernel_stack_size;
    /* Guarded kernel stack mappings live in the canonical high-half supervisor range. */
    if (top <= base || (top & 0xFULL) != 0 ||
        top < 0xFFFF800000000000ULL)
        return -1;

    return kernel_cpu_set_kernel_stack(top);
}

static int thread_activate_bootstrap_stack(void) {
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu) return -1;
    uint64_t top = cpu->bootstrap_stack_top;
    if (!top || (top & 0xFULL) != 0)
        return -1;
    return kernel_cpu_set_kernel_stack(top);
}

static void thread_restore_kernel_stack(const struct pros_thread *thread) {
    if (thread && thread_activate_kernel_stack(thread) == 0)
        return;
    (void)thread_activate_bootstrap_stack();
}

/* Caller holds scheduler_queue_lock. */
static int thread_is_queued_locked(const struct pros_thread *thread) {
    return thread && (thread == runq_head || thread->next || thread->prev);
}

static int thread_is_queued(const struct pros_thread *thread) {
    uint64_t flags = pros_ticket_lock_acquire(&scheduler_queue_lock);
    int queued = thread_is_queued_locked(thread);
    pros_ticket_lock_release(&scheduler_queue_lock, flags);
    return queued;
}

/* Unlink a specific queued thread without disturbing other runnable entries. */
static int thread_remove_queued_impl(struct pros_thread *thread) {
    if (!thread) return -1;
    struct pros_thread *it = runq_head;
    while (it && it != thread) it = it->next;
    if (!it) return -1;

    if (it->prev) it->prev->next = it->next;
    else runq_head = it->next;
    if (it->next) it->next->prev = it->prev;
    else runq_tail = it->prev;
    it->next = 0;
    it->prev = 0;
    /* Drop the queue-owned reference after unlinking the node. */
    (void)thread_reference_put(thread);
    return 0;
}
static int thread_remove_queued(struct pros_thread *thread) {
    uint64_t flags = pros_ticket_lock_acquire(&scheduler_queue_lock);
    int rc = thread_remove_queued_impl(thread);
    pros_ticket_lock_release(&scheduler_queue_lock, flags);
    return rc;
}


static int thread_process_runnable(const struct pros_thread *thread) {
    if (!thread) return 0;
    if (thread->owner_kind == PROS_THREAD_OWNER_KERNEL)
        return thread->process == 0;
    if (thread->owner_kind != PROS_THREAD_OWNER_PROCESS || !thread->process)
        return 0;

    const struct pros_process *process = thread->process;
    uint32_t state = process_state(process);

    /* Only live, scheduler-eligible processes may own runnable threads.
     * In particular, BLOCKED and quarantined processes must never execute. */
    if (__atomic_load_n(&process->quarantined, __ATOMIC_ACQUIRE) != 0 ||
        (state != PROS_PROCESS_READY && state != PROS_PROCESS_RUNNING))
        return 0;
    return 1;
}

/* Preserve a kernel worker's BLOCKED state so a later wake can requeue it. */
static uint32_t thread_ineligible_state(const struct pros_thread *thread) {
    if (thread && thread->owner_kind == PROS_THREAD_OWNER_KERNEL &&
        !thread->process)
        return PROS_THREAD_BLOCKED;
    if (!thread || thread->owner_kind != PROS_THREAD_OWNER_PROCESS ||
        !thread->process)
        return PROS_THREAD_DEAD;
    uint32_t state = process_state(thread->process);
    return (__atomic_load_n(&thread->process->quarantined, __ATOMIC_ACQUIRE) != 0 ||
            state == PROS_PROCESS_BLOCKED)
        ? PROS_THREAD_BLOCKED : PROS_THREAD_DEAD;
}


/* Only the still-running interrupted thread may resume after a failed switch. */
static int thread_can_resume_interrupted(const struct pros_thread *thread) {
    return thread && thread->state == PROS_THREAD_RUNNING &&
           thread_process_runnable(thread);
}

/*
 * Keep the interrupt scheduler's no-successor and failed-switch park
 * decisions independently testable. These helpers select policy only; the
 * production caller still owns the non-returning interruptible idle loop.
 */
static int thread_interrupt_should_park_without_successor(
    const struct pros_thread *thread) {
    return thread && (thread->state != PROS_THREAD_RUNNING ||
                      !thread_process_runnable(thread));
}

static int thread_interrupt_should_park_after_switch_failure(
    const struct pros_thread *thread) {
    return thread && !thread_can_resume_interrupted(thread);
}

void thread_bootstrap(struct pros_thread *thread) {
    if (!thread || !thread->entry) for (;;) __asm__ volatile ("cli; hlt");
    ((void (*)(void))(uintptr_t)thread->entry)();
    /* Keep the old stack private until the per-CPU bootstrap switch completes. */
    (void)pros_irq_save_disable();
    uint64_t queue_flags =
        pros_ticket_lock_acquire(&scheduler_queue_lock);
    void *wait_channel = thread->wait_channel;
    struct pros_object *blocked_object =
        __atomic_load_n(&thread->blocked_object, __ATOMIC_ACQUIRE);
    thread->wait_channel = 0;
    thread->blocked_syscall = 0;
    thread->state = PROS_THREAD_DEAD;
    pros_ticket_lock_release(&scheduler_queue_lock, queue_flags);

    /* A returning worker may still own a blocked or not-yet-consumed IPC wake. */
    if (blocked_object && blocked_object->type == PROS_OBJECT_IPC)
        (void)ipc_channel_cancel_waiter(
            (struct pros_ipc_channel *)blocked_object, thread);
    else if (wait_channel)
        (void)ipc_channel_cancel_waiter(
            (struct pros_ipc_channel *)wait_channel, thread);
    /* Save the departing process thread's FS/GS and return the CPU to the
     * kernel/bootstrap segment pair before clearing its execution owner. */
    if (pros_segment_state_detach_current(thread) != PROS_SEGMENT_STATE_OK)
        for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
    if (thread_set_current_local(0) != 0)
        for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
    if (thread_activate_bootstrap_stack() != 0)
        for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
    /*
     * The interrupt path may still have one older deferred owner. Switch to
     * the per-CPU bootstrap stack first, then release both that owner and this
     * exiting thread's CPU reference without ever freeing the active stack.
     */
    thread_exit_to_bootstrap_stack(thread);
}
extern void thread_start_trampoline(void);

static int thread_manager_init_impl(void) {
    if (thread_set_current_local(0) != 0) return -1;
    runq_head = 0;
    runq_tail = 0;
    uint64_t registry_flags =
        pros_ticket_lock_acquire(&thread_registry_lock);
    thread_registry = 0;
    pros_ticket_lock_release(&thread_registry_lock, registry_flags);
    for (uint32_t i = 0; i < (PROS_THREAD_STACK_SLOT_COUNT + 63u) / 64u; ++i)
        thread_stack_slots[i] = 0u;
    return 0;
}

int thread_manager_init(void) {
    uint64_t irq_flags = pros_irq_save_disable();
    int rc = thread_manager_init_impl();
    pros_irq_restore(irq_flags);
    return rc;
}

static int thread_initialize(struct pros_thread *thread,
                              struct pros_process *process,
                              uint32_t owner_kind,
                              uint64_t tid, uint64_t entry) {
    if (!thread || tid == 0 || entry == 0 ||
        (owner_kind != PROS_THREAD_OWNER_PROCESS &&
         owner_kind != PROS_THREAD_OWNER_KERNEL) ||
        (owner_kind == PROS_THREAD_OWNER_PROCESS && !process) ||
        (owner_kind == PROS_THREAD_OWNER_KERNEL && process))
        return -1;

    /*
     * Lock order is process_registry_lock -> thread_registry_lock ->
     * scheduler_queue_lock. Holding the process gate through publication
     * closes both the final-unregister race and the process-exit gap: exit or
     * unregister cannot pass admission after the state check but before this
     * thread is linked into the thread registry.
     */
    uint64_t process_flags = 0u;
    int process_lock_held = 0;
    if (process) {
        if (process_thread_attach_lock(process, &process_flags) != 0)
            return -1;
        process_lock_held = 1;
    }

    uint64_t registry_flags =
        pros_ticket_lock_acquire(&thread_registry_lock);
    for (struct pros_thread *existing = thread_registry; existing;
         existing = existing->registry_next) {
        /* Registry nodes are embedded in caller-owned thread objects. */
        if (existing == thread ||
            (existing->tid == tid && existing->state != PROS_THREAD_DEAD)) {
            pros_ticket_lock_release(&thread_registry_lock, registry_flags);
            if (process_lock_held)
                process_thread_attach_unlock(process_flags);
            return -1;
        }
    }

    /*
     * Stack reservation/mapping stays within the admission transaction. This
     * also keeps duplicate caller-owned thread storage from being initialized
     * concurrently while its stack pages are allocated.
     */
    if (thread_kernel_stack_allocate(thread) != 0) {
        pros_ticket_lock_release(&thread_registry_lock, registry_flags);
        if (process_lock_held)
            process_thread_attach_unlock(process_flags);
        return -1;
    }
    uint64_t stack_top = (uint64_t)(uintptr_t)thread->kernel_stack_base +
                         thread->kernel_stack_size;

    pros_thread_lifetime_init(&thread->lifetime);
    thread->tid = tid;
    thread->process = process;
    thread->owner_kind = owner_kind;
    thread->state = PROS_THREAD_NEW;
    thread->priority = 0;
    thread->entry = entry;
    pros_user_segment_state_init(&thread->user_segments);
    thread->interrupt_frame = 0;
    thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    for (size_t i = 0; i < sizeof(thread->user_interrupt_frame_storage) / sizeof(uint64_t); ++i)
        ((uint64_t *)&thread->user_interrupt_frame_storage)[i] = 0;
    for (size_t i = 0; i < sizeof(thread->kernel_interrupt_frame_storage) / sizeof(uint64_t); ++i)
        ((uint64_t *)&thread->kernel_interrupt_frame_storage)[i] = 0;
    thread->wait_channel = 0;
    thread->blocked_object = 0;
    thread->blocked_syscall = 0;
    thread->ipc_wake_reserved = 0u;
    thread->quarantine_saved_state = PROS_THREAD_NEW;
    thread->quarantine_saved_valid = 0;
    thread->quarantine_reserved[0] = 0;
    thread->quarantine_reserved[1] = 0;
    thread->context.r15 = 0;
    thread->context.r14 = 0;
    thread->context.r13 = 0;
    thread->context.r12 = 0;
    thread->context.rbx = 0;
    thread->context.rbp = 0;
    uint64_t *stack = (uint64_t *)(uintptr_t)stack_top;
    /*
     * thread_context_switch restores in this order:
     *   r15, r14, r13, r12, rbp, rbx, ret
     * Build the initial stack in reverse so the first POP sees r15.
     */
    *(--stack) = (uint64_t)(uintptr_t)thread_start_trampoline; /* ret */
    *(--stack) = 0; /* rbx */
    *(--stack) = 0; /* rbp */
    *(--stack) = (uint64_t)(uintptr_t)thread; /* r12 */
    *(--stack) = 0; /* r13 */
    *(--stack) = 0; /* r14 */
    *(--stack) = 0; /* r15 */
    thread->context.rsp = (uint64_t)(uintptr_t)stack;
    thread->context.rip = entry;
    thread->context.rflags = 0x202;
    thread->next = 0;
    thread->prev = 0;
    thread_registry_publish_locked(thread);

    /* Publish the thread before making the process gate available to exit. */
    pros_ticket_lock_release(&thread_registry_lock, registry_flags);
    if (process_lock_held)
        process_thread_attach_unlock(process_flags);
    return 0;
}

int thread_init(struct pros_thread *thread, struct pros_process *process,
                uint64_t tid, uint64_t entry) {
    uint64_t irq_flags = pros_irq_save_disable();
    int rc = thread_initialize(thread, process, PROS_THREAD_OWNER_PROCESS,
                               tid, entry);
    pros_irq_restore(irq_flags);
    return rc;
}

int thread_init_kernel(struct pros_thread *thread, uint64_t tid,
                       uint64_t entry) {
    uint64_t irq_flags = pros_irq_save_disable();
    int rc = thread_initialize(thread, 0, PROS_THREAD_OWNER_KERNEL, tid, entry);
    pros_irq_restore(irq_flags);
    return rc;
}

static int thread_process_is_current_locked(
    const struct pros_process *process) {
    struct pros_thread *current = thread_current_local();
    return process && current && current->process == process;
}

static int thread_process_has_live_locked(
    const struct pros_process *process) {
    if (!process) return 0;
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next)
        if (thread->process == process &&
            (thread->state != PROS_THREAD_DEAD ||
             !thread_lifetime_is_unreferenced(thread)))
            return 1;
    return 0;
}

int thread_process_is_current(const struct pros_process *process) {
    uint64_t flags = pros_ticket_lock_acquire(&thread_registry_lock);
    int rc = thread_process_is_current_locked(process);
    pros_ticket_lock_release(&thread_registry_lock, flags);
    return rc;
}

int thread_process_has_live(const struct pros_process *process) {
    uint64_t flags = pros_ticket_lock_acquire(&thread_registry_lock);
    int rc = thread_process_has_live_locked(process);
    pros_ticket_lock_release(&thread_registry_lock, flags);
    return rc;
}

/* Caller holds thread_registry_lock; this helper snapshots queue state. */
static int thread_reap_state_safe(struct pros_thread *thread) {
    uint64_t queue_flags =
        pros_ticket_lock_acquire(&scheduler_queue_lock);
    int safe = thread->state == PROS_THREAD_DEAD &&
               thread->wait_channel == 0 &&
               __atomic_load_n(&thread->blocked_object, __ATOMIC_ACQUIRE) == 0 &&
               thread->ipc_wake_reserved == 0u &&
               !thread_is_queued_locked(thread);
    pros_ticket_lock_release(&scheduler_queue_lock, queue_flags);
    return safe;
}

static int thread_process_reapable_locked(
    const struct pros_process *process) {
    if (!process || thread_process_is_current_locked(process) ||
        thread_process_has_live_locked(process)) return 0;
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process == process &&
            (!thread_reap_state_safe(thread) ||
             !thread_lifetime_is_unreferenced(thread)))
            return 0;
    }
    return 1;
}

int thread_process_reapable(const struct pros_process *process) {
    uint64_t flags = pros_ticket_lock_acquire(&thread_registry_lock);
    int rc = thread_process_reapable_locked(process);
    pros_ticket_lock_release(&thread_registry_lock, flags);
    return rc;
}

int thread_terminate_process(struct pros_process *process) {
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    /* The process/thread teardown protocol is BSP-only until cross-CPU
     * execution references and registry lifetime are fully synchronized. */
    if (!process || !cpu || cpu->is_bsp != 1u) return -1;

    uint64_t registry_flags =
        pros_ticket_lock_acquire(&thread_registry_lock);
    struct pros_thread *current = thread_current_local();
    struct pros_thread *terminated_current = 0;
    int result = 0;

    /*
     * Claim DEAD under the same queue lock used by wake/enqueue. Snapshot and
     * clear waiter metadata while locked, then cancel IPC ownership after
     * releasing the queue lock to preserve channel -> scheduler lock ordering.
     */
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process != process)
            continue;

        void *wait_channel = 0;
        struct pros_object *blocked_object = 0;
        uint64_t queue_flags =
            pros_ticket_lock_acquire(&scheduler_queue_lock);
        int queued = thread_is_queued_locked(thread);
        int unlinked = 1;
        if (queued) {
            unlinked = thread_remove_queued_impl(thread) == 0;
            if (!unlinked)
                result = -1;
        } else if (thread->next || thread->prev) {
            /* Preserve suspicious links for diagnosis/retry; do not fake unlink. */
            unlinked = 0;
            result = -1;
        }
        wait_channel = thread->wait_channel;
        blocked_object = __atomic_load_n(&thread->blocked_object,
                                          __ATOMIC_ACQUIRE);
        thread->wait_channel = 0;
        thread->blocked_syscall = 0;
        thread->quarantine_saved_valid = 0;
        thread->interrupt_frame = 0;
        thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
        if (unlinked) {
            thread->next = 0;
            thread->prev = 0;
        }
        thread->state = PROS_THREAD_DEAD;
        pros_ticket_lock_release(&scheduler_queue_lock, queue_flags);

        if (blocked_object &&
            blocked_object->type == PROS_OBJECT_IPC) {
            int cancel_rc = ipc_channel_cancel_waiter(
                (struct pros_ipc_channel *)blocked_object, thread);
            if (cancel_rc != PROSENJIT_IPC_OK &&
                __atomic_load_n(&thread->blocked_object, __ATOMIC_ACQUIRE) != 0)
                result = -1;
        } else if (blocked_object) {
            result = -1;
        } else if (wait_channel &&
                   ipc_channel_cancel_waiter(
                       (struct pros_ipc_channel *)wait_channel, thread) !=
                       PROSENJIT_IPC_OK) {
            result = -1;
        }

        if (thread == current)
            terminated_current = thread;
    }

    /* Keep the current stack alive until a later switch has moved RSP away. */
    if (terminated_current) {
        struct pros_cpu_local *cpu = kernel_cpu_current_local();
        if (cpu)
            (void)thread_defer_cpu_reference_release(cpu, terminated_current);
        (void)thread_set_current_local(0);
        (void)thread_activate_bootstrap_stack();
    }

    pros_ticket_lock_release(&thread_registry_lock, registry_flags);
    return result;
}

static int thread_reap_process_impl(struct pros_process *process) {
    if (!thread_process_reapable_locked(process)) return -1;
    uint64_t rsp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    uint64_t active_tss_stack = kernel_cpu_get_kernel_stack();

    /* Preflight every matching record before changing the registry. */
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process != process) continue;
        uint64_t stack_base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
        if (!thread_reap_state_safe(thread) ||
            !thread_lifetime_is_unreferenced(thread))
            return -1;
        if (thread->kernel_stack_base) {
            if (stack_base > UINT64_MAX - thread->kernel_stack_size)
                return -1;
            uint64_t stack_top = stack_base + thread->kernel_stack_size;
            if (active_tss_stack == stack_top ||
                (rsp >= stack_base && rsp < stack_top) ||
                !thread_kernel_stack_valid(thread))
                return -1;
        }
    }

    /* Atomically close every object to new external references before unlink. */
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process == process && !thread_lifetime_seal(thread)) {
            for (struct pros_thread *rollback = thread_registry; rollback;
                 rollback = rollback->registry_next)
                if (rollback->process == process)
                    thread_lifetime_unseal(rollback);
            return -1;
        }
    }

    /*
     * Release stacks only after every object is sealed. Keep all registry
     * links intact until every release has been attempted, so a rare mapping
     * validation failure cannot leave a half-unlinked process registry.
     * Successfully released stacks remain represented by dead, sealed nodes;
     * a retry can safely finish unlinking them.
     */
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process == process && thread->kernel_stack_base &&
            thread_kernel_stack_release(thread) != 0) {
            /* Reopen every still-linked node; completed stack releases are
             * idempotently represented by a NULL stack on the next retry. */
            for (struct pros_thread *rollback = thread_registry; rollback;
                 rollback = rollback->registry_next)
                if (rollback->process == process)
                    thread_lifetime_unseal(rollback);
            return -1;
        }
    }

    struct pros_thread **link = &thread_registry;
    while (*link) {
        struct pros_thread *thread = *link;
        if (thread->process != process) {
            link = &thread->registry_next;
            continue;
        }
        *link = thread->registry_next;
        thread->registry_next = 0;
        thread->process = 0;
        pros_user_segment_state_init(&thread->user_segments);
        thread->interrupt_frame = 0;
        thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
        thread->wait_channel = 0;
        thread->blocked_object = 0;
        thread->ipc_wake_reserved = 0u;
        thread->blocked_syscall = 0;
    }
    return 0;
}
int thread_reap_process(struct pros_process *process) {
    /* Keep registry membership stable across preflight, sealing, and release.
     * Thread references protect queue, CPU execution, and IPC waiter ownership;
     * remote address-space/TLB quiescence remains a separate SMP gate.
     * Refuse AP callers: the current teardown protocol is BSP-owned. */
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!process || !cpu || cpu->is_bsp != 1u)
        return -1;
    uint64_t irq_flags = pros_irq_save_disable();
    uint64_t registry_flags =
        pros_ticket_lock_acquire(&thread_registry_lock);
    int rc = thread_reap_process_impl(process);
    pros_ticket_lock_release(&thread_registry_lock, registry_flags);
    pros_irq_restore(irq_flags);
    return rc;
}

static int thread_reap_kernel_impl(struct pros_thread *thread) {
    if (!thread || thread->owner_kind != PROS_THREAD_OWNER_KERNEL ||
        thread->process || thread == thread_current_local() ||
        !thread_reap_state_safe(thread) || !thread_kernel_stack_valid(thread) ||
        !thread_lifetime_is_unreferenced(thread))
        return -1;

    uint64_t rsp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    uint64_t stack_base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
    if (stack_base > UINT64_MAX - thread->kernel_stack_size)
        return -1;
    uint64_t stack_top = stack_base + thread->kernel_stack_size;
    if (kernel_cpu_get_kernel_stack() == stack_top ||
        (rsp >= stack_base && rsp < stack_top))
        return -1;

    struct pros_thread **link = &thread_registry;
    while (*link && *link != thread) link = &(*link)->registry_next;
    if (!*link) return -1;
    if (!thread_lifetime_seal(thread)) return -1;
    if (thread_kernel_stack_release(thread) != 0) {
        thread_lifetime_unseal(thread);
        return -1;
    }
    *link = thread->registry_next;
    thread->registry_next = 0;
    pros_user_segment_state_init(&thread->user_segments);
    thread->interrupt_frame = 0;
    thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    thread->wait_channel = 0;
    thread->blocked_syscall = 0;
    return 0;
}
int thread_reap_kernel(struct pros_thread *thread) {
    uint64_t irq_flags = pros_irq_save_disable();
    uint64_t registry_flags =
        pros_ticket_lock_acquire(&thread_registry_lock);
    int rc = thread_reap_kernel_impl(thread);
    pros_ticket_lock_release(&thread_registry_lock, registry_flags);
    pros_irq_restore(irq_flags);
    return rc;
}


static int thread_set_state_impl(struct pros_thread *thread, uint32_t state) {
    if (!thread || state > PROS_THREAD_DEAD) return -1;
    if (thread->state == PROS_THREAD_DEAD && state != PROS_THREAD_DEAD)
        return -1;
    /* A queued thread cannot become BLOCKED/DEAD behind the run queue's back.
     * Callers must use the scheduler/wait/termination paths to unlink it first. */
    if (state != thread->state && thread_is_queued_locked(thread))
        return -1;
    thread->state = state;
    return 0;
}
int thread_set_state(struct pros_thread *thread, uint32_t state) {
    uint64_t flags = pros_ticket_lock_acquire(&scheduler_queue_lock);
    int rc = thread_set_state_impl(thread, state);
    pros_ticket_lock_release(&scheduler_queue_lock, flags);
    return rc;
}

int thread_reset_unstarted_ready_frame(
    struct pros_thread *thread,
    struct pros_interrupt_frame *expected_frame) {
    if (!thread || !expected_frame)
        return -1;
    uint64_t flags = pros_ticket_lock_acquire(&scheduler_queue_lock);
    int rc = -1;
    if (thread->state == PROS_THREAD_READY &&
        thread_is_queued_locked(thread) &&
        expected_frame == &thread->kernel_interrupt_frame_storage &&
        thread->interrupt_frame == expected_frame &&
        thread->interrupt_frame_kind == PROS_INTERRUPT_FRAME_KERNEL &&
        thread->blocked_syscall == 0u && thread->wait_channel == 0 &&
        __atomic_load_n(&thread->blocked_object, __ATOMIC_ACQUIRE) == 0 &&
        thread->ipc_wake_reserved == 0u) {
        /* The synthetic fixture was never executed; let the scheduler rebuild
         * the real first-run frame from the thread's untouched context stack. */
        thread->interrupt_frame = 0;
        thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
        rc = 0;
    }
    pros_ticket_lock_release(&scheduler_queue_lock, flags);
    return rc;
}


uint32_t thread_state(const struct pros_thread *thread) {
    return thread ? thread->state : PROS_THREAD_DEAD;
}

/* Caller holds scheduler_queue_lock; consumes no reference itself. */
static int thread_enqueue_link_impl(struct pros_thread *thread) {
    if (!thread || thread->state == PROS_THREAD_DEAD ||
        thread->state == PROS_THREAD_BLOCKED ||
        !thread_process_runnable(thread))
        return -1;
    if (thread->next || thread->prev || runq_head == thread)
        return -1;

    thread->state = PROS_THREAD_READY;
    thread->next = 0;
    thread->prev = runq_tail;
    if (runq_tail) runq_tail->next = thread;
    else runq_head = thread;
    runq_tail = thread;
    return 0;
}

/* New queue admission takes its own lifetime reference. */
static int thread_enqueue_impl(struct pros_thread *thread) {
    if (thread_reference_get(thread) != 0)
        return -1;
    if (thread_enqueue_link_impl(thread) != 0) {
        (void)thread_reference_put(thread);
        return -1;
    }
    return 0;
}

int thread_enqueue(struct pros_thread *thread) {
    uint64_t flags = pros_ticket_lock_acquire(&scheduler_queue_lock);
    int rc = thread_enqueue_impl(thread);
    pros_ticket_lock_release(&scheduler_queue_lock, flags);
    return rc;
}

/* Requeue a dequeued candidate by transferring, not duplicating, its ref. */
static int thread_enqueue_transferred(struct pros_thread *thread) {
    uint64_t flags = pros_ticket_lock_acquire(&scheduler_queue_lock);
    int rc = thread_enqueue_link_impl(thread);
    pros_ticket_lock_release(&scheduler_queue_lock, flags);
    return rc;
}

/* If process state changed while dequeued, drop the transferred queue ref. */
static int thread_requeue_transferred(struct pros_thread *thread) {
    int rc = thread_enqueue_transferred(thread);
    if (rc != 0) {
        uint64_t flags = pros_ticket_lock_acquire(&scheduler_queue_lock);
        if (thread->state != PROS_THREAD_DEAD)
            thread->state = thread_ineligible_state(thread);
        pros_ticket_lock_release(&scheduler_queue_lock, flags);
        (void)thread_reference_put(thread);
    }
    return rc;
}


static struct pros_thread * thread_dequeue_impl(void) {
    struct pros_thread *thread = runq_head;
    if (!thread) return 0;
    runq_head = thread->next;
    if (runq_head) runq_head->prev = 0;
    else runq_tail = 0;
    thread->next = 0;
    thread->prev = 0;
    return thread;
}
struct pros_thread * thread_dequeue(void) {
    uint64_t flags = pros_ticket_lock_acquire(&scheduler_queue_lock);
    struct pros_thread *rc = thread_dequeue_impl();
    pros_ticket_lock_release(&scheduler_queue_lock, flags);
    return rc;
}


struct pros_thread *thread_current(void) {
    return thread_current_local();
}

int thread_schedule(void) {
    uint64_t irq_flags = pros_irq_save_disable();
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu) {
        pros_irq_restore(irq_flags);
        return -1;
    }
    struct pros_thread *prev =
        (struct pros_thread *)(uintptr_t)cpu->current_thread;
    struct pros_thread *next = 0;

    /*
     * Bound this cooperative scan to the queue population observed under the
     * queue lock. Saved interrupt continuations must remain queued for the
     * IRETQ scheduler; they cannot be resumed by thread_context_switch().
     * A concurrent enqueue may wait until the next scheduling opportunity.
     */
    uint64_t scan_budget = 0u;
    uint64_t scan_flags =
        pros_ticket_lock_acquire(&scheduler_queue_lock);
    for (struct pros_thread *queued = runq_head;
         queued; queued = queued->next) {
        if (scan_budget == UINT64_MAX) {
            pros_ticket_lock_release(&scheduler_queue_lock, scan_flags);
            pros_irq_restore(irq_flags);
            return -1;
        }
        ++scan_budget;
    }
    pros_ticket_lock_release(&scheduler_queue_lock, scan_flags);

    int claimed_candidate = 0;
    for (uint64_t scanned = 0u; scanned < scan_budget; ++scanned) {
        next = thread_dequeue();
        if (!next)
            break;

        if (!thread_process_runnable(next))
            thread_mark_ineligible(next);

        void *invalid_wait_channel = 0;
        struct pros_object *invalid_blocked_object = 0;
        int invalid_frame = 0;
        int defer_to_iret = 0;
        uint64_t candidate_flags =
            pros_ticket_lock_acquire(&scheduler_queue_lock);

        int frame_present = next->interrupt_frame != 0 ||
            next->interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE;
        int frame_valid = !frame_present ||
            thread_saved_interrupt_frame_valid(
                next, next->interrupt_frame,
                (enum pros_interrupt_frame_kind)next->interrupt_frame_kind);

        if (next->state == PROS_THREAD_READY &&
            frame_present && frame_valid) {
            /* Preserve the transferred queue reference while rotating it. */
            defer_to_iret = 1;
        } else if (next->state == PROS_THREAD_READY &&
                   frame_present && !frame_valid) {
            /* A malformed continuation must never reach either restore path. */
            invalid_frame = 1;
            invalid_wait_channel = next->wait_channel;
            invalid_blocked_object =
                __atomic_load_n(&next->blocked_object, __ATOMIC_ACQUIRE);
            next->wait_channel = 0;
            next->interrupt_frame = 0;
            next->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
            next->blocked_syscall = 0;
            next->state = PROS_THREAD_DEAD;
        }

        int claimed = defer_to_iret ? 0 : thread_claim_running(next);
        pros_ticket_lock_release(&scheduler_queue_lock, candidate_flags);

        if (defer_to_iret) {
            (void)thread_requeue_transferred(next);
            continue;
        }

        if (invalid_frame) {
            if (invalid_blocked_object &&
                invalid_blocked_object->type == PROS_OBJECT_IPC)
                (void)ipc_channel_cancel_waiter(
                    (struct pros_ipc_channel *)invalid_blocked_object, next);
            else if (invalid_wait_channel)
                (void)ipc_channel_cancel_waiter(
                    (struct pros_ipc_channel *)invalid_wait_channel, next);
        }

        if (claimed) {
            claimed_candidate = 1;
            break;
        }
        (void)thread_reference_put(next);
    }

    if (!claimed_candidate) {
        pros_irq_restore(irq_flags);
        return -1;
    }

    if (next == prev) {
        /* The same thread was requeued by a wake; retain its CPU reference. */
        (void)thread_reference_put(next);
        pros_irq_restore(irq_flags);
        return -1;
    }

    if (prev && prev->state == PROS_THREAD_RUNNING &&
        thread_enqueue(prev) != 0) {
        (void)thread_requeue_transferred(next);
        pros_irq_restore(irq_flags);
        return -1;
    }

    if (thread_activate_kernel_stack(next) != 0) {
        if (prev && prev->state == PROS_THREAD_READY &&
            thread_remove_queued(prev) == 0)
            (void)thread_claim_running(prev);
        (void)thread_requeue_transferred(next);
        pros_irq_restore(irq_flags);
        return -1;
    }

    if (prev && !thread_defer_cpu_reference_release(cpu, prev)) {
        thread_restore_kernel_stack(prev);
        if (prev->state == PROS_THREAD_READY &&
            thread_remove_queued(prev) == 0)
            (void)thread_claim_running(prev);
        (void)thread_requeue_transferred(next);
        pros_irq_restore(irq_flags);
        return -1;
    }

    if (process_set_current(next->process) != 0 ||
        cpu->current_process != (uint64_t)(uintptr_t)next->process) {
        thread_cancel_deferred_cpu_reference_release(cpu, prev);
        thread_restore_kernel_stack(prev);
        if (prev && prev->state == PROS_THREAD_READY &&
            thread_remove_queued(prev) == 0)
            (void)thread_claim_running(prev);
        (void)thread_requeue_transferred(next);
        pros_irq_restore(irq_flags);
        return -1;
    }

    /*
     * Serialize the final publication with termination/wake. If termination
     * won the race, do not publish a dead candidate as the CPU's current thread.
     */
    uint64_t queue_flags =
        pros_ticket_lock_acquire(&scheduler_queue_lock);
    if (next->state != PROS_THREAD_RUNNING) {
        pros_ticket_lock_release(&scheduler_queue_lock, queue_flags);
        if (prev && prev->state == PROS_THREAD_READY &&
            thread_remove_queued(prev) == 0)
            (void)thread_claim_running(prev);
        if (prev && !thread_interrupt_should_park_after_switch_failure(prev)) {
            thread_cancel_deferred_cpu_reference_release(cpu, prev);
            (void)process_set_current(prev->process);
            thread_restore_kernel_stack(prev);
            (void)thread_requeue_transferred(next);
            pros_irq_restore(irq_flags);
            return -1;
        }

        (void)process_set_current(0);
        if (pros_segment_state_detach_current(prev) != PROS_SEGMENT_STATE_OK)
            for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
        cpu->current_thread = 0u;
        (void)thread_activate_bootstrap_stack();
        (void)thread_requeue_transferred(next);
        pros_irq_restore(irq_flags);
        for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
    }
    /* FS_BASE/KERNEL_GS_BASE are per-CPU architectural state. Switch them
     * under the same scheduler publication lock as current_thread so a
     * concurrent terminate/wake cannot win between MSR restore and publish. */
    if (pros_segment_state_switch(prev, next) != PROS_SEGMENT_STATE_OK)
        for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
    int reused_pending_reference = prev == 0 &&
        thread_take_deferred_cpu_reference(cpu, next);
    cpu->current_thread = (uint64_t)(uintptr_t)next;
    pros_ticket_lock_release(&scheduler_queue_lock, queue_flags);

    /* Reuse the parked CPU reference when this is the same resumed thread;
     * otherwise the dequeued queue reference becomes the CPU owner. */
    if (reused_pending_reference)
        (void)thread_reference_put(next);
    pros_irq_restore(irq_flags);
    return 0;
}
/*
 * In 64-bit mode every interrupt frame includes the five-qword IRETQ tail,
 * including same-CPL kernel interrupts. Both USER and KERNEL continuations
 * are copied into stable storage owned by the interrupted thread; IRETQ
 * restores the saved RSP/SS from that frame. The transient entry stack can
 * therefore be released only after the scheduler has switched away from it.
 */
static int thread_interrupt_frame_valid(
    const struct pros_interrupt_frame *frame,
    enum pros_interrupt_frame_kind frame_kind);

static int thread_kernel_stack_bounds(
    const struct pros_thread *thread, uint64_t *base_out, uint64_t *top_out) {
    if (!thread || !base_out || !top_out || !thread->kernel_stack_base ||
        thread->kernel_stack_size != PROS_THREAD_KERNEL_STACK_SIZE)
        return 0;
    uint64_t base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
    if (base > UINT64_MAX - thread->kernel_stack_size)
        return 0;
    uint64_t top = base + thread->kernel_stack_size;
    if (top <= base || base < 0xFFFF800000000000ULL || (top & 0xFULL) != 0u)
        return 0;
    *base_out = base;
    *top_out = top;
    return 1;
}

/*
 * Validate pointer ownership before dereferencing a saved frame. Captured
 * frames live in exact per-thread storage; first-run synthetic kernel frames
 * are the only other accepted form and must fit wholly inside that thread's
 * guarded stack. No allocator/stack-slot lock is taken under scheduler lock.
 */
static int thread_saved_interrupt_frame_valid(
    const struct pros_thread *thread,
    const struct pros_interrupt_frame *frame,
    enum pros_interrupt_frame_kind frame_kind) {
    if (!thread || !frame)
        return 0;
    if (frame_kind == PROS_INTERRUPT_FRAME_USER) {
        if (frame != &thread->user_interrupt_frame_storage)
            return 0;
        return thread_interrupt_frame_valid(frame, frame_kind);
    }
    if (frame_kind != PROS_INTERRUPT_FRAME_KERNEL)
        return 0;

    uint64_t base = 0u, top = 0u;
    if (!thread_kernel_stack_bounds(thread, &base, &top))
        return 0;
    uint64_t address = (uint64_t)(uintptr_t)frame;
    int stable_storage = frame == &thread->kernel_interrupt_frame_storage;
    int stack_storage = address >= base &&
        address <= top - sizeof(*frame) && (address & 7u) == 0u;
    if (!stable_storage && !stack_storage)
        return 0;

    /* Safe to inspect the frame only after its owner/range is established. */
    return frame->user_rsp >= base && frame->user_rsp <= top &&
           thread_interrupt_frame_valid(frame, frame_kind);
}

/* Clear only after this thread is the live CPU continuation again, or after
 * its saved IRET frame has been copied to the scheduler's return value. */
static void thread_clear_running_interrupt_frame(struct pros_thread *thread) {
    if (!thread)
        return;
    uint64_t flags = pros_ticket_lock_acquire(&scheduler_queue_lock);
    if (thread->state == PROS_THREAD_RUNNING) {
        thread->interrupt_frame = 0;
        thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    }
    pros_ticket_lock_release(&scheduler_queue_lock, flags);
}

static struct pros_interrupt_frame *thread_capture_interrupt_frame(
    struct pros_thread *thread, struct pros_interrupt_frame *frame,
    enum pros_interrupt_frame_kind frame_kind) {
    if (!thread || !frame)
        return 0;
    struct pros_interrupt_frame *destination = 0;
    if (frame_kind == PROS_INTERRUPT_FRAME_USER) {
        destination = &thread->user_interrupt_frame_storage;
    } else if (frame_kind == PROS_INTERRUPT_FRAME_KERNEL) {
        uint64_t base = 0u, top = 0u;
        if (!thread_kernel_stack_bounds(thread, &base, &top) ||
            frame->user_rsp < base || frame->user_rsp > top)
            return 0;
        destination = &thread->kernel_interrupt_frame_storage;
    } else {
        return 0;
    }

    uint64_t *destination_words = (uint64_t *)destination;
    const uint64_t *source = (const uint64_t *)frame;
    for (size_t i = 0; i < sizeof(*destination) / sizeof(uint64_t); ++i)
        destination_words[i] = source[i];
    if (frame_kind == PROS_INTERRUPT_FRAME_USER)
        return &thread->user_interrupt_frame_storage;
    return &thread->kernel_interrupt_frame_storage;
}

static int thread_interrupt_frame_valid(
    const struct pros_interrupt_frame *frame,
    enum pros_interrupt_frame_kind frame_kind) {
    if (!frame) return 0;
    if (frame_kind == PROS_INTERRUPT_FRAME_KERNEL)
        return pros_kernel_iret_frame_valid(
            frame->rip, frame->cs, frame->rflags,
            frame->user_rsp, frame->user_ss,
            (uint64_t)(uintptr_t)__kernel_text_start,
            (uint64_t)(uintptr_t)__kernel_text_end);
    if (frame_kind == PROS_INTERRUPT_FRAME_USER)
        return pros_user_iret_frame_valid(
            frame->rip, frame->cs, frame->rflags,
            frame->user_rsp, frame->user_ss);
    return 0;
}

struct pros_interrupt_frame *thread_schedule_interrupt(
    struct pros_interrupt_frame *current_frame,
    enum pros_interrupt_frame_kind frame_kind) {
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu)
        for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
    struct pros_thread *prev =
        (struct pros_thread *)(uintptr_t)cpu->current_thread;
    if (!current_frame) return current_frame;

    /*
     * Early boot and the kernel's in-place self-tests still execute on the
     * dedicated identity-mapped BSP bootstrap stack, not on the current
     * thread's guarded high-half stack. A timer tick there must advance the
     * clock but must not save that unrelated continuation into a thread or
     * attempt a context switch. The bootstrap stack is deliberately bounded
     * by linker symbols rather than inferred from a guessed stack size.
     */
    if (frame_kind == PROS_INTERRUPT_FRAME_KERNEL) {
        const uint64_t frame_start = (uint64_t)(uintptr_t)current_frame;
        const uint64_t bootstrap_start = (uint64_t)(uintptr_t)stack_bottom;
        const uint64_t bootstrap_end = (uint64_t)(uintptr_t)stack_top;
        if (bootstrap_start < bootstrap_end &&
            bootstrap_end - bootstrap_start >= sizeof(*current_frame) &&
            frame_start >= bootstrap_start &&
            frame_start <= bootstrap_end - sizeof(*current_frame))
            return current_frame;
    }

    if (!thread_interrupt_frame_valid(current_frame, frame_kind)) {
        if (prev) {
            uint64_t queue_flags =
                pros_ticket_lock_acquire(&scheduler_queue_lock);
            void *wait_channel = prev->wait_channel;
            struct pros_object *blocked_object =
                __atomic_load_n(&prev->blocked_object, __ATOMIC_ACQUIRE);
            prev->wait_channel = 0;
            prev->blocked_syscall = 0;
            prev->interrupt_frame = 0;
            prev->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
            prev->state = PROS_THREAD_DEAD;
            pros_ticket_lock_release(&scheduler_queue_lock, queue_flags);
            if (blocked_object &&
                blocked_object->type == PROS_OBJECT_IPC)
                (void)ipc_channel_cancel_waiter(
                    (struct pros_ipc_channel *)blocked_object, prev);
            else if (wait_channel)
                (void)ipc_channel_cancel_waiter(
                    (struct pros_ipc_channel *)wait_channel, prev);
            (void)thread_defer_cpu_reference_release(cpu, prev);
        }
        if (pros_segment_state_detach_current(prev) != PROS_SEGMENT_STATE_OK)
            for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
        cpu->current_thread = 0u;
        (void)thread_activate_bootstrap_stack();
        for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
    }

    if (prev) {
        uint64_t queue_flags =
            pros_ticket_lock_acquire(&scheduler_queue_lock);
        int capture_ok = prev->state != PROS_THREAD_DEAD;
        struct pros_object *blocked_object =
            __atomic_load_n(&prev->blocked_object, __ATOMIC_ACQUIRE);
        void *wait_channel = prev->wait_channel;
        if (capture_ok) {
            prev->interrupt_frame = thread_capture_interrupt_frame(
                prev, current_frame, frame_kind);
            capture_ok = prev->interrupt_frame != 0;
            if (capture_ok)
                prev->interrupt_frame_kind = (uint32_t)frame_kind;
            else
                prev->state = PROS_THREAD_DEAD;
        }
        if (!capture_ok) {
            /* A dead thread must not retain a channel-list registration. */
            prev->wait_channel = 0;
            prev->blocked_syscall = 0;
        }
        uint32_t prev_state = prev->state;
        uint64_t blocked_syscall = prev->blocked_syscall;
        pros_ticket_lock_release(&scheduler_queue_lock, queue_flags);

        if (!capture_ok || prev_state == PROS_THREAD_DEAD) {
            if (blocked_object &&
                blocked_object->type == PROS_OBJECT_IPC)
                (void)ipc_channel_cancel_waiter(
                    (struct pros_ipc_channel *)blocked_object, prev);
            else if (wait_channel)
                (void)ipc_channel_cancel_waiter(
                    (struct pros_ipc_channel *)wait_channel, prev);
            (void)thread_defer_cpu_reference_release(cpu, prev);
            if (pros_segment_state_detach_current(prev) !=
                PROS_SEGMENT_STATE_OK)
                for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
            cpu->current_thread = 0u;
            (void)thread_activate_bootstrap_stack();
            for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
        }

        /* Retry a wake only after the fresh user continuation is published. */
        if (prev_state == PROS_THREAD_BLOCKED && blocked_syscall != 0 &&
            wait_channel != 0 && frame_kind == PROS_INTERRUPT_FRAME_USER) {
            (void)ipc_channel_wake_thread(
                (struct pros_ipc_channel *)wait_channel, prev);
        }
    }

    struct pros_thread *next = 0;
    for (;;) {
        next = thread_dequeue();
        if (!next) {
            if (thread_interrupt_should_park_without_successor(prev)) {
                if (prev->state == PROS_THREAD_RUNNING)
                    thread_mark_ineligible(prev);
                if (prev)
                    (void)thread_defer_cpu_reference_release(cpu, prev);
                if (pros_segment_state_detach_current(prev) !=
                PROS_SEGMENT_STATE_OK)
                for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
            cpu->current_thread = 0u;
                (void)thread_activate_bootstrap_stack();
                for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
            }

            /* The transient frame is returned unchanged; the copied frame is stale. */
            thread_clear_running_interrupt_frame(prev);
            return current_frame;
        }
        if (!thread_process_runnable(next))
            thread_mark_ineligible(next);

        uint64_t candidate_flags =
            pros_ticket_lock_acquire(&scheduler_queue_lock);
        int invalid_candidate = 0;
        void *invalid_wait_channel = 0;
        struct pros_object *invalid_blocked_object = 0;
        if (next->state == PROS_THREAD_READY &&
            ((next->interrupt_frame &&
              !thread_saved_interrupt_frame_valid(
                  next, next->interrupt_frame,
                  (enum pros_interrupt_frame_kind)next->interrupt_frame_kind)) ||
             (!next->interrupt_frame &&
              next->interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE))) {
            invalid_candidate = 1;
            invalid_wait_channel = next->wait_channel;
            invalid_blocked_object =
                __atomic_load_n(&next->blocked_object, __ATOMIC_ACQUIRE);
            next->wait_channel = 0;
            next->interrupt_frame = 0;
            next->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
            next->blocked_syscall = 0;
            next->state = PROS_THREAD_DEAD;
        }
        int claimed = thread_claim_running(next);
        pros_ticket_lock_release(&scheduler_queue_lock, candidate_flags);

        if (invalid_candidate) {
            if (invalid_blocked_object &&
                invalid_blocked_object->type == PROS_OBJECT_IPC)
                (void)ipc_channel_cancel_waiter(
                    (struct pros_ipc_channel *)invalid_blocked_object, next);
            else if (invalid_wait_channel)
                (void)ipc_channel_cancel_waiter(
                    (struct pros_ipc_channel *)invalid_wait_channel, next);
        }
        if (claimed)
            break;
        (void)thread_reference_put(next); /* discard transferred queue ref */
    }

    if (next == prev) {
        uint64_t resume_flags =
            pros_ticket_lock_acquire(&scheduler_queue_lock);
        struct pros_interrupt_frame *resume_frame =
            next->interrupt_frame ? next->interrupt_frame : current_frame;
        next->interrupt_frame = 0;
        next->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
        pros_ticket_lock_release(&scheduler_queue_lock, resume_flags);
        (void)thread_reference_put(next); /* discard duplicate queue ref */
        return resume_frame;
    }

    if (prev && prev->state == PROS_THREAD_RUNNING) {
        if (!thread_process_runnable(prev)) {
            thread_mark_ineligible(prev);
        } else if (thread_enqueue(prev) != 0) {
            (void)thread_requeue_transferred(next);
            thread_clear_running_interrupt_frame(prev);
            return current_frame;
        }
    }

    if (thread_activate_kernel_stack(next) != 0) {
        if (prev && prev->state == PROS_THREAD_READY &&
            thread_remove_queued(prev) == 0)
            (void)thread_claim_running(prev);
        (void)thread_requeue_transferred(next);
        if (thread_interrupt_should_park_after_switch_failure(prev)) {
            thread_mark_ineligible(prev);
            if (prev)
                (void)thread_defer_cpu_reference_release(cpu, prev);
            if (pros_segment_state_detach_current(prev) !=
                PROS_SEGMENT_STATE_OK)
                for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
            cpu->current_thread = 0u;
            (void)thread_activate_bootstrap_stack();
            for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
        }
        thread_restore_kernel_stack(prev);
        thread_clear_running_interrupt_frame(prev);
        return current_frame;
    }

    if (prev && !thread_defer_cpu_reference_release(cpu, prev)) {
        if (prev->state == PROS_THREAD_READY &&
            thread_remove_queued(prev) == 0)
            (void)thread_claim_running(prev);
        (void)thread_requeue_transferred(next);
        if (thread_interrupt_should_park_after_switch_failure(prev)) {
            if (pros_segment_state_detach_current(prev) !=
                PROS_SEGMENT_STATE_OK)
                for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
            cpu->current_thread = 0u;
            (void)process_set_current(0);
            (void)thread_activate_bootstrap_stack();
            for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
        }
        thread_restore_kernel_stack(prev);
        thread_clear_running_interrupt_frame(prev);
        return current_frame;
    }

    if (process_set_current(next->process) != 0 ||
        cpu->current_process != (uint64_t)(uintptr_t)next->process) {
        thread_cancel_deferred_cpu_reference_release(cpu, prev);
        if (prev && prev->state == PROS_THREAD_READY &&
            thread_remove_queued(prev) == 0)
            (void)thread_claim_running(prev);
        (void)thread_requeue_transferred(next);

        if (thread_interrupt_should_park_after_switch_failure(prev)) {
            thread_mark_ineligible(prev);
            if (prev)
                (void)thread_defer_cpu_reference_release(cpu, prev);
            if (pros_segment_state_detach_current(prev) !=
                PROS_SEGMENT_STATE_OK)
                for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
            cpu->current_thread = 0u;
            (void)thread_activate_bootstrap_stack();
            for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
        }
        thread_restore_kernel_stack(prev);
        thread_clear_running_interrupt_frame(prev);
        return current_frame;
    }

    /*
     * Termination and final CPU publication share scheduler_queue_lock.
     * If termination won, never return to the dead candidate's stack.
     */
    uint64_t publish_flags =
        pros_ticket_lock_acquire(&scheduler_queue_lock);
    if (next->state != PROS_THREAD_RUNNING) {
        pros_ticket_lock_release(&scheduler_queue_lock, publish_flags);

        if (prev && prev->state == PROS_THREAD_READY &&
            thread_remove_queued(prev) == 0)
            (void)thread_claim_running(prev);

        if (prev && !thread_interrupt_should_park_after_switch_failure(prev)) {
            thread_cancel_deferred_cpu_reference_release(cpu, prev);
            (void)process_set_current(prev->process);
            thread_restore_kernel_stack(prev);
            thread_clear_running_interrupt_frame(prev);
            (void)thread_requeue_transferred(next);
            return current_frame;
        }

        (void)process_set_current(0);
        if (pros_segment_state_detach_current(prev) !=
            PROS_SEGMENT_STATE_OK)
            for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
        cpu->current_thread = 0u;
        (void)thread_activate_bootstrap_stack();
        (void)thread_requeue_transferred(next);
        for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
    }
    struct pros_interrupt_frame *next_frame = next->interrupt_frame;
    if (!next_frame) {
        /*
         * In 64-bit mode IRETQ always consumes five qwords: RIP, CS, RFLAGS,
         * RSP and SS, even for a same-CPL return. The complete synthetic frame
         * lives at the top of the validated, guarded kernel stack. After IRETQ
         * restores that top, the trampoline installs context.rsp before STI.
         */
        const size_t kernel_frame_size = sizeof(*next_frame);
        const uint64_t first_run_stack_top =
            (uint64_t)(uintptr_t)next->kernel_stack_base +
            next->kernel_stack_size;
        next_frame =
            (struct pros_interrupt_frame *)(uintptr_t)(first_run_stack_top -
                                                       kernel_frame_size);
        if (!pros_kernel_iret_frame_seed(
                (uint64_t *)next_frame, (uint64_t)(uintptr_t)next,
                (uint64_t)(uintptr_t)thread_start_trampoline,
                first_run_stack_top)) {
            /* Drop the publication lock before rollback helpers reacquire it. */
            pros_ticket_lock_release(&scheduler_queue_lock, publish_flags);
            thread_cancel_deferred_cpu_reference_release(cpu, prev);
            (void)thread_requeue_transferred(next);
            if (prev && prev->state == PROS_THREAD_READY &&
                thread_remove_queued(prev) == 0)
                (void)thread_claim_running(prev);
            if (prev) {
                (void)process_set_current(prev->process);
                thread_restore_kernel_stack(prev);
                thread_clear_running_interrupt_frame(prev);
                return current_frame;
            }
            (void)process_set_current(0);
            if (pros_segment_state_detach_current(prev) !=
                PROS_SEGMENT_STATE_OK)
                for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
            cpu->current_thread = 0u;
            (void)thread_activate_bootstrap_stack();
            for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
        }
        next->interrupt_frame = next_frame;
        next->interrupt_frame_kind = PROS_INTERRUPT_FRAME_KERNEL;
    }

    /*
     * The frame pointer is now held in next_frame, which assembly will consume
     * with IRETQ. Clear scheduler metadata before publishing the live CPU owner:
     * the frame storage remains inside the referenced thread object.
     */
    next->interrupt_frame = 0;
    next->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;

    /* The interrupt-driven path publishes the same per-CPU segment pair as
     * the cooperative path, while the final thread state is still locked. */
    if (pros_segment_state_switch(prev, next) != PROS_SEGMENT_STATE_OK) {
        pros_ticket_lock_release(&scheduler_queue_lock, publish_flags);
        for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
    }

    int reused_pending_reference = prev == 0 &&
        thread_take_deferred_cpu_reference(cpu, next);
    cpu->current_thread = (uint64_t)(uintptr_t)next;
    pros_ticket_lock_release(&scheduler_queue_lock, publish_flags);
    if (reused_pending_reference)
        (void)thread_reference_put(next); /* drop duplicate queue reference */
    return next_frame;
}

static int thread_block_impl(void *wait_channel) {
    struct pros_thread *current = thread_current_local();
    if (!current || !wait_channel || current->state != PROS_THREAD_RUNNING ||
        thread_is_queued_locked(current))
        return -1;
    current->wait_channel = wait_channel;
    current->state = PROS_THREAD_BLOCKED;
    return 0;
}
int thread_block(void *wait_channel) {
    uint64_t flags = pros_ticket_lock_acquire(&scheduler_queue_lock);
    int rc = thread_block_impl(wait_channel);
    pros_ticket_lock_release(&scheduler_queue_lock, flags);
    return rc;
}


static int thread_enqueue_impl(struct pros_thread *thread);

static int thread_wake_impl(struct pros_thread *thread) {
    if (!thread || thread->state != PROS_THREAD_BLOCKED ||
        !thread_process_runnable(thread))
        return -1;

    if (thread->blocked_syscall != 0 &&
        (thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
         !thread_saved_interrupt_frame_valid(
             thread, thread->interrupt_frame, PROS_INTERRUPT_FRAME_USER) ||
         thread->interrupt_frame->rip < 2u))
        return -1;

    /*
     * Publish the completed syscall continuation before exposing this thread
     * on the run queue. Save the old words so a failed enqueue leaves the
     * blocked receiver's frame and wake state unchanged.
     */
    uint64_t blocked_syscall = thread->blocked_syscall;
    uint64_t original_rax = 0;
    uint64_t original_rip = 0;
    if (blocked_syscall != 0) {
        original_rax = thread->interrupt_frame->rax;
        original_rip = thread->interrupt_frame->rip;
        thread->interrupt_frame->rax = blocked_syscall;
        thread->interrupt_frame->rip = original_rip - 2u;
    }

    thread->state = PROS_THREAD_READY;
    if (thread_enqueue_impl(thread) != 0) {
        thread->state = PROS_THREAD_BLOCKED;
        if (blocked_syscall != 0) {
            thread->interrupt_frame->rax = original_rax;
            thread->interrupt_frame->rip = original_rip;
        }
        return -1;
    }
    if (blocked_syscall != 0)
        thread->blocked_syscall = 0;
    thread->wait_channel = 0;
    return 0;
}
int thread_wake(struct pros_thread *thread) {
    uint64_t flags = pros_ticket_lock_acquire(&scheduler_queue_lock);
    int rc = thread_wake_impl(thread);
    pros_ticket_lock_release(&scheduler_queue_lock, flags);
    return rc;
}

/*
 * Process quarantine and run-queue ownership are one scheduler transaction.
 * Lock order: thread registry -> scheduler queue. IPC wake retry is performed
 * after releasing scheduler_queue_lock, while registry membership still pins
 * each thread; IPC itself follows channel -> scheduler queue.
 */
int thread_process_quarantine(struct pros_process *process, int enable) {
    if (!process || (enable != 0 && enable != 1))
        return -1;

    uint64_t registry_flags =
        pros_ticket_lock_acquire(&thread_registry_lock);
    uint32_t process_state_value = process_state(process);
    if (process_state_value != PROS_PROCESS_READY &&
        process_state_value != PROS_PROCESS_RUNNING &&
        process_state_value != PROS_PROCESS_BLOCKED) {
        pros_ticket_lock_release(&thread_registry_lock, registry_flags);
        return -1;
    }

    int quarantined = __atomic_load_n(&process->quarantined,
                                      __ATOMIC_ACQUIRE) != 0;
    if (enable && quarantined) {
        pros_ticket_lock_release(&thread_registry_lock, registry_flags);
        return 0;
    }
    if (!enable && !quarantined) {
        int restore_pending = 0;
        for (struct pros_thread *thread = thread_registry; thread;
             thread = thread->registry_next) {
            if (thread->process == process &&
                thread->quarantine_saved_valid) {
                restore_pending = 1;
                break;
            }
        }
        if (!restore_pending) {
            pros_ticket_lock_release(&thread_registry_lock, registry_flags);
            return -1;
        }
    }

    uint64_t queue_flags =
        pros_ticket_lock_acquire(&scheduler_queue_lock);
    int result = 0;

    if (enable) {
        if (process_state_value == PROS_PROCESS_READY ||
            process_state_value == PROS_PROCESS_RUNNING)
            process->quarantine_previous_state =
                (uint8_t)process_state_value + 1u;
        else
            process->quarantine_previous_state = 0u;

        __atomic_store_n(&process->quarantined, 1u, __ATOMIC_RELEASE);
        if (process_state_value == PROS_PROCESS_READY ||
            process_state_value == PROS_PROCESS_RUNNING)
            __atomic_store_n(&process->state, PROS_PROCESS_BLOCKED,
                             __ATOMIC_RELEASE);

        for (struct pros_thread *thread = thread_registry; thread;
             thread = thread->registry_next) {
            if (thread->process != process ||
                thread->state == PROS_THREAD_DEAD ||
                thread->quarantine_saved_valid)
                continue;

            uint32_t old_state = thread->state;
            if (old_state != PROS_THREAD_READY &&
                old_state != PROS_THREAD_RUNNING &&
                old_state != PROS_THREAD_BLOCKED)
                continue;

            thread->quarantine_saved_state = old_state;
            thread->quarantine_saved_valid = 1u;
            if (old_state == PROS_THREAD_READY &&
                thread_is_queued_locked(thread) &&
                thread_remove_queued_impl(thread) != 0) {
                /*
                 * Queue membership was observed but could not be unlinked.
                 * Fail closed: keep the process quarantined, make this thread
                 * ineligible, and preserve saved state for a later restore
                 * retry after any stale queue entry has been drained.
                 */
                __atomic_store_n(&thread->state, PROS_THREAD_BLOCKED,
                                 __ATOMIC_RELEASE);
                result = -1;
                continue;
            }
            if (old_state == PROS_THREAD_READY ||
                old_state == PROS_THREAD_RUNNING)
                __atomic_store_n(&thread->state, PROS_THREAD_BLOCKED,
                                 __ATOMIC_RELEASE);
        }
    } else {
        uint8_t previous_process_state = process->quarantine_previous_state;
        if ((previous_process_state != 0u &&
             previous_process_state != (PROS_PROCESS_READY + 1u) &&
             previous_process_state != (PROS_PROCESS_RUNNING + 1u)) ||
            (previous_process_state != 0u &&
             process_state_value != PROS_PROCESS_BLOCKED &&
             process_state_value !=
                 ((uint32_t)previous_process_state - 1u))) {
            pros_ticket_lock_release(&scheduler_queue_lock, queue_flags);
            pros_ticket_lock_release(&thread_registry_lock, registry_flags);
            return -1;
        }

        /*
         * Retain the original state until all saved threads are restored.
         * A failed queue admission can then be retried without confusing this
         * partially restored process with one that was originally BLOCKED.
         */
        __atomic_store_n(&process->quarantined, 0u, __ATOMIC_RELEASE);
        if (previous_process_state != 0u)
            __atomic_store_n(&process->state,
                (uint32_t)previous_process_state - 1u, __ATOMIC_RELEASE);

        struct pros_thread *current = thread_current_local();
        for (struct pros_thread *thread = thread_registry; thread;
             thread = thread->registry_next) {
            if (thread->process != process ||
                !thread->quarantine_saved_valid)
                continue;

            uint32_t saved_state = thread->quarantine_saved_state;
            if (thread->state == PROS_THREAD_DEAD) {
                thread->quarantine_saved_valid = 0u;
                thread->quarantine_saved_state = PROS_THREAD_NEW;
                continue;
            }

            /*
             * A process that was already BLOCKED before quarantine must stay
             * blocked after quarantine is cleared. Its threads may have been
             * transiently READY when the process-level block was published;
             * never try to enqueue them while the process remains ineligible.
             */
            if (previous_process_state == 0u) {
                if (saved_state == PROS_THREAD_READY ||
                    saved_state == PROS_THREAD_RUNNING)
                    __atomic_store_n(&thread->state, PROS_THREAD_BLOCKED,
                                     __ATOMIC_RELEASE);
                thread->quarantine_saved_valid = 0u;
                thread->quarantine_saved_state = PROS_THREAD_NEW;
                continue;
            }

            if (saved_state == PROS_THREAD_READY ||
                saved_state == PROS_THREAD_RUNNING) {
                if (thread == current && saved_state == PROS_THREAD_RUNNING) {
                    __atomic_store_n(&thread->state, PROS_THREAD_RUNNING,
                                     __ATOMIC_RELEASE);
                } else if (thread->state == PROS_THREAD_BLOCKED &&
                           thread->wait_channel == 0) {
                    __atomic_store_n(&thread->state, PROS_THREAD_READY,
                                     __ATOMIC_RELEASE);
                    if (thread_enqueue_impl(thread) != 0) {
                        __atomic_store_n(&thread->state, PROS_THREAD_BLOCKED,
                                         __ATOMIC_RELEASE);
                        result = -1;
                        continue; /* Preserve the saved state for safe retry. */
                    }
                }
            }

            thread->quarantine_saved_valid = 0u;
            thread->quarantine_saved_state = PROS_THREAD_NEW;
        }
    }

    if (!enable && result == 0)
        process->quarantine_previous_state = 0u;

    pros_ticket_lock_release(&scheduler_queue_lock, queue_flags);

    /*
     * A wake arriving during quarantine leaves the IPC waiter registered.
     * Retry after clearing the process flag; channel->scheduler lock ordering
     * is preserved and the registry lock pins each waiter during the retry.
     */
    if (!enable) {
        for (struct pros_thread *thread = thread_registry; thread;
             thread = thread->registry_next) {
            if (thread->process == process &&
                thread->state == PROS_THREAD_BLOCKED &&
                thread->wait_channel != 0) {
                (void)ipc_channel_wake_thread(
                    (struct pros_ipc_channel *)thread->wait_channel, thread);
            }
        }
    }

    pros_ticket_lock_release(&thread_registry_lock, registry_flags);
    return result;
}


static void thread_kernel_selftest_entry(void) { }

int thread_kernel_selftest(void) {

    static struct pros_thread probe;
    if (probe.registry_next || probe.kernel_stack_base) return -1;

    if (thread_init_kernel(&probe, UINT64_MAX,
                           (uint64_t)(uintptr_t)thread_kernel_selftest_entry) != 0)
        return -2;

    if (probe.process || probe.owner_kind != PROS_THREAD_OWNER_KERNEL ||
        probe.state != PROS_THREAD_NEW ||
        !thread_kernel_stack_valid(&probe))
        return -3;

    /* Reject owner/process mismatches before they can enter the run queue. */

    struct pros_process *saved_process = process_current();
    if (!saved_process) return -4;
    probe.process = saved_process;
    if (thread_process_runnable(&probe)) return -4;
    probe.process = 0;
    probe.owner_kind = UINT32_MAX;
    if (thread_process_runnable(&probe)) return -4;
    probe.owner_kind = PROS_THREAD_OWNER_KERNEL;
    if (thread_init(&probe, 0, UINT64_MAX - 1u,
                    (uint64_t)(uintptr_t)thread_kernel_selftest_entry) == 0)
        return -4;
    if (thread_set_state(&probe, PROS_THREAD_READY) != 0 ||
        !thread_process_runnable(&probe) ||
        thread_enqueue(&probe) != 0 ||
        !thread_is_queued(&probe) ||
        thread_remove_queued(&probe) != 0 ||
        thread_state(&probe) != PROS_THREAD_READY ||
        thread_reference_count(&probe) != 1u)
        return -4;

    /* Dequeue transfers the queue reference to the scheduler candidate. */
    if (thread_enqueue(&probe) != 0 ||
        thread_reference_count(&probe) != 2u ||
        thread_dequeue() != &probe ||
        thread_reference_count(&probe) != 2u ||
        thread_reference_put(&probe) != 0 ||
        thread_reference_count(&probe) != 1u)
        return -4;

    /* Both scheduler rollback paths must preserve a blocked kernel owner. */
    probe.state = PROS_THREAD_BLOCKED;
    if (thread_ineligible_state(&probe) != PROS_THREAD_BLOCKED ||
        thread_can_resume_interrupted(&probe))
        return -5;
    probe.state = PROS_THREAD_RUNNING;
    if (!thread_can_resume_interrupted(&probe))
        return -5;
    if (thread_interrupt_should_park_without_successor(&probe) ||
        thread_interrupt_should_park_after_switch_failure(&probe))
        return -5;
    probe.state = PROS_THREAD_BLOCKED;
    if (!thread_interrupt_should_park_without_successor(&probe) ||
        !thread_interrupt_should_park_after_switch_failure(&probe))
        return -5;
    probe.state = PROS_THREAD_RUNNING;
    probe.owner_kind = UINT32_MAX;
    if (!thread_interrupt_should_park_without_successor(&probe) ||
        !thread_interrupt_should_park_after_switch_failure(&probe))
        return -5;
    probe.state = PROS_THREAD_BLOCKED;
    probe.owner_kind = UINT32_MAX;
    if (thread_ineligible_state(&probe) != PROS_THREAD_DEAD)
        return -5;
    probe.owner_kind = PROS_THREAD_OWNER_KERNEL;

    /* A blocked kernel worker must remain eligible for a later wake. */
    probe.state = PROS_THREAD_BLOCKED;
    if (thread_wake(&probe) != 0 ||
        probe.state != PROS_THREAD_READY ||
        !thread_is_queued(&probe) ||
        thread_remove_queued(&probe) != 0)
        return -5;

    /*
     * CPL3 capture must copy the complete 20-qword IRET frame into storage
     * owned by this thread, including the user RSP/SS tail.
     */
    struct pros_interrupt_frame capture_source = {0};
    capture_source.rax = 0x11u;
    capture_source.rip = 0x4002u;
    capture_source.cs = 0x1Bu;
    capture_source.rflags = 0x202u;
    capture_source.user_rsp = 0x70001230u;
    capture_source.user_ss = 0x23u;
    struct pros_interrupt_frame *captured =
        thread_capture_interrupt_frame(&probe, &capture_source,
                                       PROS_INTERRUPT_FRAME_USER);
    if (captured != &probe.user_interrupt_frame_storage ||
        captured->rax != capture_source.rax ||
        captured->rip != capture_source.rip ||
        captured->cs != capture_source.cs ||
        captured->rflags != capture_source.rflags ||
        captured->user_rsp != capture_source.user_rsp ||
        captured->user_ss != capture_source.user_ss ||
        !thread_interrupt_frame_valid(captured, PROS_INTERRUPT_FRAME_USER))
        return -60;
    capture_source.user_rsp = 0x70005678u;
    if (captured->user_rsp != 0x70001230u)
        return -61;

    /*
     * Captured CPL0 frames must also be copied into stable thread-owned
     * storage. The saved RSP must remain inside the owning kernel stack.
     */
    uint64_t probe_stack_base =
        (uint64_t)(uintptr_t)probe.kernel_stack_base;
    if (!thread_kernel_stack_valid(&probe) ||
        probe_stack_base > UINT64_MAX - probe.kernel_stack_size)
        return -62;
    capture_source.rip = (uint64_t)(uintptr_t)thread_start_trampoline;
    capture_source.cs = 0x08u;
    capture_source.rflags = 0x202u;
    capture_source.user_rsp = probe_stack_base + PROS_THREAD_KERNEL_STACK_SIZE;
    capture_source.user_ss = 0x10u;
    captured = thread_capture_interrupt_frame(
        &probe, &capture_source, PROS_INTERRUPT_FRAME_KERNEL);
    if (captured != &probe.kernel_interrupt_frame_storage ||
        captured->rip != capture_source.rip ||
        captured->user_rsp != capture_source.user_rsp ||
        !thread_saved_interrupt_frame_valid(
            &probe, captured, PROS_INTERRUPT_FRAME_KERNEL) ||
        thread_saved_interrupt_frame_valid(
            &probe, &capture_source, PROS_INTERRUPT_FRAME_KERNEL))
        return -62;
    capture_source.user_rsp = probe_stack_base - 8u;
    if (thread_capture_interrupt_frame(
            &probe, &capture_source, PROS_INTERRUPT_FRAME_KERNEL) != 0)
        return -63;

    /*
     * A blocked user syscall must be repaired before queue publication, and
     * an enqueue rejection must restore the original continuation exactly.
     */
    struct pros_interrupt_frame *wake_frame = &probe.user_interrupt_frame_storage;
    probe.owner_kind = PROS_THREAD_OWNER_PROCESS;
    probe.process = saved_process;
    probe.state = PROS_THREAD_BLOCKED;
    probe.interrupt_frame = 0;
    probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    probe.wait_channel = &probe;
    probe.blocked_syscall = 0x55u;

    /*
     * Model a sender arriving after waiter registration but before the
     * scheduler has copied the CPL3 frame. Wake must leave the waiter blocked;
     * once the stable frame is published, retry must complete exactly once.
     */
    if (thread_wake(&probe) == 0 ||
        probe.state != PROS_THREAD_BLOCKED ||
        probe.blocked_syscall != 0x55u ||
        probe.wait_channel != &probe ||
        thread_is_queued(&probe))
        return -64;

    probe.interrupt_frame = wake_frame;
    probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    *wake_frame = (struct pros_interrupt_frame){0};
    wake_frame->rip = 0x1002u;
    wake_frame->cs = 0x1Bu;
    wake_frame->rflags = 0x202u;
    wake_frame->user_rsp = 0x70000000u;
    wake_frame->user_ss = 0x23u;
    wake_frame->rax = 0xDEADBEEFu;
    if (thread_wake(&probe) != 0 ||
        probe.state != PROS_THREAD_READY ||
        probe.blocked_syscall != 0 ||
        wake_frame->rax != 0x55u ||
        wake_frame->rip != 0x1000u ||
        probe.wait_channel != 0 ||
        !thread_is_queued(&probe) ||
        thread_remove_queued(&probe) != 0)
        return -65;

    /* Re-arm the probe to test rollback when queue insertion itself fails. */
    probe.state = PROS_THREAD_BLOCKED;
    probe.interrupt_frame = wake_frame;
    probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    probe.wait_channel = &probe;
    probe.blocked_syscall = 0x55u;
    *wake_frame = (struct pros_interrupt_frame){0};
    wake_frame->rip = 0x1002u;
    wake_frame->cs = 0x1Bu;
    wake_frame->rflags = 0x202u;
    wake_frame->user_rsp = 0x70000000u;
    wake_frame->user_ss = 0x23u;
    wake_frame->rax = 0xDEADBEEFu;
    probe.next = &probe; /* Force thread_enqueue() to reject this attempt. */
    if (thread_wake(&probe) == 0 ||
        probe.state != PROS_THREAD_BLOCKED ||
        probe.blocked_syscall != 0x55u ||
        wake_frame->rax != 0xDEADBEEFu ||
        wake_frame->rip != 0x1002u ||
        probe.wait_channel != &probe)
        return -66;
    probe.next = 0;
    if (thread_wake(&probe) != 0 ||
        probe.state != PROS_THREAD_READY ||
        probe.blocked_syscall != 0 ||
        wake_frame->rax != 0x55u ||
        wake_frame->rip != 0x1000u ||
        probe.wait_channel != 0 ||
        !thread_is_queued(&probe) ||
        thread_remove_queued(&probe) != 0)
        return -67;

    probe.owner_kind = PROS_THREAD_OWNER_KERNEL;
    probe.process = 0;
    probe.state = PROS_THREAD_BLOCKED;
    probe.interrupt_frame = 0;
    probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    probe.wait_channel = 0;
    probe.blocked_syscall = 0;

    /*
     * Kernel workers must execute with the kernel page tables, not retain the
     * outgoing user process context. Restore the original process afterwards.
     */

    if (process_set_current(0) != 0 || process_current() != 0)
        return -68;

    if (process_set_current(saved_process) != 0 ||
        process_current() != saved_process)
        return -69;

    probe.state = PROS_THREAD_DEAD;
    if (kernel_cpu_get_kernel_stack() ==
        (uint64_t)(uintptr_t)probe.kernel_stack_base + probe.kernel_stack_size)
        return -7;

    /* An outstanding IPC-style reference must prevent final stack reclamation. */
    if (thread_reference_get(&probe) != 0 ||
        thread_reference_count(&probe) != 2u ||
        thread_reap_kernel(&probe) == 0 ||
        thread_reference_put(&probe) != 0 ||
        thread_reference_count(&probe) != 1u)
        return -8;

    if (thread_reap_kernel(&probe) != 0)
        return -90;
    if (probe.registry_next)
        return -91;
    if (probe.kernel_stack_base)
        return -92;
    if (probe.kernel_stack_size)
        return -93;

    return 0;
}

uint64_t thread_runnable_count(void) {
    uint64_t count = 0;
    uint64_t flags = pros_ticket_lock_acquire(&thread_registry_lock);
    for (struct pros_thread *thread = thread_registry; thread; thread = thread->registry_next)
        if (thread_process_runnable(thread) &&
            (thread->state == PROS_THREAD_READY || thread->state == PROS_THREAD_RUNNING))
            ++count;
    pros_ticket_lock_release(&thread_registry_lock, flags);
    return count;
}

uint64_t thread_blocked_count(void) {
    uint64_t count = 0;
    uint64_t flags = pros_ticket_lock_acquire(&thread_registry_lock);
    for (struct pros_thread *thread = thread_registry; thread; thread = thread->registry_next)
        if (thread->state == PROS_THREAD_BLOCKED)
            ++count;
    pros_ticket_lock_release(&thread_registry_lock, flags);
    return count;
}

uint64_t thread_dead_count(void) {
    uint64_t count = 0;
    uint64_t flags = pros_ticket_lock_acquire(&thread_registry_lock);
    for (struct pros_thread *thread = thread_registry; thread; thread = thread->registry_next)
        if (thread->state == PROS_THREAD_DEAD)
            ++count;
    pros_ticket_lock_release(&thread_registry_lock, flags);
    return count;
}

int thread_has_runnable(void) {
    uint64_t flags = pros_ticket_lock_acquire(&scheduler_queue_lock);
    int found = 0;
    for (struct pros_thread *thread = runq_head; thread; thread = thread->next)
        if (thread_process_runnable(thread)) {
            found = 1;
            break;
        }
    pros_ticket_lock_release(&scheduler_queue_lock, flags);
    return found;
}

int thread_schedule_preempt(void) {
    /*
     * Keep local maskable interrupts disabled across both scheduler-state
     * publication and the actual stack switch. thread_schedule() nests the
     * same IRQ-save contract; because IF is already clear, its restore cannot
     * reopen the window before thread_context_switch().
     *
     * The saved flags live on this thread's stack. They are restored only
     * when this thread is later resumed by the context switch, preserving
     * the caller's original IF state on every thread independently.
     */
    uint64_t irq_flags = pros_irq_save_disable();
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu) {
        pros_irq_restore(irq_flags);
        return -1;
    }

    struct pros_thread *prev =
        (struct pros_thread *)(uintptr_t)cpu->current_thread;
    if (thread_schedule() != 0) {
        pros_irq_restore(irq_flags);
        return -1;
    }

    struct pros_thread *next =
        (struct pros_thread *)(uintptr_t)cpu->current_thread;
    if (prev != next)
        thread_context_switch(prev, next);

    pros_irq_restore(irq_flags);
    return 0;
}
