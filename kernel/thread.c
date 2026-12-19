#include <stddef.h>
#include "thread.h"
#include "ipc.h"
#include "heap.h"
#include "memory.h"
#include "paging.h"
#include "../include/abi/syscall.h"

static struct pros_thread *runq_head;
static struct pros_thread *runq_tail;
static struct pros_thread *current_thread;
static struct pros_thread *thread_registry;

extern int cpu_set_kernel_stack(uint64_t stack_top);
extern uint64_t cpu_get_kernel_stack(void);
extern char stack_top[];

#define PROS_THREAD_STACK_ARENA_BASE 0xFFFF800800000000ULL
#define PROS_THREAD_STACK_SLOT_PAGES 6ULL
#define PROS_THREAD_STACK_SLOT_COUNT 64u
#define PROS_THREAD_STACK_PAGE_COUNT 4u

/* Single-CPU allocator until scheduler/run-queue locking is implemented. */
static uint64_t thread_stack_slots[(PROS_THREAD_STACK_SLOT_COUNT + 63u) / 64u];

static int thread_kernel_stack_allocate(struct pros_thread *thread) {
    uint32_t slot = PROS_THREAD_STACK_SLOT_COUNT;
    for (uint32_t i = 0; i < PROS_THREAD_STACK_SLOT_COUNT; ++i) {
        uint64_t mask = 1ULL << (i & 63u);
        if (!(thread_stack_slots[i >> 6] & mask)) {
            thread_stack_slots[i >> 6] |= mask;
            slot = i;
            break;
        }
    }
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
    thread_stack_slots[slot >> 6] &= ~(1ULL << (slot & 63u));
    return -1;
}

static int thread_kernel_stack_valid(const struct pros_thread *thread) {
    if (!thread || thread->kernel_stack_slot >= PROS_THREAD_STACK_SLOT_COUNT ||
        !thread->kernel_stack_base ||
        thread->kernel_stack_size != PROS_THREAD_KERNEL_STACK_SIZE)
        return 0;

    uint32_t slot = thread->kernel_stack_slot;
    if (!(thread_stack_slots[slot >> 6] & (1ULL << (slot & 63u))))
        return 0;

    uint64_t slot_base = PROS_THREAD_STACK_ARENA_BASE +
                         (uint64_t)slot * PROS_THREAD_STACK_SLOT_PAGES *
                         PROSENJIT_PAGE_SIZE;
    uint64_t expected_base = slot_base + PROSENJIT_PAGE_SIZE;
    if ((uint64_t)(uintptr_t)thread->kernel_stack_base != expected_base ||
        paging_translate(slot_base) != 0u ||
        paging_translate(slot_base + 5u * PROSENJIT_PAGE_SIZE) != 0u)
        return 0;

    for (uint32_t i = 0; i < PROS_THREAD_STACK_PAGE_COUNT; ++i) {
        uint64_t page = thread->kernel_stack_pages[i];
        uint64_t va = expected_base + (uint64_t)i * PROSENJIT_PAGE_SIZE;
        if (!page || paging_translate(va) != page ||
            !physical_page_is_allocated(page))
            return 0;

        /*
         * Each virtual stack page must own a distinct physical frame.
         * Otherwise the release loop could free one frame more than once,
         * and a later allocator user could receive a still-mapped alias.
         */
        for (uint32_t j = 0; j < i; ++j)
            if (thread->kernel_stack_pages[j] == page)
                return 0;
    }
    return 1;
}

/*
 * Commit half of stack release. Call only after every stack in the owning
 * reap transaction has passed thread_kernel_stack_valid(). The paging and
 * physical-free primitives are void interfaces; validation is kept out of
 * this phase so a late check cannot interrupt a multi-thread reap.
 */
static void thread_kernel_stack_release_validated(struct pros_thread *thread) {
    uint32_t slot = thread->kernel_stack_slot;
    uint64_t stack_base = (uint64_t)(uintptr_t)thread->kernel_stack_base;

    for (uint32_t i = 0; i < PROS_THREAD_STACK_PAGE_COUNT; ++i) {
        uint64_t va = stack_base + (uint64_t)i * PROSENJIT_PAGE_SIZE;
        paging_unmap_page(va);
        physical_page_free(thread->kernel_stack_pages[i]);
        thread->kernel_stack_pages[i] = 0u;
    }
    thread_stack_slots[slot >> 6] &= ~(1ULL << (slot & 63u));
    thread->kernel_stack_base = 0;
    thread->kernel_stack_size = 0;
    thread->kernel_stack_slot = PROS_THREAD_STACK_SLOT_COUNT;
}

static int thread_kernel_stack_release(struct pros_thread *thread) {
    if (!thread_kernel_stack_valid(thread)) return -1;
    thread_kernel_stack_release_validated(thread);
    return 0;
}

/*
 * Publish only a validated, owned supervisor stack as the TSS privilege-entry
 * stack. CPL3 INT 0x80 now uses IST=0 and therefore enters through this RSP0;
 * the timer IRQ remains on its current interrupt-entry path.
 */
static int thread_activate_kernel_stack(const struct pros_thread *thread) {
    /*
     * RSP0 is a privilege-boundary target, not merely a saved context value.
     * Require the complete guarded stack ownership/mapping invariant before
     * publishing it to the CPU's TSS.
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

    return cpu_set_kernel_stack(top);
}

static int thread_activate_bootstrap_stack(void) {
    uint64_t top = (uint64_t)(uintptr_t)stack_top;
    if (!top || (top & 0xFULL) != 0)
        return -1;
    return cpu_set_kernel_stack(top);
}

static void thread_restore_kernel_stack(const struct pros_thread *thread) {
    if (thread && thread_activate_kernel_stack(thread) == 0)
        return;
    (void)thread_activate_bootstrap_stack();
}

/* Queue membership and thread state must change as one scheduler operation. */
static int thread_is_queued(const struct pros_thread *thread) {
    return thread && (thread == runq_head || thread->next || thread->prev);
}

/* Unlink a specific queued thread without disturbing other runnable entries. */
int thread_remove_queued(struct pros_thread *thread) {
    uint64_t irq_flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(irq_flags) :: "memory");

    int rc = -1;
    if (thread) {
        struct pros_thread *it = runq_head;
        while (it && it != thread) it = it->next;
        if (it) {
            if (it->prev) it->prev->next = it->next;
            else runq_head = it->next;
            if (it->next) it->next->prev = it->prev;
            else runq_tail = it->prev;
            it->next = 0;
            it->prev = 0;
            rc = 0;
        }
    }

    /* Preserve the caller's interrupt state on every success/failure path. */
    if (irq_flags & (1ull << 9))
        __asm__ volatile ("sti" ::: "memory");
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
    /*
     * A process claimed for wait/reap is no longer executable or wakeable.
     * The claim is published under process_lifetime_lock; scheduler paths
     * observe it here before placing any owned thread back on the run queue.
     */
    if (process->quarantined || process->reaping ||
        (state != PROS_PROCESS_READY && state != PROS_PROCESS_RUNNING))
        return 0;
    return 1;
}

/* Preserve a kernel worker's BLOCKED state so a later wake can requeue it. */
static uint32_t thread_ineligible_state(struct pros_thread *thread) {
    if (thread && thread->owner_kind == PROS_THREAD_OWNER_KERNEL &&
        !thread->process)
        return PROS_THREAD_BLOCKED;
    if (!thread || thread->owner_kind != PROS_THREAD_OWNER_PROCESS ||
        !thread->process)
        return PROS_THREAD_DEAD;
    uint32_t state = process_state(thread->process);
    if (thread->process->quarantined) {
        /* Remember only scheduler-stopped runnable threads. Existing IPC or
         * kernel waits retain their own waiter ownership and must not resume. */
        if ((thread->state == PROS_THREAD_READY ||
             thread->state == PROS_THREAD_RUNNING) &&
            !thread->wait_channel && !thread->blocked_object &&
            thread->blocked_syscall == 0u)
            thread->quarantine_stopped = 1u;
        return PROS_THREAD_BLOCKED;
    }
    return state == PROS_PROCESS_BLOCKED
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
    thread->state = PROS_THREAD_DEAD;
    current_thread = 0;
    (void)thread_activate_bootstrap_stack();
    for (;;) __asm__ volatile ("cli; hlt");
}
extern void thread_start_trampoline(void);

int thread_manager_init(void) {
    runq_head = 0;
    runq_tail = 0;
    current_thread = 0;
    thread_registry = 0;
    for (uint32_t i = 0; i < (PROS_THREAD_STACK_SLOT_COUNT + 63u) / 64u; ++i)
        thread_stack_slots[i] = 0u;
    return 0;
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
    if (process && (process->reaping || process->quarantined ||
                    process_state(process) == PROS_PROCESS_DEAD ||
                    process_state(process) == PROS_PROCESS_ZOMBIE))
        return -1;
    for (struct pros_thread *existing = thread_registry; existing; existing = existing->registry_next) {
        /* Registry nodes are embedded in caller-owned thread objects. Reusing
         * an already-registered object would overwrite registry_next and can
         * detach the remainder of the registry (or create a self-cycle). */
        if (existing == thread)
            return -1;
        if (existing->tid == tid && existing->state != PROS_THREAD_DEAD)
            return -1;
    }

    if (thread_kernel_stack_allocate(thread) != 0) return -1;
    uint64_t stack_top = (uint64_t)(uintptr_t)thread->kernel_stack_base +
                         thread->kernel_stack_size;

    thread->tid = tid;
    thread->process = process;
    thread->owner_kind = owner_kind;
    thread->state = PROS_THREAD_NEW;
    thread->priority = 0;
    thread->entry = entry;
    thread->interrupt_frame = 0;
    thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    for (size_t i = 0; i < sizeof(thread->user_interrupt_frame_storage) / sizeof(uint64_t); ++i)
        ((uint64_t *)&thread->user_interrupt_frame_storage)[i] = 0;
    thread->wait_channel = 0;
    thread->blocked_object = 0;
    thread->blocked_syscall = 0;
    thread->quarantine_stopped = 0u;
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
    thread->registry_next = thread_registry;
    thread_registry = thread;
    return 0;
}

int thread_init(struct pros_thread *thread, struct pros_process *process,
                uint64_t tid, uint64_t entry) {
    return thread_initialize(thread, process, PROS_THREAD_OWNER_PROCESS,
                             tid, entry);
}

/*
 * The first user frame is a privilege-boundary object, not a kernel bootstrap
 * context. Only the authorized init-image loader can set exec_authorized;
 * consume it once after the thread and its supervisor stack are constructed.
 */
int thread_init_user(struct pros_thread *thread, struct pros_process *process,
                     uint64_t tid) {
    uint64_t entry_physical = 0u, entry_flags = 0u;
    uint64_t stack_physical = 0u, stack_flags = 0u;
    if (!thread || !process || process->exec_authorized != 1u ||
        (process_state(process) != PROS_PROCESS_READY &&
         process_state(process) != PROS_PROCESS_RUNNING) ||
        process->user_entry == 0u || process->user_stack_top == 0u ||
        process->user_stack_top >= 0x0000800000000000ULL ||
        (process->user_stack_top & 0xFULL) != 0u)
        return -1;

    if (address_space_translate_user(&process->address_space,
            process->user_entry, &entry_physical, &entry_flags) != 0 ||
        !(entry_flags & PROSENJIT_PAGE_USER) ||
        (entry_flags & (PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX)) != 0u)
        return -1;

    if (address_space_translate_user(&process->address_space,
            process->user_stack_top - 1u, &stack_physical,
            &stack_flags) != 0 ||
        !(stack_flags & PROSENJIT_PAGE_USER) ||
        !(stack_flags & PROSENJIT_PAGE_WRITABLE) ||
        !(stack_flags & PROSENJIT_PAGE_NX) ||
        address_space_validate_user_range(&process->address_space,
            process->user_stack_top - 1u, 1u, 1) != 0)
        return -1;

    if (thread_initialize(thread, process, PROS_THREAD_OWNER_PROCESS,
                          tid, process->user_entry) != 0)
        return -1;

    struct pros_interrupt_frame *frame =
        &thread->user_interrupt_frame_storage;
    frame->rip = process->user_entry;
    frame->cs = 0x1Bu;
    frame->rflags = 0x202u;
    frame->user_rsp = process->user_stack_top;
    frame->user_ss = 0x23u;
    thread->interrupt_frame = frame;
    thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    process->exec_authorized = 0u;
    return 0;
}

int thread_init_kernel(struct pros_thread *thread, uint64_t tid,
                       uint64_t entry) {
    return thread_initialize(thread, 0, PROS_THREAD_OWNER_KERNEL, tid, entry);
}

int thread_process_is_current(const struct pros_process *process) {
    return process && current_thread && current_thread->process == process;
}

int thread_process_has_live(const struct pros_process *process) {
    if (!process) return 0;
    for (struct pros_thread *thread = thread_registry; thread; thread = thread->registry_next)
        if (thread->process == process && thread->state != PROS_THREAD_DEAD)
            return 1;
    return 0;
}

int thread_process_reapable(const struct pros_process *process) {
    if (!process || thread_process_is_current(process) ||
        thread_process_has_live(process)) return 0;
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process == process &&
            (thread->state != PROS_THREAD_DEAD || thread->wait_channel ||
             thread_is_queued(thread))) return 0;
    }
    return 1;
}

/*
 * Check every blocked-object ownership edge before process termination starts.
 * Callers may use this before changing address-space state; the termination
 * routine repeats the check immediately before its mutation phase.
 */
int thread_process_termination_preflight(const struct pros_process *process) {
    if (!process) return -1;
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process != process)
            continue;
        /*
         * A dead thread must have relinquished both an active waiter edge and
         * any post-wake continuation pin. A non-dead receiver may temporarily
         * retain the channel after its waiter entry is removed: thread_wake()
         * clears wait_channel/blocked_syscall, while the resumed syscall owns
         * blocked_object until it retries IPC_RECEIVE.
         */
        if (thread->state == PROS_THREAD_DEAD &&
            (thread->wait_channel || thread->blocked_object ||
             thread->blocked_syscall))
            return -1;
        if (thread->blocked_object &&
            __atomic_load_n(&thread->blocked_object->refcount,
                            __ATOMIC_ACQUIRE) == 0u)
            return -1;
        if (thread->blocked_object) {
            if (thread->wait_channel) {
                /* Active wait: the object pin and exactly one waiter edge
                 * must identify the same IPC receive operation. */
                if ((void *)thread->blocked_object != thread->wait_channel ||
                    thread->blocked_object->type != PROS_OBJECT_IPC ||
                    thread->blocked_syscall != PROSENJIT_SYS_IPC_RECEIVE ||
                    ipc_channel_has_waiter(
                        (struct pros_ipc_channel *)thread->wait_channel,
                        thread) != PROSENJIT_IPC_OK)
                    return -1;
            } else if (thread->blocked_object->type != PROS_OBJECT_IPC ||
                       thread->blocked_syscall != 0u ||
                       (thread->state != PROS_THREAD_READY &&
                        thread->state != PROS_THREAD_RUNNING)) {
                /*
                 * A post-wake continuation is runnable (READY) or executing
                 * (RUNNING). NEW/BLOCKED/DEAD without a waiter edge cannot
                 * legitimately own this pin and must fail closed.
                 */
                return -1;
            }
        }
        if (thread->wait_channel && !thread->blocked_object)
            return -1;
        if (thread->blocked_syscall != 0u &&
            (!thread->wait_channel || !thread->blocked_object ||
             thread->blocked_syscall != PROSENJIT_SYS_IPC_RECEIVE))
            return -1;
    }
    return 0;
}

int thread_terminate_process(struct pros_process *process) {
    /*
     * Termination spans multiple IPC channels and scheduler structures. Keep
     * the single CPU from scheduling another thread between preflight and
     * waiter removal; IPC helpers preserve this caller's disabled-IRQ state.
     */
    uint64_t irq_flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(irq_flags) :: "memory");
    if (thread_process_termination_preflight(process) != 0) {
        if (irq_flags & (1ull << 9))
            __asm__ volatile ("sti" ::: "memory");
        return -1;
    }

    int terminated_current = thread_process_is_current(process);
    /*
     * Publish the bootstrap RSP0 before changing scheduler/thread ownership.
     * Failure leaves the process and all its threads untouched and retryable.
     */
    if (terminated_current && thread_activate_bootstrap_stack() != 0) {
        if (irq_flags & (1ull << 9))
            __asm__ volatile ("sti" ::: "memory");
        return -1;
    }

    /*
     * Preflight validated every waiter. With local interrupts disabled and
     * the scheduler single-CPU, each cancellation must succeed before queue
     * links or thread ownership are mutated.
     */
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process != process || thread->state == PROS_THREAD_DEAD ||
            !thread->wait_channel)
            continue;
        if (ipc_channel_cancel_waiter(
                (struct pros_ipc_channel *)thread->wait_channel, thread) !=
            PROSENJIT_IPC_OK) {
            if (terminated_current)
                thread_restore_kernel_stack(current_thread);
            if (irq_flags & (1ull << 9))
                __asm__ volatile ("sti" ::: "memory");
            return -1;
        }
    }

    /* Remove process-owned threads before clearing their run-queue links. */
    struct pros_thread *prev = 0;
    struct pros_thread *it = runq_head;
    while (it) {
        struct pros_thread *next = it->next;
        if (it->process == process) {
            if (prev) prev->next = next; else runq_head = next;
            if (next) next->prev = prev; else runq_tail = prev;
            it->next = 0;
            it->prev = 0;
        } else {
            prev = it;
        }
        it = next;
    }

    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process != process || thread->state == PROS_THREAD_DEAD)
            continue;
        if (thread->wait_channel)
            thread->wait_channel = 0;
        if (thread->blocked_object) {
            (void)object_release(thread->blocked_object);
            thread->blocked_object = 0;
        }
        thread->blocked_syscall = 0;
        thread->interrupt_frame = 0;
        thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
        thread->next = 0;
        thread->prev = 0;
        thread->state = PROS_THREAD_DEAD;
    }

    if (terminated_current)
        current_thread = 0;

    if (irq_flags & (1ull << 9))
        __asm__ volatile ("sti" ::: "memory");
    return 0;
}

int thread_reap_process(struct pros_process *process) {
    if (!thread_process_reapable(process)) return -1;
    uint64_t rsp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    uint64_t active_tss_stack = cpu_get_kernel_stack();

    /* Preflight every matching record before changing the registry. */
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process != process) continue;
        uint64_t stack_base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
        if (thread->state != PROS_THREAD_DEAD || thread->wait_channel ||
            thread_is_queued(thread))
            return -1;
        /*
         * The detach phase later drops this reference. A zero refcount is
         * corruption and must be rejected before any thread is unlinked;
         * otherwise the ignored release error would silently lose ownership.
         */
        if (thread->blocked_object &&
            __atomic_load_n(&thread->blocked_object->refcount,
                            __ATOMIC_ACQUIRE) == 0u)
            return -1;
        /*
         * Every registered process thread owns a guarded kernel stack.
         * A missing base is corruption, not an optional-stack case: accepting
         * it here would detach the thread while leaking its slot/pages.
         */
        if (!thread->kernel_stack_base ||
            stack_base > UINT64_MAX - thread->kernel_stack_size ||
            !thread_kernel_stack_valid(thread))
            return -1;
        uint64_t stack_top = stack_base + thread->kernel_stack_size;
        if (active_tss_stack == stack_top ||
            (rsp >= stack_base && rsp < stack_top))
            return -1;
    }

    /*
     * Detach all matching records into a private chain first. No resource
     * release or fallible validation is allowed while the live registry is
     * being edited.
     */
    struct pros_thread *detached = 0;
    struct pros_thread **detached_tail = &detached;
    struct pros_thread **link = &thread_registry;
    while (*link) {
        struct pros_thread *thread = *link;
        if (thread->process != process) {
            link = &thread->registry_next;
            continue;
        }
        *link = thread->registry_next;
        thread->registry_next = 0;
        *detached_tail = thread;
        detached_tail = &thread->registry_next;
        thread->process = 0;
        thread->interrupt_frame = 0;
        thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
        thread->wait_channel = 0;
        thread->blocked_syscall = 0;
    }

    /*
     * Every stack was validated in the preflight above. This commit phase has
     * no failure return: release stacks and blocked-object references only
     * after the entire process thread set is absent from the live registry.
     */
    while (detached) {
        struct pros_thread *thread = detached;
        detached = thread->registry_next;
        thread->registry_next = 0;
        if (thread->kernel_stack_base)
            thread_kernel_stack_release_validated(thread);
        if (thread->blocked_object) {
            (void)object_release(thread->blocked_object);
            thread->blocked_object = 0;
        }
    }
    return 0;
}
int thread_reap_kernel(struct pros_thread *thread) {
    if (!thread || thread->owner_kind != PROS_THREAD_OWNER_KERNEL ||
        thread->process || thread == current_thread ||
        thread->state != PROS_THREAD_DEAD || thread->wait_channel ||
        thread_is_queued(thread) || !thread_kernel_stack_valid(thread))
        return -1;

    uint64_t rsp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    uint64_t stack_base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
    if (stack_base > UINT64_MAX - thread->kernel_stack_size)
        return -1;
    uint64_t stack_top = stack_base + thread->kernel_stack_size;
    if (cpu_get_kernel_stack() == stack_top ||
        (rsp >= stack_base && rsp < stack_top))
        return -1;

    struct pros_thread **link = &thread_registry;
    while (*link && *link != thread) link = &(*link)->registry_next;
    if (!*link) return -1;
    if (thread_kernel_stack_release(thread) != 0) return -1;
    *link = thread->registry_next;
    thread->registry_next = 0;
    thread->interrupt_frame = 0;
    thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    thread->wait_channel = 0;
    if (thread->blocked_object) { (void)object_release(thread->blocked_object); thread->blocked_object = 0; }
    thread->blocked_syscall = 0;
    return 0;
}

int thread_set_state(struct pros_thread *thread, uint32_t state) {
    if (!thread || state > PROS_THREAD_DEAD) return -1;
    if (thread->state == PROS_THREAD_DEAD && state != PROS_THREAD_DEAD)
        return -1;
    /* A queued thread cannot become BLOCKED/DEAD behind the run queue's back.
     * Callers must use the scheduler/wait/termination paths to unlink it first. */
    if (state != thread->state && thread_is_queued(thread))
        return -1;
    thread->state = state;
    return 0;
}

uint32_t thread_state(const struct pros_thread *thread) {
    return thread ? thread->state : PROS_THREAD_DEAD;
}

int thread_enqueue(struct pros_thread *thread) {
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

struct pros_thread *thread_dequeue(void) {
    struct pros_thread *thread = runq_head;
    if (!thread) return 0;
    runq_head = thread->next;
    if (runq_head) runq_head->prev = 0;
    else runq_tail = 0;
    thread->next = 0;
    thread->prev = 0;
    return thread;
}

struct pros_thread *thread_current(void) {
    return current_thread;
}

int thread_schedule(void) {
    struct pros_thread *next;
    struct pros_thread *prev = current_thread;

    struct pros_thread *first_user_frame = 0;
    for (;;) {
        next = thread_dequeue();
        if (!next) return -1;
        /*
         * Cooperative context_switch returns through a kernel C bootstrap
         * frame. A first-run CPL3 IRET frame must be selected only by the
         * interrupt-frame scheduler; rotate it behind kernel candidates and
         * stop after one complete queue pass if only user frames remain.
         */
        if (next->interrupt_frame_kind == PROS_INTERRUPT_FRAME_USER &&
            thread_process_runnable(next)) {
            if (next == first_user_frame) {
                (void)thread_enqueue(next);
                return -1;
            }
            if (!first_user_frame)
                first_user_frame = next;
            if (thread_enqueue(next) != 0)
                return -1;
            continue;
        }
        if (!thread_process_runnable(next)) {
            /* A blocked kernel worker remains wakeable; invalid owners die. */
            next->state = thread_ineligible_state(next);
        }
        if (next->state != PROS_THREAD_DEAD &&
            next->state != PROS_THREAD_BLOCKED)
            break;
    }

    /*
     * Queue the previous runnable thread before changing address spaces.
     * This keeps the old current thread/address space authoritative if either
     * queueing or the subsequent CR3 switch fails.
     */
    if (prev && prev != next && prev->state == PROS_THREAD_RUNNING) {
        if (thread_enqueue(prev) != 0) {
            (void)thread_enqueue(next);
            return -1;
        }
    }

    if (thread_activate_kernel_stack(next) != 0) {
        /* A malformed/unowned stack must never become the CPU's RSP0. */
        if (prev && prev != next && prev->state == PROS_THREAD_READY &&
            thread_remove_queued(prev) == 0)
            prev->state = PROS_THREAD_RUNNING;
        (void)thread_enqueue(next);
        return -1;
    }

    process_set_current(next->process);
    if (process_current() != next->process) {
        /* The candidate address-space switch failed. Restore the old RSP0
         * before rolling the outgoing thread back to RUNNING. */
        thread_restore_kernel_stack(prev);
        if (prev && prev != next && prev->state == PROS_THREAD_READY &&
            thread_remove_queued(prev) == 0)
            prev->state = PROS_THREAD_RUNNING;
        (void)thread_enqueue(next);
        return -1;
    }

    current_thread = next;
    current_thread->state = PROS_THREAD_RUNNING;
    return 0;
}

/*
 * A CPL3 IRET frame is copied into storage owned by the thread object.
 * Its user RSP/SS tail is consumed by IRETQ, so it need not remain on the
 * transient syscall-entry stack. CPL0 frames stay on the kernel stack because
 * ring-0 IRET does not switch RSP.
 */
static struct pros_interrupt_frame *thread_capture_interrupt_frame(
    struct pros_thread *thread, struct pros_interrupt_frame *frame,
    enum pros_interrupt_frame_kind frame_kind) {
    if (!thread || !frame) return 0;
    if (frame_kind != PROS_INTERRUPT_FRAME_USER) return frame;

    uint64_t *destination = (uint64_t *)&thread->user_interrupt_frame_storage;
    const uint64_t *source = (const uint64_t *)frame;
    for (size_t i = 0; i < sizeof(thread->user_interrupt_frame_storage) / sizeof(uint64_t); ++i)
        destination[i] = source[i];
    return &thread->user_interrupt_frame_storage;
}

static int thread_interrupt_frame_valid(
    const struct pros_interrupt_frame *frame,
    enum pros_interrupt_frame_kind frame_kind) {
    if (!frame) return 0;
    if (frame_kind == PROS_INTERRUPT_FRAME_KERNEL)
        return frame->cs == 0x08u &&
               (frame->rflags & 0x2u) != 0u &&
               (frame->rflags & ((3ULL << 12) | (1ULL << 14) |
                                 (1ULL << 17))) == 0u;
    if (frame_kind == PROS_INTERRUPT_FRAME_USER)
        return frame->cs == 0x1Bu &&
               frame->user_ss == 0x23u &&
               frame->user_rsp != 0u &&
               frame->user_rsp < 0x0000800000000000ULL &&
               (frame->rflags & 0x2u) != 0u &&
               (frame->rflags & ((3ULL << 12) | (1ULL << 14) |
                                 (1ULL << 17))) == 0u;
    return 0;
}

/*
 * A saved frame must be backed by the thread that owns it. CPL3 frames live
 * in the thread's dedicated storage; CPL0 frames remain on its guarded
 * supervisor stack. Every 64-bit IRETQ frame is five qwords beyond the GPR
 * prefix, including same-CPL returns. The active entry frame is checked
 * separately before it is captured, because it is not yet a saved frame.
 */
static int thread_saved_interrupt_frame_valid(
    const struct pros_thread *thread) {
    if (!thread) return 0;
    if (!thread->interrupt_frame)
        return thread->interrupt_frame_kind == PROS_INTERRUPT_FRAME_NONE;

    if (thread->interrupt_frame_kind == PROS_INTERRUPT_FRAME_USER)
        return thread->owner_kind == PROS_THREAD_OWNER_PROCESS &&
               thread->process != 0 &&
               thread->interrupt_frame ==
                   &thread->user_interrupt_frame_storage &&
               thread_interrupt_frame_valid(
                   thread->interrupt_frame, PROS_INTERRUPT_FRAME_USER);

    if (thread->interrupt_frame_kind == PROS_INTERRUPT_FRAME_KERNEL) {
        if (!thread_kernel_stack_valid(thread))
            return 0;
        uint64_t base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
        uint64_t top = base + thread->kernel_stack_size;
        uint64_t address = (uint64_t)(uintptr_t)thread->interrupt_frame;
        const uint64_t frame_size = sizeof(struct pros_interrupt_frame);
        if ((address & 7u) != 0u || address < base || address > top ||
            frame_size > top - address ||
            thread->interrupt_frame->user_rsp < base ||
            thread->interrupt_frame->user_rsp > top ||
            thread->interrupt_frame->user_ss != 0x10u)
            return 0;
        return thread_interrupt_frame_valid(
            thread->interrupt_frame, PROS_INTERRUPT_FRAME_KERNEL);
    }
    return 0;
}

static int thread_active_interrupt_frame_valid(
    const struct pros_thread *thread,
    const struct pros_interrupt_frame *frame,
    enum pros_interrupt_frame_kind frame_kind) {
    if (!thread || !thread_kernel_stack_valid(thread))
        return 0;

    uint64_t base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
    uint64_t top = base + thread->kernel_stack_size;
    uint64_t address = (uint64_t)(uintptr_t)frame;
    uint64_t frame_size = sizeof(struct pros_interrupt_frame);
    if ((address & 7u) != 0u || address < base || address > top ||
        frame_size > top - address)
        return 0;
    if (frame_kind == PROS_INTERRUPT_FRAME_KERNEL &&
        (frame->user_rsp < base || frame->user_rsp > top ||
         frame->user_ss != 0x10u))
        return 0;
    return thread_interrupt_frame_valid(frame, frame_kind);
}

/*
 * Drop a blocked receiver's IPC ownership as one checked operation. If the
 * waiter edge is inconsistent or cancellation fails, preserve its metadata:
 * process teardown will then fail closed instead of freeing a live channel
 * reference or silently leaking the retained object pin.
 */
static int thread_cancel_wait_ownership(struct pros_thread *thread) {
    if (!thread)
        return -1;

    if (thread->wait_channel) {
        if (!thread->blocked_object ||
            (void *)thread->blocked_object != thread->wait_channel ||
            thread->blocked_object->type != PROS_OBJECT_IPC ||
            thread->blocked_syscall != PROSENJIT_SYS_IPC_RECEIVE)
            return -1;
        struct pros_ipc_channel *channel =
            (struct pros_ipc_channel *)thread->wait_channel;
        /*
         * Cancellation removes one edge. Prove there is exactly one first;
         * otherwise a duplicate waiter entry could survive after the object
         * pin is released, leaving a dangling thread pointer in the channel.
         */
        if (ipc_channel_has_waiter(channel, thread) != PROSENJIT_IPC_OK ||
            ipc_channel_cancel_waiter(channel, thread) != PROSENJIT_IPC_OK)
            return -1;
        thread->wait_channel = 0;
    } else if (thread->blocked_object) {
        /*
         * A successful wake removes the waiter edge and clears the syscall
         * retry marker, but deliberately keeps the channel pinned until the
         * resumed receive syscall reacquires its capability. Fatal-frame or
         * teardown cleanup may release this distinct continuation-pin state.
         */
        if (thread->blocked_object->type != PROS_OBJECT_IPC ||
            thread->blocked_syscall != 0u)
            return -1;
    } else if (thread->blocked_syscall != 0u) {
        /* A retry marker without either half of its wait ownership is corrupt. */
        return -1;
    }

    if (thread->blocked_object) {
        struct pros_object *pin = thread->blocked_object;
        thread->blocked_object = 0;
        if (object_release(pin) != 0) {
            thread->blocked_object = pin;
            return -1;
        }
    }
    thread->blocked_syscall = 0;
    return 0;
}

struct pros_interrupt_frame *thread_schedule_interrupt(
    struct pros_interrupt_frame *current_frame,
    enum pros_interrupt_frame_kind frame_kind) {
    struct pros_thread *prev = current_thread;
    if (!current_frame) return current_frame;

    /*
     * The selector privilege level must agree with the entry stub's tag, and
     * a live thread's transient entry frame must lie wholly on its own
     * supervisor stack before any fields are read or copied.
     */
    if (!thread_interrupt_frame_valid(current_frame, frame_kind) ||
        (prev && !thread_active_interrupt_frame_valid(
            prev, current_frame, frame_kind))) {
        /*
         * Never IRET through a frame whose kind/selectors disagree. Returning
         * it unchanged would turn a failed validation into an unsafe resume.
         * Detach the thread, cancel any IPC waiter, and park on the bootstrap
         * privilege stack until another eligible thread can be scheduled.
         */
        if (prev) {
            /*
             * Do not erase a waiter edge unless channel cancellation and its
             * retained-object release both succeed. A failed cleanup leaves
             * the DEAD thread visibly unreapable to process preflight.
             */
            (void)thread_cancel_wait_ownership(prev);
            prev->interrupt_frame = 0;
            prev->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
            prev->state = PROS_THREAD_DEAD;
        }
        current_thread = 0;
        (void)thread_activate_bootstrap_stack();
        for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
    }

    /*
     * current_thread is NULL only while the scheduler is parked in its
     * interruptible idle loop because no runnable thread existed. In that
     * case this frame belongs to the idle loop, not to a blocked thread.
     */
    if (prev) {
        prev->interrupt_frame = thread_capture_interrupt_frame(
            prev, current_frame, frame_kind);
        if (!prev->interrupt_frame) {
            (void)thread_cancel_wait_ownership(prev);
            prev->state = PROS_THREAD_DEAD;
            current_thread = 0;
            (void)thread_activate_bootstrap_stack();
            for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
        }
        prev->interrupt_frame_kind = (uint32_t)frame_kind;

        /*
         * A sender may have queued a message while this thread's old frame
         * was invalidated but before this syscall-entry frame was saved.
         * Such an early wake cannot safely rewind RIP and leaves the waiter
         * registered. Retry only after publishing the fresh USER frame.
         */
        if (prev->state == PROS_THREAD_BLOCKED &&
            prev->blocked_syscall != 0 &&
            prev->wait_channel != 0 &&
            frame_kind == PROS_INTERRUPT_FRAME_USER) {
            (void)ipc_channel_wake_one(
                (struct pros_ipc_channel *)prev->wait_channel);
        }
    }
    struct pros_thread *next;
    do {
        next = thread_dequeue();
        if (!next) {
            /*
             * There is not yet a dedicated idle thread. Returning the saved
             * interrupt frame is safe only while the interrupted thread is
             * still eligible to execute. A process may have been blocked or
             * quarantined while its thread was running; resuming that frame
             * would bypass the process policy. Park the CPU until an interrupt
             * makes a runnable thread available instead of returning to it.
             */
            if (thread_interrupt_should_park_without_successor(prev)) {
                if (prev->state == PROS_THREAD_RUNNING) {
                    prev->state = thread_ineligible_state(prev);
                }
                /*
                 * A BLOCKED thread must never fall through to IRET merely
                 * because its process remains runnable. Detach it before
                 * enabling interrupts so an idle IRQ cannot overwrite its
                 * saved syscall frame.
                 */
                current_thread = 0;
                (void)thread_activate_bootstrap_stack();
                for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
            }
            return current_frame;
        }
        if (!thread_process_runnable(next)) {
            /* Match the cooperative scheduler's owner-specific policy. */
            next->state = thread_ineligible_state(next);
        }
        if (next->state != PROS_THREAD_DEAD &&
            next->state != PROS_THREAD_BLOCKED &&
            ((next->interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE &&
              !thread_saved_interrupt_frame_valid(next)) ||
             (next->interrupt_frame_kind == PROS_INTERRUPT_FRAME_NONE &&
              next->interrupt_frame != 0))) {
            /*
             * NONE is valid only for a first-run thread with no saved frame;
             * every published frame must carry a recognized, owned ABI tag.
             * Never restore a stale/mistagged frame belonging to another ABI.
             */
            (void)thread_cancel_wait_ownership(next);
            next->interrupt_frame = 0;
            next->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
            next->state = PROS_THREAD_DEAD;
        }
    } while (next->state == PROS_THREAD_DEAD ||
             next->state == PROS_THREAD_BLOCKED);

    /*
     * Queue the interrupted thread before changing address spaces. If the
     * queue operation fails, the interrupted frame and current address space
     * remain authoritative. If the CR3 switch fails, the previous thread is
     * already safely queued and the candidate is requeued.
     */
    /*
     * BLOCKED predecessors are not queued. A predecessor that became READY
     * through the post-publication IPC wake retry is already on the run queue;
     * only the still-running interrupted predecessor needs enqueueing here.
     */
    if (prev && prev->state == PROS_THREAD_RUNNING) {
        if (!thread_process_runnable(prev)) {
            prev->state = thread_ineligible_state(prev);
        } else if (thread_enqueue(prev) != 0) {
            (void)thread_enqueue(next);
            return current_frame;
        }
    }

    if (thread_activate_kernel_stack(next) != 0) {
        /* Reject a candidate whose supervisor stack cannot safely own RSP0. */
        if (prev && prev->state == PROS_THREAD_READY &&
            thread_remove_queued(prev) == 0)
            prev->state = PROS_THREAD_RUNNING;
        (void)thread_enqueue(next);
        if (thread_interrupt_should_park_after_switch_failure(prev)) {
            prev->state = thread_ineligible_state(prev);
            current_thread = 0;
            (void)thread_activate_bootstrap_stack();
            for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
        }
        thread_restore_kernel_stack(prev);
        return current_frame;
    }

    process_set_current(next->process);
    if (process_current() != next->process) {
        /* If the interrupted thread was requeued, undo that transition before
         * returning its frame; otherwise it would be both executing and READY. */
        if (prev && prev->state == PROS_THREAD_READY &&
            thread_remove_queued(prev) == 0)
            prev->state = PROS_THREAD_RUNNING;
        (void)thread_enqueue(next);

        /* Never iret back into a process that became blocked/quarantined while
         * running, even if switching to its replacement failed. Keep the CPU
         * in an interruptible idle loop; a later IRQ can retry scheduling. */
        if (thread_interrupt_should_park_after_switch_failure(prev)) {
            prev->state = thread_ineligible_state(prev);
            current_thread = 0;
            (void)thread_activate_bootstrap_stack();
            for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
        }
        thread_restore_kernel_stack(prev);
        return current_frame;
    }

    current_thread = next;
    current_thread->state = PROS_THREAD_RUNNING;

    if (next->interrupt_frame)
        return next->interrupt_frame;

    /* First interrupt-driven run: synthesize a CPL0 iret frame. */
    /*
     * In 64-bit mode IRETQ always consumes five qwords: RIP, CS, RFLAGS,
     * RSP and SS, even for a same-CPL return. Reserve the complete frame.
     */
    const size_t kernel_frame_size = sizeof(struct pros_interrupt_frame);
    /*
     * context.rsp points at the cooperative callee-saved register image
     * (r15..rbx, return address), not at the top of an empty interrupt stack.
     * The complete synthetic IRETQ frame ends exactly at the owned stack top.
     */
    if (!thread_kernel_stack_valid(next) ||
        next->kernel_stack_size < kernel_frame_size ||
        ((uint64_t)(uintptr_t)next->kernel_stack_base +
         next->kernel_stack_size) & 0xFULL) {
        next->state = PROS_THREAD_DEAD;
        current_thread = 0;
        (void)thread_activate_bootstrap_stack();
        for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
    }
    uint64_t first_run_stack_top =
        (uint64_t)(uintptr_t)next->kernel_stack_base +
        next->kernel_stack_size;
    struct pros_interrupt_frame *frame =
        (struct pros_interrupt_frame *)(uintptr_t)(first_run_stack_top -
                                                   kernel_frame_size);
    frame->rax = frame->rbx = frame->rcx = frame->rdx = 0;
    frame->rsi = frame->rdi = frame->rbp = 0;
    frame->r8 = frame->r9 = frame->r10 = frame->r11 = 0;
    frame->r12 = (uint64_t)(uintptr_t)next;
    frame->r13 = frame->r14 = frame->r15 = 0;
    frame->rip = (uint64_t)(uintptr_t)thread_start_trampoline;
    frame->cs = 0x08;
    frame->rflags = 0x202;
    frame->user_rsp = first_run_stack_top;
    frame->user_ss = 0x10u;
    next->interrupt_frame = frame;
    next->interrupt_frame_kind = PROS_INTERRUPT_FRAME_KERNEL;
    return frame;
}


/*
 * Transfer the boot CPU from its running kernel worker to a queued initial
 * user thread immediately before the first IRETQ to CPL3. The outgoing
 * worker's cooperative context is retained on its owned stack and queued;
 * the incoming thread becomes current and owns TSS.RSP0 before interrupts
 * can be re-enabled by IRETQ. Success deliberately returns with IF cleared.
 */
int thread_prepare_user_handoff(struct pros_thread *next) {
    struct pros_thread *prev = current_thread;
    uint64_t irq_flags;
    if (!prev || !next || prev == next ||
        prev->state != PROS_THREAD_RUNNING ||
        !thread_process_runnable(prev) ||
        !thread_kernel_stack_valid(prev) ||
        next->state != PROS_THREAD_READY ||
        !thread_is_queued(next) ||
        next->interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
        !thread_saved_interrupt_frame_valid(next) ||
        !thread_process_runnable(next) ||
        !thread_kernel_stack_valid(next))
        return -1;

    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(irq_flags) :: "memory");
    /* Revalidate queue/state under the local scheduler exclusion window. */
    if (current_thread != prev || prev->state != PROS_THREAD_RUNNING ||
        next->state != PROS_THREAD_READY || !thread_is_queued(next) ||
        !thread_process_runnable(prev) || !thread_process_runnable(next) ||
        thread_remove_queued(next) != 0) {
        if (irq_flags & (1ull << 9))
            __asm__ volatile ("sti" ::: "memory");
        return -1;
    }

    if (thread_enqueue(prev) != 0) {
        (void)thread_enqueue(next);
        if (irq_flags & (1ull << 9))
            __asm__ volatile ("sti" ::: "memory");
        return -1;
    }

    if (thread_activate_kernel_stack(next) != 0) {
        (void)thread_remove_queued(prev);
        prev->state = PROS_THREAD_RUNNING;
        (void)thread_enqueue(next);
        if (irq_flags & (1ull << 9))
            __asm__ volatile ("sti" ::: "memory");
        return -1;
    }

    process_set_current(next->process);
    if (process_current() != next->process) {
        process_set_current(prev->process);
        thread_restore_kernel_stack(prev);
        (void)thread_remove_queued(prev);
        prev->state = PROS_THREAD_RUNNING;
        (void)thread_enqueue(next);
        if (irq_flags & (1ull << 9))
            __asm__ volatile ("sti" ::: "memory");
        return -1;
    }

    current_thread = next;
    next->state = PROS_THREAD_RUNNING;
    /* Keep IF clear until the caller executes the first CPL3 IRETQ. */
    return 0;
}

int thread_block(void *wait_channel) {
    if (!current_thread || !wait_channel ||
        current_thread->state != PROS_THREAD_RUNNING ||
        current_thread->wait_channel)
        return -1;

    /*
     * A wait is either an unowned kernel-worker wait, or the established IPC
     * receive continuation. Never overwrite a stale/partial ownership edge:
     * doing so could strand a waiter or its retained object reference.
     */
    if (current_thread->blocked_object) {
        if (current_thread->blocked_object->type != PROS_OBJECT_IPC ||
            current_thread->blocked_syscall != PROSENJIT_SYS_IPC_RECEIVE ||
            __atomic_load_n(&current_thread->blocked_object->refcount,
                            __ATOMIC_ACQUIRE) == 0u)
            return -1;
    } else if (current_thread->blocked_syscall != 0u) {
        return -1;
    }

    current_thread->wait_channel = wait_channel;
    current_thread->state = PROS_THREAD_BLOCKED;
    return 0;
}

int thread_resume_quarantined_process(struct pros_process *process) {
    uint64_t irq_flags;
    int rc = -1;
    if (!process) return -1;
    __asm__ volatile ("pushfq; popq %0; cli"
                      : "=r"(irq_flags) :: "memory");

    if (process->quarantined || process->reaping ||
        (process_state(process) != PROS_PROCESS_READY &&
         process_state(process) != PROS_PROCESS_RUNNING))
        goto out;

    /* Validate the entire resume set before changing any queue state. */
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process != process || !thread->quarantine_stopped)
            continue;
        if (thread->state != PROS_THREAD_BLOCKED || thread->wait_channel ||
            thread->blocked_object || thread->blocked_syscall != 0u ||
            thread_is_queued(thread) || thread->next || thread->prev)
            goto out;
    }

    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process != process || !thread->quarantine_stopped)
            continue;
        /* thread_enqueue() accepts only non-BLOCKED candidates. Publish
         * READY while interrupts remain disabled, then enqueue atomically
         * with respect to this single-CPU scheduler. */
        thread->state = PROS_THREAD_READY;
        if (thread_enqueue(thread) != 0) {
            thread->state = PROS_THREAD_BLOCKED;
            /* Roll back every queue insertion from this attempt. */
            for (struct pros_thread *undo = thread_registry; undo;
                 undo = undo->registry_next) {
                if (undo->process != process || !undo->quarantine_stopped)
                    continue;
                if (undo->state == PROS_THREAD_READY &&
                    thread_is_queued(undo)) {
                    if (thread_remove_queued(undo) != 0)
                        goto out;
                    undo->state = PROS_THREAD_BLOCKED;
                }
            }
            goto out;
        }
    }

    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next)
        if (thread->process == process)
            thread->quarantine_stopped = 0u;
    rc = 0;
out:
    if (irq_flags & (1ull << 9))
        __asm__ volatile ("sti" ::: "memory");
    return rc;
}

int thread_wake(struct pros_thread *thread) {
    if (!thread || thread->state != PROS_THREAD_BLOCKED ||
        !thread->wait_channel || !thread_process_runnable(thread))
        return -1;

    if (thread->blocked_syscall != 0 &&
        (thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
         !thread_saved_interrupt_frame_valid(thread) ||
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
    if (thread_enqueue(thread) != 0) {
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

static int thread_user_launch_frame_selftest(struct pros_process *process) {
    static struct pros_thread probe;
    const uint64_t code_va = 0x0000700000000000ULL;
    const uint64_t stack_va = code_va + PROSENJIT_PAGE_SIZE;
    const uint64_t entry_va = code_va + 0x100u;
    uint64_t code_page = 0u, stack_page = 0u;
    uint64_t old_entry, old_stack, probe_physical = 0u, probe_flags = 0u;
    uint8_t old_authorized;
    int code_mapped = 0, stack_mapped = 0, registered = 0;
    int queued = 0, result = -1;

    if (!process || probe.registry_next || probe.kernel_stack_base)
        return -1;
    old_entry = process->user_entry;
    old_stack = process->user_stack_top;
    old_authorized = process->exec_authorized;
    if (address_space_translate_user(&process->address_space, code_va,
                                     &probe_physical, &probe_flags) == 0 ||
        address_space_translate_user(&process->address_space, stack_va,
                                     &probe_physical, &probe_flags) == 0)
        return -2;

    code_page = physical_page_alloc_user();
    stack_page = physical_page_alloc_user();
    if (!code_page || !stack_page)
        goto cleanup;
    if (address_space_map_user_page_owned(&process->address_space, code_va,
            code_page, 0u) != 0)
        goto cleanup;
    code_mapped = 1;
    if (address_space_map_user_page_owned(&process->address_space, stack_va,
            stack_page, PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0)
        goto cleanup;
    stack_mapped = 1;

    process->user_entry = entry_va;
    process->user_stack_top = stack_va + PROSENJIT_PAGE_SIZE;

    /* A structurally valid image is still not launchable without admission. */
    process->exec_authorized = 0u;
    if (thread_init_user(&probe, process, UINT64_MAX - 4u) == 0 ||
        probe.kernel_stack_base)
        goto cleanup;

    /* A writable/executable mapping must not be accepted as a user stack. */
    process->exec_authorized = 1u;
    process->user_stack_top = stack_va;
    if (thread_init_user(&probe, process, UINT64_MAX - 4u) == 0 ||
        probe.kernel_stack_base)
        goto cleanup;

    process->user_stack_top = stack_va + PROSENJIT_PAGE_SIZE;
    if (thread_init_user(&probe, process, UINT64_MAX - 4u) != 0)
        goto cleanup;
    registered = 1;

    if (process->exec_authorized != 0u ||
        probe.interrupt_frame != &probe.user_interrupt_frame_storage ||
        probe.interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
        probe.interrupt_frame->rip != entry_va ||
        probe.interrupt_frame->cs != 0x1Bu ||
        probe.interrupt_frame->rflags != 0x202u ||
        probe.interrupt_frame->user_rsp != stack_va + PROSENJIT_PAGE_SIZE ||
        probe.interrupt_frame->user_ss != 0x23u ||
        !thread_kernel_stack_valid(&probe))
        goto cleanup;

    /*
     * When the scheduler is idle, prove the cooperative path refuses to
     * execute this user RIP and leaves the frame queued for IRET scheduling.
     * If another scheduler context already exists, retain the frame checks
     * without perturbing that live run queue.
     */
    if (!current_thread && !runq_head) {
        if (thread_enqueue(&probe) != 0)
            goto cleanup;
        queued = 1;
        if (thread_schedule() == 0 || current_thread != 0 ||
            !thread_is_queued(&probe))
            goto cleanup;
        if (thread_remove_queued(&probe) != 0)
            goto cleanup;
        queued = 0;
    }
    result = 0;

cleanup:
    if (queued)
        (void)thread_remove_queued(&probe);
    if (registered) {
        struct pros_thread **link = &thread_registry;
        while (*link && *link != &probe)
            link = &(*link)->registry_next;
        if (*link == &probe) {
            *link = probe.registry_next;
            probe.registry_next = 0;
            probe.process = 0;
            probe.state = PROS_THREAD_DEAD;
            if (thread_kernel_stack_release(&probe) != 0)
                result = -3;
        } else {
            result = -4;
        }
    }
    process->user_entry = old_entry;
    process->user_stack_top = old_stack;
    process->exec_authorized = old_authorized;
    if (stack_mapped) {
        uint64_t physical = 0u;
        if (address_space_unmap_user_page(&process->address_space, stack_va,
                                          &physical) != 0 ||
            physical != stack_page)
            result = -5;
        else
            physical_page_free(physical);
    } else if (stack_page) {
        physical_page_free(stack_page);
    }
    if (code_mapped) {
        uint64_t physical = 0u;
        if (address_space_unmap_user_page(&process->address_space, code_va,
                                          &physical) != 0 ||
            physical != code_page)
            result = -6;
        else
            physical_page_free(physical);
    } else if (code_page) {
        physical_page_free(code_page);
    }
    return result;
}

static void thread_kernel_selftest_entry(void) { }

int thread_kernel_selftest(void) {
    static struct pros_thread probe;

    /*
     * No-successor policy: a NULL current thread is the bootstrap idle
     * interrupt frame and may return unchanged; a present but non-runnable
     * predecessor must instead park on the bootstrap stack. Keep the NULL
     * case explicit so future helper changes cannot accidentally classify
     * the idle frame as a blocked process thread.
     */
    if (thread_interrupt_should_park_without_successor(0) ||
        thread_interrupt_should_park_after_switch_failure(0) ||
        thread_can_resume_interrupted(0))
        return -1;
    if (probe.registry_next || probe.kernel_stack_base) return -1;
    if (thread_init_kernel(&probe, UINT64_MAX,
                           (uint64_t)(uintptr_t)thread_kernel_selftest_entry) != 0)
        return -2;
    if (probe.process || probe.owner_kind != PROS_THREAD_OWNER_KERNEL ||
        probe.state != PROS_THREAD_NEW ||
        !thread_kernel_stack_valid(&probe))
        return -3;

    /*
     * A plausible high-half base/size is insufficient for a privilege-entry
     * stack: every owned frame and both guard pages must still validate.
     * Rejection must leave the currently published TSS RSP0 unchanged.
     */
    uint64_t original_rsp0 = cpu_get_kernel_stack();
    uint64_t original_stack_page = probe.kernel_stack_pages[0];
    probe.kernel_stack_pages[0] = 0u;
    int rejected_corrupt_stack = thread_activate_kernel_stack(&probe) != 0;
    probe.kernel_stack_pages[0] = original_stack_page;
    if (!rejected_corrupt_stack ||
        cpu_get_kernel_stack() != original_rsp0 ||
        !thread_kernel_stack_valid(&probe))
        return -3;

    /* Reject owner/process mismatches before they can enter the run queue. */
    struct pros_process *saved_process = process_current();
    if (!saved_process) return -4;

    /*
     * A process quarantine must stop a currently-running user thread even
     * when the run queue has no successor. The scheduler records this stop
     * separately so an explicit quarantine clear can restore the thread.
     */
    uint32_t saved_quarantine = saved_process->quarantined;
    saved_process->quarantined = 1u;
    probe.owner_kind = PROS_THREAD_OWNER_PROCESS;
    probe.process = saved_process;
    probe.state = PROS_THREAD_RUNNING;
    probe.wait_channel = 0;
    probe.blocked_object = 0;
    probe.blocked_syscall = 0u;
    probe.quarantine_stopped = 0u;
    int quarantine_parks =
        thread_interrupt_should_park_without_successor(&probe);
    uint32_t quarantine_state = thread_ineligible_state(&probe);
    int quarantine_recorded = probe.quarantine_stopped == 1u;
    saved_process->quarantined = saved_quarantine;
    probe.owner_kind = PROS_THREAD_OWNER_KERNEL;
    probe.process = 0;
    probe.state = PROS_THREAD_NEW;
    probe.quarantine_stopped = 0u;
    if (!quarantine_parks || quarantine_state != PROS_THREAD_BLOCKED ||
        !quarantine_recorded)
        return -4;

    if (thread_user_launch_frame_selftest(saved_process) != 0) return -50;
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
        thread_state(&probe) != PROS_THREAD_READY)
        return -4;

    /* A thread parked solely by quarantine must be restored on clear. */
    probe.owner_kind = PROS_THREAD_OWNER_PROCESS;
    probe.process = saved_process;
    probe.state = PROS_THREAD_BLOCKED;
    probe.quarantine_stopped = 1u;
    probe.wait_channel = 0;
    probe.blocked_object = 0;
    probe.blocked_syscall = 0u;
    if (thread_resume_quarantined_process(saved_process) != 0 ||
        probe.state != PROS_THREAD_READY || probe.quarantine_stopped ||
        !thread_is_queued(&probe) ||
        thread_remove_queued(&probe) != 0)
        return -4;
    probe.owner_kind = PROS_THREAD_OWNER_KERNEL;
    probe.process = 0;
    probe.state = PROS_THREAD_READY;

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

    /*
     * Kernel-worker waits must publish one stable channel, reject a second
     * block without overwriting it, and refuse to wake an unregistered waiter.
     */
    struct pros_thread *saved_current_thread = current_thread;
    probe.state = PROS_THREAD_BLOCKED;
    probe.wait_channel = 0;
    if (thread_wake(&probe) == 0)
        return -5;
    probe.state = PROS_THREAD_RUNNING;
    current_thread = &probe;
    if (thread_block(&probe) != 0 ||
        probe.state != PROS_THREAD_BLOCKED ||
        probe.wait_channel != &probe ||
        thread_block(&saved_current_thread) == 0 ||
        probe.state != PROS_THREAD_BLOCKED ||
        probe.wait_channel != &probe ||
        thread_wake(&probe) != 0 ||
        probe.state != PROS_THREAD_READY ||
        probe.wait_channel != 0 ||
        !thread_is_queued(&probe) ||
        thread_remove_queued(&probe) != 0) {
        current_thread = saved_current_thread;
        return -5;
    }
    current_thread = saved_current_thread;

    /*
     * A blocked user syscall must be repaired before queue publication, and
     * an enqueue rejection must restore the original continuation exactly.
     */
    static struct pros_interrupt_frame wake_frame;
    probe.owner_kind = PROS_THREAD_OWNER_PROCESS;
    probe.process = saved_process;
    probe.state = PROS_THREAD_BLOCKED;
    probe.interrupt_frame = 0;
    probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    probe.wait_channel = &probe;
    probe.blocked_syscall = 0x55u;
    /*
     * Deterministic early-sender window: the waiter is registered but its
     * fresh syscall frame has not yet been copied from the shared IST stack.
     * Wake must fail without consuming the waiter or mutating continuation
     * metadata; the interrupt scheduler retries after frame publication.
     */
    if (thread_wake(&probe) == 0 ||
        probe.state != PROS_THREAD_BLOCKED ||
        probe.blocked_syscall != 0x55u ||
        probe.wait_channel != &probe ||
        probe.interrupt_frame != 0)
        return -6;
    wake_frame = (struct pros_interrupt_frame){0};
    wake_frame.rip = 0x1002u;
    wake_frame.cs = 0x1Bu;
    wake_frame.rflags = 0x202u;
    wake_frame.user_rsp = 0x70000000u;
    wake_frame.user_ss = 0x23u;
    wake_frame.rax = 0xDEADBEEFu;

    /* Reject a plausible but non-owned frame (for example a shared IST slot). */
    probe.interrupt_frame = &wake_frame;
    probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    if (thread_wake(&probe) == 0 ||
        probe.state != PROS_THREAD_BLOCKED ||
        probe.blocked_syscall != 0x55u ||
        wake_frame.rax != 0xDEADBEEFu ||
        wake_frame.rip != 0x1002u ||
        probe.wait_channel != &probe)
        return -6;

    /* Only the thread-owned stable CPL3 frame may be repaired and published. */
    probe.user_interrupt_frame_storage = wake_frame;
    probe.interrupt_frame = &probe.user_interrupt_frame_storage;
    probe.next = &probe; /* Force thread_enqueue() to reject this attempt. */
    if (thread_wake(&probe) == 0 ||
        probe.state != PROS_THREAD_BLOCKED ||
        probe.blocked_syscall != 0x55u ||
        probe.user_interrupt_frame_storage.rax != 0xDEADBEEFu ||
        probe.user_interrupt_frame_storage.rip != 0x1002u ||
        probe.wait_channel != &probe)
        return -6;
    probe.next = 0;
    if (thread_wake(&probe) != 0 ||
        probe.state != PROS_THREAD_READY ||
        probe.blocked_syscall != 0 ||
        probe.user_interrupt_frame_storage.rax != 0x55u ||
        probe.user_interrupt_frame_storage.rip != 0x1000u ||
        probe.wait_channel != 0 ||
        !thread_is_queued(&probe) ||
        thread_remove_queued(&probe) != 0)
        return -6;
    probe.owner_kind = PROS_THREAD_OWNER_KERNEL;
    probe.process = 0;
    probe.state = PROS_THREAD_BLOCKED;
    probe.interrupt_frame = 0;
    probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    probe.wait_channel = 0;
    probe.blocked_syscall = 0;

    /*
     * A dead process thread must never retain either half of an IPC wait
     * ownership edge. Exercise both corrupt metadata shapes without
     * dereferencing the synthetic blocked-object pointer.
     */
    static struct pros_thread stale_dead_probe;
    if (thread_process_termination_preflight(saved_process) != 0)
        return -8;
    stale_dead_probe = (struct pros_thread){0};
    stale_dead_probe.process = saved_process;
    stale_dead_probe.state = PROS_THREAD_DEAD;
    stale_dead_probe.wait_channel = &stale_dead_probe;
    stale_dead_probe.registry_next = thread_registry;
    thread_registry = &stale_dead_probe;
    int rejected_dead_waiter =
        thread_process_termination_preflight(saved_process) != 0;
    stale_dead_probe.wait_channel = 0;
    stale_dead_probe.blocked_object =
        (struct pros_object *)(uintptr_t)&stale_dead_probe;
    int rejected_dead_pin =
        thread_process_termination_preflight(saved_process) != 0;
    thread_registry = stale_dead_probe.registry_next;
    stale_dead_probe.registry_next = 0;
    if (!rejected_dead_waiter || !rejected_dead_pin)
        return -8;

    /*
     * Kernel workers must execute with the kernel page tables, not retain the
     * outgoing user process context. Restore the original process afterwards.
     */
    process_set_current(0);
    if (process_current() != 0) return -6;
    process_set_current(saved_process);
    if (process_current() != saved_process) return -6;

    probe.state = PROS_THREAD_DEAD;
    if (cpu_get_kernel_stack() ==
        (uint64_t)(uintptr_t)probe.kernel_stack_base + probe.kernel_stack_size)
        return -7;
    if (thread_reap_kernel(&probe) != 0 ||
        probe.registry_next || probe.kernel_stack_base ||
        probe.kernel_stack_size)
        return -8;

    /*
     * An IPC pin without the matching waiter edge is corruption. Fatal-frame
     * cleanup must refuse to erase/release that mismatched ownership pair.
     */
    static struct pros_thread ownership_probe;
    static struct pros_object ownership_pin;
    ownership_probe = (struct pros_thread){0};
    object_init(&ownership_pin, PROS_OBJECT_IPC);
    ownership_probe.wait_channel = &ownership_probe;
    ownership_probe.blocked_object = &ownership_pin;
    ownership_probe.blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;
    if (thread_cancel_wait_ownership(&ownership_probe) == 0 ||
        ownership_probe.wait_channel != &ownership_probe ||
        ownership_probe.blocked_object != &ownership_pin ||
        ownership_probe.blocked_syscall != PROSENJIT_SYS_IPC_RECEIVE ||
        object_release(&ownership_pin) != 0)
        return -8;
    ownership_probe.wait_channel = 0;
    ownership_probe.blocked_object = 0;
    ownership_probe.blocked_syscall = 0;

    /*
     * Exercise both cancellation outcomes against a real initialized IPC
     * channel. A missing waiter registration must preserve the pin and
     * syscall metadata; once the exact waiter edge exists, cleanup must
     * remove it and release precisely the retained channel reference.
     */
    static struct pros_ipc_channel ownership_channel;
    static struct pros_thread registered_waiter_probe;
    if (ipc_channel_init(&ownership_channel) != PROSENJIT_IPC_OK ||
        object_retain(&ownership_channel.object) != 0)
        return -8;
    registered_waiter_probe = (struct pros_thread){0};
    registered_waiter_probe.wait_channel = &ownership_channel;
    registered_waiter_probe.blocked_object = &ownership_channel.object;
    registered_waiter_probe.blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;
    if (thread_cancel_wait_ownership(&registered_waiter_probe) == 0 ||
        registered_waiter_probe.wait_channel != &ownership_channel ||
        registered_waiter_probe.blocked_object != &ownership_channel.object ||
        registered_waiter_probe.blocked_syscall != PROSENJIT_SYS_IPC_RECEIVE ||
        __atomic_load_n(&ownership_channel.object.refcount, __ATOMIC_ACQUIRE) != 2u)
        return -8;
    ownership_channel.waiters[0] = &registered_waiter_probe;
    ownership_channel.waiter_count = 1u;
    registered_waiter_probe.blocked_syscall = PROSENJIT_SYS_IPC_SEND;
    if (thread_cancel_wait_ownership(&registered_waiter_probe) == 0 ||
        ownership_channel.waiter_count != 1u ||
        ownership_channel.waiters[0] != &registered_waiter_probe ||
        registered_waiter_probe.wait_channel != &ownership_channel ||
        registered_waiter_probe.blocked_object != &ownership_channel.object ||
        registered_waiter_probe.blocked_syscall != PROSENJIT_SYS_IPC_SEND ||
        __atomic_load_n(&ownership_channel.object.refcount, __ATOMIC_ACQUIRE) != 2u)
        return -8;
    registered_waiter_probe.blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;
    ownership_channel.waiters[1] = &registered_waiter_probe;
    ownership_channel.waiter_count = 2u;
    if (thread_cancel_wait_ownership(&registered_waiter_probe) == 0 ||
        ownership_channel.waiter_count != 2u ||
        ownership_channel.waiters[0] != &registered_waiter_probe ||
        ownership_channel.waiters[1] != &registered_waiter_probe ||
        registered_waiter_probe.wait_channel != &ownership_channel ||
        registered_waiter_probe.blocked_object != &ownership_channel.object ||
        registered_waiter_probe.blocked_syscall != PROSENJIT_SYS_IPC_RECEIVE ||
        __atomic_load_n(&ownership_channel.object.refcount, __ATOMIC_ACQUIRE) != 2u)
        return -8;
    ownership_channel.waiter_count = 1u;
    ownership_channel.waiters[1] = 0;
    if (thread_cancel_wait_ownership(&registered_waiter_probe) != 0 ||
        ownership_channel.waiter_count != 0u ||
        ownership_channel.waiters[0] != 0 ||
        registered_waiter_probe.wait_channel != 0 ||
        registered_waiter_probe.blocked_object != 0 ||
        registered_waiter_probe.blocked_syscall != 0 ||
        __atomic_load_n(&ownership_channel.object.refcount, __ATOMIC_ACQUIRE) != 1u)
        return -8;

    /*
     * A woken receiver no longer has a waiter edge, but it still owns the
     * channel pin until the receive syscall retries. Verify fatal cleanup can
     * release this continuation pin without requiring a waiter registration.
     */
    static struct pros_thread resumed_pin_probe;
    resumed_pin_probe = (struct pros_thread){0};
    if (object_retain(&ownership_channel.object) != 0)
        return -8;
    resumed_pin_probe.blocked_object = &ownership_channel.object;
    if (thread_cancel_wait_ownership(&resumed_pin_probe) != 0 ||
        resumed_pin_probe.blocked_object != 0 ||
        resumed_pin_probe.wait_channel != 0 ||
        resumed_pin_probe.blocked_syscall != 0 ||
        __atomic_load_n(&ownership_channel.object.refcount,
                        __ATOMIC_ACQUIRE) != 1u)
        return -8;

    /*
     * Process termination must accept a live post-wake continuation pin so
     * it can release it, but a DEAD thread may never reach reap with that pin.
     */
    static struct pros_thread resumed_process_probe;
    resumed_process_probe = (struct pros_thread){0};
    if (object_retain(&ownership_channel.object) != 0)
        return -8;
    resumed_process_probe.process = saved_process;
    resumed_process_probe.state = PROS_THREAD_READY;
    resumed_process_probe.blocked_object = &ownership_channel.object;
    resumed_process_probe.registry_next = thread_registry;
    thread_registry = &resumed_process_probe;
    int accepted_resumed_pin =
        thread_process_termination_preflight(saved_process) == 0;
    resumed_process_probe.state = PROS_THREAD_NEW;
    int rejected_new_resumed_pin =
        thread_process_termination_preflight(saved_process) != 0;
    resumed_process_probe.state = PROS_THREAD_BLOCKED;
    int rejected_blocked_resumed_pin =
        thread_process_termination_preflight(saved_process) != 0;
    resumed_process_probe.state = PROS_THREAD_DEAD;
    int rejected_dead_resumed_pin =
        thread_process_termination_preflight(saved_process) != 0;
    int released_dead_resumed_pin =
        thread_cancel_wait_ownership(&resumed_process_probe) == 0 &&
        resumed_process_probe.blocked_object == 0 &&
        __atomic_load_n(&ownership_channel.object.refcount,
                        __ATOMIC_ACQUIRE) == 1u;
    int accepted_clean_dead_thread =
        thread_process_termination_preflight(saved_process) == 0;
    thread_registry = resumed_process_probe.registry_next;
    resumed_process_probe.registry_next = 0;
    if (!accepted_resumed_pin || !rejected_new_resumed_pin ||
        !rejected_blocked_resumed_pin || !rejected_dead_resumed_pin ||
        !released_dead_resumed_pin || !accepted_clean_dead_thread)
        return -8;

    /*
     * Exercise the current-process teardown path with a synthetic owned
     * thread. Publish its stack as RSP0, terminate it, and verify that the
     * bootstrap stack is restored before the thread stack can be reaped.
     */
    static struct pros_thread process_probe;
    if (thread_init_kernel(&process_probe, UINT64_MAX - 2u,
                           (uint64_t)(uintptr_t)thread_kernel_selftest_entry) != 0)
        return -9;
    process_probe.owner_kind = PROS_THREAD_OWNER_PROCESS;
    process_probe.process = saved_process;
    process_probe.state = PROS_THREAD_RUNNING;
    if (thread_activate_kernel_stack(&process_probe) != 0)
        return -9;
    current_thread = &process_probe;
    if (thread_terminate_process(saved_process) != 0 ||
        current_thread != 0 || process_probe.state != PROS_THREAD_DEAD ||
        cpu_get_kernel_stack() != (uint64_t)(uintptr_t)stack_top)
        return -9;
    if (thread_reap_process(saved_process) != 0 ||
        process_probe.registry_next || process_probe.kernel_stack_base ||
        process_probe.kernel_stack_size)
        return -10;
    return 0;
}

uint64_t thread_runnable_count(void) {
    uint64_t count = 0;
    for (struct pros_thread *thread = thread_registry; thread; thread = thread->registry_next)
        if (thread_process_runnable(thread) &&
            (thread->state == PROS_THREAD_READY || thread->state == PROS_THREAD_RUNNING))
            ++count;
    return count;
}

uint64_t thread_blocked_count(void) {
    uint64_t count = 0;
    for (struct pros_thread *thread = thread_registry; thread; thread = thread->registry_next)
        if (thread->state == PROS_THREAD_BLOCKED)
            ++count;
    return count;
}

uint64_t thread_dead_count(void) {
    uint64_t count = 0;
    for (struct pros_thread *thread = thread_registry; thread; thread = thread->registry_next)
        if (thread->state == PROS_THREAD_DEAD)
            ++count;
    return count;
}

int thread_has_runnable(void) {
    for (struct pros_thread *thread = runq_head; thread; thread = thread->next)
        if (thread_process_runnable(thread))
            return 1;
    return 0;
}

int thread_schedule_preempt(void) {
    struct pros_thread *prev = current_thread;
    if (thread_schedule() != 0) return -1;
    if (prev && prev != current_thread)
        thread_context_switch(prev, current_thread);
    return 0;
}
