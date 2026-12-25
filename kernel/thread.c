#include <stddef.h>
#include "thread.h"
#include "syscall.h"
#include "ipc.h"
#include "event.h"
#include "heap.h"
#include "memory.h"
#include "paging.h"
#include "timer.h"
#include "../../include/abi/syscall.h"

static uint64_t thread_irq_save(void) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static void thread_irq_restore(uint64_t flags) {
    __asm__ volatile ("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
}

static void thread_wait_registration_reset(struct pros_thread *thread)
{
    if (!thread) return;
    for (uint32_t i = 0u; i < PROS_THREAD_WAIT_OBJECTS_MAX; ++i) {
        thread->wait_registration.entries[i].object = 0;
        thread->wait_registration.entries[i].kind = PROS_THREAD_WAIT_NONE;
        thread->wait_registration.entries[i].owns_reference = 0u;
        thread->wait_registration.entries[i].reserved[0] = 0u;
        thread->wait_registration.entries[i].reserved[1] = 0u;
        thread->wait_registration.entries[i].reserved[2] = 0u;
    }
    thread->wait_registration.entry_count = 0u;
    thread->wait_registration.mode = PROS_WAIT_MODE_ANY;
    thread->wait_registration.winner_index = UINT32_MAX;
    thread->wait_registration.completed = 0u;
    thread->wait_registration.result = 0u;
}

static int thread_usercopy_pin_empty(
    const struct pros_usercopy_pin *pin)
{
    return pin && pin->owner == 0 && pin->next == 0 &&
           pin->virtual_address == 0u && pin->size == 0u &&
           pin->active == 0u && pin->reserved == 0u;
}

static int thread_ipc_receive_empty(const struct pros_thread *thread)
{
    return thread && !thread->ipc_receive_channel &&
           thread->ipc_receive_token == 0u &&
           thread_usercopy_pin_empty(&thread->ipc_receive_buffer_pin) &&
           thread_usercopy_pin_empty(&thread->ipc_receive_length_pin);
}

static int thread_wait_registration_empty(
    const struct pros_wait_registration *registration)
{
    if (!registration || registration->entry_count != 0u ||
        registration->mode != PROS_WAIT_MODE_ANY ||
        registration->winner_index != UINT32_MAX ||
        registration->completed != 0u || registration->result != 0u)
        return 0;
    for (uint32_t i = 0u; i < PROS_THREAD_WAIT_OBJECTS_MAX; ++i) {
        const struct pros_wait_registration_entry *entry =
            &registration->entries[i];
        if (entry->object || entry->kind != PROS_THREAD_WAIT_NONE ||
            entry->owns_reference || entry->reserved[0] ||
            entry->reserved[1] || entry->reserved[2])
            return 0;
    }
    return 1;
}

static int thread_wait_registration_single_valid(
    const struct pros_wait_registration *registration,
    const void *object, uint32_t kind)
{
    if (!registration || !object || registration->entry_count != 1u ||
        registration->mode != PROS_WAIT_MODE_ANY ||
        registration->winner_index != UINT32_MAX ||
        registration->completed != 0u || registration->result != 0u)
        return 0;
    const struct pros_wait_registration_entry *entry =
        &registration->entries[0];
    if (entry->object != object || entry->kind != kind ||
        entry->owns_reference != 1u || entry->reserved[0] ||
        entry->reserved[1] || entry->reserved[2])
        return 0;
    for (uint32_t i = 1u; i < PROS_THREAD_WAIT_OBJECTS_MAX; ++i) {
        const struct pros_wait_registration_entry *unused =
            &registration->entries[i];
        if (unused->object || unused->kind != PROS_THREAD_WAIT_NONE ||
            unused->owns_reference || unused->reserved[0] ||
            unused->reserved[1] || unused->reserved[2])
            return 0;
    }
    return 1;
}

static int thread_wait_registration_multi_valid(
    const struct pros_wait_registration *registration)
{
    if (!registration || registration->entry_count < 2u ||
        registration->entry_count > PROS_THREAD_WAIT_OBJECTS_MAX ||
        (registration->mode != PROS_WAIT_MODE_ANY &&
         registration->mode != PROS_WAIT_MODE_ALL) ||
        registration->winner_index != UINT32_MAX ||
        registration->completed != 0u || registration->result != 0u)
        return 0;

    for (uint32_t i = 0u; i < registration->entry_count; ++i) {
        const struct pros_wait_registration_entry *entry =
            &registration->entries[i];
        if (!entry->object ||
            (entry->kind != PROS_THREAD_WAIT_IPC &&
             entry->kind != PROS_THREAD_WAIT_EVENT) ||
            entry->owns_reference != 1u || entry->reserved[0] ||
            entry->reserved[1] || entry->reserved[2])
            return 0;
        for (uint32_t j = i + 1u; j < registration->entry_count; ++j) {
            const struct pros_wait_registration_entry *other =
                &registration->entries[j];
            if (entry->object == other->object)
                return 0;
        }
    }

    for (uint32_t i = registration->entry_count;
         i < PROS_THREAD_WAIT_OBJECTS_MAX; ++i) {
        const struct pros_wait_registration_entry *unused =
            &registration->entries[i];
        if (unused->object || unused->kind != PROS_THREAD_WAIT_NONE ||
            unused->owns_reference || unused->reserved[0] ||
            unused->reserved[1] || unused->reserved[2])
            return 0;
    }
    return 1;
}

int thread_wait_registration_matches(const struct pros_thread *thread,
                                      const void *object, uint32_t kind)
{
    return thread && thread->wait_channel == object &&
           thread->wait_kind == kind &&
           thread_wait_registration_single_valid(
               &thread->wait_registration, object, kind);
}

static struct pros_thread *runq_head;
static struct pros_thread *runq_tail;
static struct pros_thread *current_thread;
static struct pros_thread *thread_registry;
static volatile uint64_t wait_timeout_completed;
static volatile uint64_t wait_timeout_retries;
static volatile uint64_t wait_timeout_invalid;

static int thread_interrupt_frame_valid(
    const struct pros_interrupt_frame *frame,
    enum pros_interrupt_frame_kind frame_kind);

extern int cpu_set_kernel_stack(uint64_t stack_top);
extern uint64_t cpu_get_kernel_stack(void);
extern char stack_top[];
extern char __kernel_text_start[];
extern char __kernel_text_end[];

#define PROS_THREAD_STACK_ARENA_BASE 0xFFFF800800000000ULL
#define PROS_THREAD_STACK_SLOT_PAGES 6ULL
#define PROS_THREAD_STACK_SLOT_COUNT 64u
#define PROS_THREAD_STACK_PAGE_COUNT 4u

/* Single-CPU allocator until scheduler/run-queue locking is implemented. */
static uint64_t thread_stack_slots[(PROS_THREAD_STACK_SLOT_COUNT + 63u) / 64u];
static uint8_t thread_test_fail_stack_allocation;
static uint8_t thread_test_fail_enqueue;

uint32_t thread_test_stack_slots_in_use(void) {
    uint32_t count = 0u;
    for (uint32_t i = 0u; i < PROS_THREAD_STACK_SLOT_COUNT; ++i) {
        if (thread_stack_slots[i >> 6] & (1ULL << (i & 63u)))
            ++count;
    }
    return count;
}

void thread_test_fail_kernel_stack_allocation_once(void) {
    thread_test_fail_stack_allocation = 1u;
}

void thread_test_fail_enqueue_once(void) {
    thread_test_fail_enqueue = 1u;
}

static int thread_kernel_stack_allocate(struct pros_thread *thread) {
    if (thread_test_fail_stack_allocation) {
        thread_test_fail_stack_allocation = 0u;
        return -1;
    }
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

    /*
     * A stack slot and its physical pages have exactly one registry owner.
     * Per-record mapping checks alone are insufficient: two corrupted
     * records can otherwise both validate the same allocation, allowing the
     * first reap to free resources still referenced by the second record.
     */
    for (const struct pros_thread *other = thread_registry; other;
         other = other->registry_next) {
        if (other == thread) continue;
        if (other->kernel_stack_slot == slot ||
            other->kernel_stack_base == thread->kernel_stack_base)
            return 0;
        for (uint32_t i = 0; i < PROS_THREAD_STACK_PAGE_COUNT; ++i) {
            if (!thread->kernel_stack_pages[i]) return 0;
            for (uint32_t j = 0; j < PROS_THREAD_STACK_PAGE_COUNT; ++j) {
                if (other->kernel_stack_pages[j] &&
                    other->kernel_stack_pages[j] == thread->kernel_stack_pages[i])
                    return 0;
            }
        }
    }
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
        uint64_t va = expected_base + (uint64_t)i * PROSENJIT_PAGE_SIZE;
        if (!thread->kernel_stack_pages[i] ||
            paging_translate(va) != thread->kernel_stack_pages[i] ||
            !physical_page_is_allocated(thread->kernel_stack_pages[i]))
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
    thread_stack_slots[slot >> 6] &= ~(1ULL << (slot & 63u));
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
    if (!thread || !thread->kernel_stack_base ||
        thread->kernel_stack_size < PROS_THREAD_KERNEL_STACK_SIZE)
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
int thread_is_queued(const struct pros_thread *thread) {
    return thread && (thread == runq_head || thread->next || thread->prev);
}

/* Unlink a specific queued thread without disturbing other runnable entries. */
int thread_remove_queued(struct pros_thread *thread) {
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
    return 0;
}

uint32_t thread_process_remove_queued(struct pros_process *process)
{
    uint64_t irq_flags;
    uint32_t removed = 0u;
    struct pros_thread *thread;

    if (!process)
        return 0u;
    irq_flags = thread_irq_save();
    thread = runq_head;
    while (thread) {
        struct pros_thread *next = thread->next;
        if (thread->process == process) {
            if (thread->prev)
                thread->prev->next = thread->next;
            else
                runq_head = thread->next;
            if (thread->next)
                thread->next->prev = thread->prev;
            else
                runq_tail = thread->prev;
            thread->next = 0;
            thread->prev = 0;
            ++removed;
        }
        thread = next;
    }
    thread_irq_restore(irq_flags);
    return removed;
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
    if (process->quarantined ||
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
    return (thread->process->quarantined ||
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
    wait_timeout_completed = 0u;
    wait_timeout_retries = 0u;
    wait_timeout_invalid = 0u;
    for (uint32_t i = 0; i < (PROS_THREAD_STACK_SLOT_COUNT + 63u) / 64u; ++i)
        thread_stack_slots[i] = 0u;
    return 0;
}

/*
 * process_selftest() constructs temporary scheduler threads on its own
 * stack. They must never escape into the live timer scheduler: first move
 * TSS RSP0 back to the bootstrap stack, prove the current C stack is not
 * inside any owned thread stack, then release every uniquely-owned stack
 * and clear all scheduler registries/queues.
 */
int thread_manager_selftest_reset(void) {
    uint64_t rsp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    for (struct pros_thread *it = thread_registry; it; it = it->registry_next) {
        if (!thread_ipc_receive_empty(it))
            return -1;
        if (it->kernel_stack_base) {
            uint64_t base = (uint64_t)(uintptr_t)it->kernel_stack_base;
            if (base > UINT64_MAX - it->kernel_stack_size ||
                (rsp >= base && rsp < base + it->kernel_stack_size) ||
                !thread_kernel_stack_valid(it))
                return -1;
        } else if (it->kernel_stack_size != 0 ||
                   it->kernel_stack_slot != PROS_THREAD_STACK_SLOT_COUNT) {
            return -1;
        }
    }

    if (thread_activate_bootstrap_stack() != 0)
        return -1;

    struct pros_thread *it = thread_registry;
    while (it) {
        struct pros_thread *next = it->registry_next;
        if (it->kernel_stack_base && thread_kernel_stack_release(it) != 0)
            return -1;
        it->next = 0;
        it->prev = 0;
        it->registry_next = 0;
        it->interrupt_frame = 0;
        it->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
        it->wait_channel = 0;
        it->wait_kind = PROS_THREAD_WAIT_NONE;
        thread_wait_registration_reset(it);
        it->blocked_syscall = 0;
        it->blocked_syscall_result = 0u;
        it->blocked_syscall_resume = 0u;
        it->ipc_receive_channel = 0;
        it->ipc_receive_token = 0u;
        it->ipc_receive_buffer_pin = (struct pros_usercopy_pin){0};
        it->ipc_receive_length_pin = (struct pros_usercopy_pin){0};
        it->process = 0;
        it->state = PROS_THREAD_DEAD;
        it = next;
    }

    runq_head = 0;
    runq_tail = 0;
    current_thread = 0;
    thread_registry = 0;
    wait_timeout_completed = 0u;
    wait_timeout_retries = 0u;
    wait_timeout_invalid = 0u;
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
    if (process && (process_state(process) == PROS_PROCESS_DEAD ||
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
    thread->termination_safe_rip = 0u;
    for (size_t i = 0; i < sizeof(thread->user_interrupt_frame_storage) / sizeof(uint64_t); ++i)
        ((uint64_t *)&thread->user_interrupt_frame_storage)[i] = 0;
    thread->wait_channel = 0;
    thread->wait_kind = PROS_THREAD_WAIT_NONE;
    thread->blocked_syscall = 0;
    thread->blocked_syscall_result = 0u;
    thread->blocked_syscall_resume = 0u;
    thread->wait_deadline_tick = 0u;
    thread->ipc_receive_channel = 0;
    thread->ipc_receive_token = 0u;
    thread->ipc_receive_buffer_pin = (struct pros_usercopy_pin){0};
    thread->ipc_receive_length_pin = (struct pros_usercopy_pin){0};
    thread_wait_registration_reset(thread);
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

int thread_init_kernel(struct pros_thread *thread, uint64_t tid,
                       uint64_t entry) {
    return thread_initialize(thread, 0, PROS_THREAD_OWNER_KERNEL, tid, entry);
}

/*
 * Build the first user-mode IRET frame without publishing the thread runnable.
 * The caller owns the later process/run-queue publication transaction.
 */
int thread_build_initial_user_frame(struct pros_thread *thread,
                                    uint64_t entry,
                                    uint64_t user_stack_top,
                                    uint64_t initial_arg0) {
    if (!thread) return -1;

    uint64_t irq_flags = thread_irq_save();
    int rc = -1;
    struct pros_process *process = thread->process;
    int current_boot_handoff =
        process && thread->state == PROS_THREAD_RUNNING &&
        current_thread == thread && process_current() == process &&
        cpu_get_kernel_stack() ==
            (uint64_t)(uintptr_t)thread->kernel_stack_base +
                thread->kernel_stack_size;

    if (!process || thread->owner_kind != PROS_THREAD_OWNER_PROCESS ||
        (thread->state != PROS_THREAD_NEW && !current_boot_handoff) ||
        thread->wait_channel || thread->blocked_syscall ||
        thread_is_queued(thread) || !thread_kernel_stack_valid(thread) ||
        process->quarantined ||
        (process_state(process) != PROS_PROCESS_NEW &&
         process_state(process) != PROS_PROCESS_READY &&
         process_state(process) != PROS_PROCESS_RUNNING) ||
        process->user_entry != entry ||
        process->user_stack_top != user_stack_top ||
        (thread->state == PROS_THREAD_NEW &&
         (thread->interrupt_frame ||
          thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE)) ||
        (current_boot_handoff &&
         ((!thread->interrupt_frame &&
           thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE) ||
          (thread->interrupt_frame &&
           thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_KERNEL &&
           !(thread->interrupt_frame ==
                 &thread->user_interrupt_frame_storage &&
             thread->interrupt_frame_kind == PROS_INTERRUPT_FRAME_USER)))) ||
        (user_stack_top & 0xFULL) != 0u ||
        user_stack_top < sizeof(uint64_t) ||
        address_space_validate_user_entry(&process->address_space, entry) != 0 ||
        address_space_validate_user_stack(&process->address_space,
                                          user_stack_top) != 0 ||
        address_space_validate_user_range(&process->address_space,
                                          user_stack_top - sizeof(uint64_t),
                                          sizeof(uint64_t), 1) != 0)
        goto out;

    struct pros_interrupt_frame frame = {0};
    frame.rdi = initial_arg0;
    frame.rip = entry;
    frame.cs = 0x1Bu;
    frame.rflags = 0x202u;
    frame.user_rsp = user_stack_top;
    frame.user_ss = 0x23u;

    thread->user_interrupt_frame_storage = frame;
    thread->interrupt_frame = &thread->user_interrupt_frame_storage;
    thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    rc = 0;

out:
    thread_irq_restore(irq_flags);
    return rc;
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

    /*
     * Read-only preflight before process handles/address space are released.
     * A late TSS/RSP/stack failure must leave the zombie retryable.
     */
    uint64_t rsp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    uint64_t active_tss_stack = cpu_get_kernel_stack();

    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process != process) continue;
        if (thread->state != PROS_THREAD_DEAD || thread->wait_channel ||
            thread->wait_kind != PROS_THREAD_WAIT_NONE ||
            thread->blocked_syscall || thread->blocked_syscall_result ||
            thread->blocked_syscall_resume || thread->wait_deadline_tick ||
            !thread_ipc_receive_empty(thread) ||
            thread_is_queued(thread)) return 0;

        if (thread->kernel_stack_base) {
            uint64_t stack_base =
                (uint64_t)(uintptr_t)thread->kernel_stack_base;
            if (stack_base > UINT64_MAX - thread->kernel_stack_size)
                return 0;
            uint64_t stack_top = stack_base + thread->kernel_stack_size;
            if (active_tss_stack == stack_top ||
                (rsp >= stack_base && rsp < stack_top) ||
                !thread_kernel_stack_valid(thread))
                return 0;
        } else if (thread->kernel_stack_size ||
                   thread->kernel_stack_slot != PROS_THREAD_STACK_SLOT_COUNT ||
                   thread->kernel_stack_pages[0] ||
                   thread->kernel_stack_pages[1] ||
                   thread->kernel_stack_pages[2] ||
                   thread->kernel_stack_pages[3]) {
            return 0;
        }
    }
    return 1;
}

int thread_process_termination_preflight(struct pros_process *process) {
    if (!process) return -1;
    uint64_t irq_flags = thread_irq_save();
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process != process) continue;
        if (thread->state == PROS_THREAD_DEAD) {
            if (thread->wait_channel ||
                thread->wait_kind != PROS_THREAD_WAIT_NONE ||
                !thread_wait_registration_empty(&thread->wait_registration) ||
                thread->blocked_syscall || thread->blocked_syscall_result ||
                thread->blocked_syscall_resume || thread->wait_deadline_tick ||
                !thread_ipc_receive_empty(thread) ||
                thread->termination_safe_rip != 0u) {
                thread_irq_restore(irq_flags);
                return -1;
            }
            continue;
        }
        /*
         * The saved-frame pointer and tag are one integrity unit. Reject
         * impossible combinations and malformed selectors before teardown:
         * otherwise a corrupted tag could make a live CPL0 continuation look
         * like a safe USER/NONE continuation and discard kernel resources.
         */
        if (thread->ipc_receive_channel) {
            if (thread->ipc_receive_token == 0u ||
                !ipc_channel_receive_reservation_valid_for_thread(thread)) {
                thread_irq_restore(irq_flags);
                return -1;
            }
        } else if (!thread_ipc_receive_empty(thread)) {
            thread_irq_restore(irq_flags);
            return -1;
        }
        if (!thread->interrupt_frame) {
            if (thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE ||
                thread->termination_safe_rip != 0u) {
                thread_irq_restore(irq_flags);
                return -1;
            }
        } else if (thread->interrupt_frame_kind ==
                       PROS_INTERRUPT_FRAME_KERNEL) {
            if (!thread_interrupt_frame_valid(thread->interrupt_frame,
                    PROS_INTERRUPT_FRAME_KERNEL)) {
                thread_irq_restore(irq_flags);
                return -1;
            }
            /*
             * Ordinary CPL0 continuations must run to completion. Only a
             * trusted kernel-marked idle continuation at the exact approved
             * RIP may be terminated by an external reaper.
             */
            if (thread->termination_safe_rip == 0u ||
                thread->interrupt_frame->rip != thread->termination_safe_rip) {
                thread_irq_restore(irq_flags);
                return -1;
            }
        } else if (thread->interrupt_frame_kind ==
                       PROS_INTERRUPT_FRAME_USER) {
            if (thread->termination_safe_rip != 0u ||
                !thread_interrupt_frame_valid(thread->interrupt_frame,
                    PROS_INTERRUPT_FRAME_USER)) {
                thread_irq_restore(irq_flags);
                return -1;
            }
        } else {
            thread_irq_restore(irq_flags);
            return -1;
        }
        if (thread->wait_channel) {
            struct pros_wait_registration *registration =
                &thread->wait_registration;
            if (!thread_wait_registration_single_valid(
                    registration, thread->wait_channel,
                    thread->wait_kind)) {
                thread_irq_restore(irq_flags);
                return -1;
            }
            int waiter_valid = 0;
            if (thread->wait_kind == PROS_THREAD_WAIT_IPC)
                waiter_valid = ipc_channel_waiter_valid(
                    (struct pros_ipc_channel *)thread->wait_channel, thread);
            else if (thread->wait_kind == PROS_THREAD_WAIT_EVENT)
                waiter_valid = event_waiter_valid(
                    (struct pros_event *)thread->wait_channel, thread);
            if (!waiter_valid) {
                thread_irq_restore(irq_flags);
                return -1;
            }
        } else if (thread->wait_kind != PROS_THREAD_WAIT_NONE ||
                   !thread_wait_registration_empty(
                       &thread->wait_registration)) {
            thread_irq_restore(irq_flags);
            return -1;
        }
    }
    thread_irq_restore(irq_flags);
    return 0;
}

int thread_mark_current_termination_safe(uint64_t safe_rip)
{
    uint64_t irq_flags;
    /*
     * The current kernel is linked at 1 MiB and executes through its
     * identity-mapped text, not a mandatory high-half virtual address.
     * Validate the continuation against the linker-defined kernel text
     * interval instead of assuming a high-half layout.
     */
    const uint64_t kernel_text_start =
        (uint64_t)(uintptr_t)__kernel_text_start;
    const uint64_t kernel_text_end =
        (uint64_t)(uintptr_t)__kernel_text_end;
    if (safe_rip == 0u || kernel_text_start >= kernel_text_end ||
        safe_rip < kernel_text_start || safe_rip >= kernel_text_end)
        return -1;
    irq_flags = thread_irq_save();
    struct pros_thread *thread = current_thread;
    if (!thread || !thread->process ||
        thread->owner_kind != PROS_THREAD_OWNER_PROCESS ||
        thread->state != PROS_THREAD_RUNNING ||
        thread->termination_safe_rip != 0u ||
        thread->wait_channel || thread->blocked_syscall) {
        thread_irq_restore(irq_flags);
        return -1;
    }
    thread->termination_safe_rip = safe_rip;
    thread_irq_restore(irq_flags);
    return 0;
}

int thread_terminate_process(struct pros_process *process) {
    if (!process) return -1;

    /* Keep the waiter preflight and termination commit atomic on this UP kernel. */
    uint64_t irq_flags = thread_irq_save();
    if (thread_process_termination_preflight(process) != 0) {
        thread_irq_restore(irq_flags);
        return -1;
    }

    /*
     * A CPL3 receive transaction owns a channel reference and page-mapping
     * pins in its thread record. Cancel every such transaction before the
     * process can reach address-space teardown. Preflight above validated all
     * owner/token pairs, so this UP-atomic pass is expected to be infallible.
     */
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process == process && thread->ipc_receive_channel &&
            ipc_channel_receive_cancel_for_thread(thread) != PROSENJIT_IPC_OK) {
            thread_irq_restore(irq_flags);
            return -1;
        }
    }

    int terminated_current = 0;

    /* Unlink process-owned threads before clearing their queue links. */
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
        if (thread == current_thread)
            terminated_current = 1;
        if (thread->wait_channel) {
            int cancel_rc = -1;
            if (thread->wait_kind == PROS_THREAD_WAIT_IPC)
                cancel_rc = ipc_channel_cancel_waiter(
                    (struct pros_ipc_channel *)thread->wait_channel, thread);
            else if (thread->wait_kind == PROS_THREAD_WAIT_EVENT)
                cancel_rc = event_cancel_waiter(
                    (struct pros_event *)thread->wait_channel, thread);
            if (cancel_rc != 0) {
                thread_irq_restore(irq_flags);
                return -1;
            }
        } else if (thread->wait_kind != PROS_THREAD_WAIT_NONE) {
            thread_irq_restore(irq_flags);
            return -1;
        }
        thread->wait_channel = 0;
        thread->wait_kind = PROS_THREAD_WAIT_NONE;
        thread_wait_registration_reset(thread);
        thread->blocked_syscall = 0;
        thread->blocked_syscall_result = 0u;
        thread->blocked_syscall_resume = 0u;
        thread->wait_deadline_tick = 0u;
        thread->ipc_receive_channel = 0;
        thread->ipc_receive_token = 0u;
        thread->ipc_receive_buffer_pin = (struct pros_usercopy_pin){0};
        thread->ipc_receive_length_pin = (struct pros_usercopy_pin){0};
        thread->interrupt_frame = 0;
        thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
        thread->termination_safe_rip = 0u;
        thread->next = 0;
        thread->prev = 0;
        thread->state = PROS_THREAD_DEAD;
    }

    if (terminated_current) {
        current_thread = 0;
        (void)thread_activate_bootstrap_stack();
    }
    thread_irq_restore(irq_flags);
    return 0;
}

int thread_reap_process(struct pros_process *process) {
    uint64_t irq_flags = thread_irq_save();
    if (!thread_process_reapable(process)) {
        thread_irq_restore(irq_flags);
        return -1;
    }
    uint64_t rsp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    uint64_t active_tss_stack = cpu_get_kernel_stack();

    /*
     * Phase A: validate every matching record and every stack allocation
     * before releasing any resource or changing registry links.
     */
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process != process) continue;
        uint64_t stack_base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
        if (thread->state != PROS_THREAD_DEAD || thread->wait_channel ||
            thread->wait_kind != PROS_THREAD_WAIT_NONE ||
            thread->blocked_syscall || thread->blocked_syscall_result ||
            thread->blocked_syscall_resume || thread->wait_deadline_tick ||
            thread->termination_safe_rip != 0u || thread_is_queued(thread)) {
            thread_irq_restore(irq_flags);
            return -1;
        }
        if (thread->kernel_stack_base) {
            if (stack_base > UINT64_MAX - thread->kernel_stack_size) {
                thread_irq_restore(irq_flags);
                return -1;
            }
            uint64_t stack_top = stack_base + thread->kernel_stack_size;
            if (active_tss_stack == stack_top ||
                (rsp >= stack_base && rsp < stack_top) ||
                !thread_kernel_stack_valid(thread)) {
                thread_irq_restore(irq_flags);
                return -1;
            }
        } else if (thread->kernel_stack_size ||
                   thread->kernel_stack_slot != PROS_THREAD_STACK_SLOT_COUNT ||
                   thread->kernel_stack_pages[0] ||
                   thread->kernel_stack_pages[1] ||
                   thread->kernel_stack_pages[2] ||
                   thread->kernel_stack_pages[3]) {
            thread_irq_restore(irq_flags);
            return -1;
        }
    }

    /*
     * Phase B: release stacks while every registry record is still linked.
     * IRQ exclusion plus the complete preflight makes the commit deterministic
     * on this UP kernel; registry mutation is deferred until cleanup succeeds.
     */
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process == process && thread->kernel_stack_base &&
            thread_kernel_stack_release(thread) != 0) {
            thread_irq_restore(irq_flags);
            return -1;
        }
    }

    /* Phase C: all fallible validation/cleanup is complete; unlink records. */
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
        thread->interrupt_frame = 0;
        thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
        thread->termination_safe_rip = 0u;
        thread->wait_channel = 0;
        thread->wait_kind = PROS_THREAD_WAIT_NONE;
        thread_wait_registration_reset(thread);
        thread->blocked_syscall = 0;
        thread->blocked_syscall_result = 0u;
        thread->blocked_syscall_resume = 0u;
    }
    thread_irq_restore(irq_flags);
    return 0;
}
int thread_reap_kernel(struct pros_thread *thread) {
    if (!thread || thread->owner_kind != PROS_THREAD_OWNER_KERNEL ||
        thread->process || thread == current_thread ||
        thread->state != PROS_THREAD_DEAD || thread->wait_channel ||
        thread->blocked_syscall || thread->blocked_syscall_result ||
        thread->blocked_syscall_resume || thread->wait_deadline_tick ||
        thread_is_queued(thread) ||
        !thread_kernel_stack_valid(thread))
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
    thread->wait_kind = PROS_THREAD_WAIT_NONE;
    thread_wait_registration_reset(thread);
    thread->blocked_syscall = 0;
    thread->blocked_syscall_result = 0u;
    thread->blocked_syscall_resume = 0u;
    thread->wait_deadline_tick = 0u;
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
    if (thread_test_fail_enqueue) {
        thread_test_fail_enqueue = 0u;
        return -1;
    }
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

    do {
        next = thread_dequeue();
        if (!next) return -1;
        if (!thread_process_runnable(next)) {
            /* A blocked kernel worker remains wakeable; invalid owners die. */
            next->state = thread_ineligible_state(next);
        }
    } while (next->state == PROS_THREAD_DEAD ||
             next->state == PROS_THREAD_BLOCKED);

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
        return frame->cs == 0x08u;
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

struct pros_interrupt_frame *thread_schedule_interrupt(
    struct pros_interrupt_frame *current_frame,
    enum pros_interrupt_frame_kind frame_kind) {
    struct pros_thread *prev = current_thread;
    if (!current_frame) return current_frame;

    /* The selector privilege level must agree with the entry stub's tag. */
    if (!thread_interrupt_frame_valid(current_frame, frame_kind)) {
        /*
         * Never IRET through a frame whose kind/selectors disagree. Returning
         * it unchanged would turn a failed validation into an unsafe resume.
         * Detach the thread, cancel any IPC waiter, and park on the bootstrap
         * privilege stack until another eligible thread can be scheduled.
         */
        if (prev) {
            if (prev->wait_channel) {
                if (prev->wait_kind == PROS_THREAD_WAIT_IPC)
                    (void)ipc_channel_cancel_waiter(
                        (struct pros_ipc_channel *)prev->wait_channel, prev);
                else if (prev->wait_kind == PROS_THREAD_WAIT_EVENT)
                    (void)event_cancel_waiter(
                        (struct pros_event *)prev->wait_channel, prev);
            }
            prev->wait_channel = 0;
            prev->wait_kind = PROS_THREAD_WAIT_NONE;
            thread_wait_registration_reset(prev);
            prev->blocked_syscall = 0;
            prev->blocked_syscall_result = 0u;
            prev->blocked_syscall_resume = 0u;
            prev->wait_deadline_tick = 0u;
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
            if (prev->wait_channel) {
                if (prev->wait_kind == PROS_THREAD_WAIT_IPC)
                    (void)ipc_channel_cancel_waiter(
                        (struct pros_ipc_channel *)prev->wait_channel, prev);
                else if (prev->wait_kind == PROS_THREAD_WAIT_EVENT)
                    (void)event_cancel_waiter(
                        (struct pros_event *)prev->wait_channel, prev);
            }
            prev->wait_channel = 0;
            prev->wait_kind = PROS_THREAD_WAIT_NONE;
            thread_wait_registration_reset(prev);
            prev->blocked_syscall = 0;
            prev->blocked_syscall_result = 0u;
            prev->blocked_syscall_resume = 0u;
            prev->wait_deadline_tick = 0u;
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
            if (prev->wait_kind == PROS_THREAD_WAIT_IPC) {
                (void)ipc_channel_wake_one(
                    (struct pros_ipc_channel *)prev->wait_channel);
            } else if (prev->wait_kind == PROS_THREAD_WAIT_EVENT) {
                (void)event_wake_waiters(
                    (struct pros_event *)prev->wait_channel);
            }
            /* Shared retry after a fresh USER frame has been published. */
            thread_wait_timeout_tick();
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
            ((next->interrupt_frame &&
              !thread_interrupt_frame_valid(
                  next->interrupt_frame,
                  (enum pros_interrupt_frame_kind)next->interrupt_frame_kind)) ||
             (!next->interrupt_frame &&
              next->interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE))) {
            /* Never restore a stale/mistagged frame belonging to another ABI. */
            next->interrupt_frame = 0;
            next->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
            next->blocked_syscall = 0;
            next->blocked_syscall_result = 0u;
            next->blocked_syscall_resume = 0u;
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

    if (next->interrupt_frame) {
        if (frame_kind == PROS_INTERRUPT_FRAME_USER)
            syscall_debug_selected_frame(next->interrupt_frame);
        return next->interrupt_frame;
    }

    /* First interrupt-driven run: synthesize a complete long-mode IRET frame. */
    /*
     * Long mode always restores SS:RSP with IRETQ, including a CPL0 return.
     * Keep all five IRET words in every frame; a three-word kernel tail makes
     * IRETQ read the guard page above this stack while loading RSP/SS.
     */
    const size_t kernel_frame_size = sizeof(struct pros_interrupt_frame);
    /*
     * The cooperative context.rsp points at its saved callee-register frame,
     * not at an empty runtime stack. An interrupt-driven first run must place
     * the IRET frame at the top of the owned kernel stack so IRET leaves RSP
     * at stack_top with the normal SysV call alignment.
     */
    uint64_t kernel_stack_top =
        (uint64_t)(uintptr_t)next->kernel_stack_base +
        next->kernel_stack_size;
    struct pros_interrupt_frame *frame =
        (struct pros_interrupt_frame *)(uintptr_t)(kernel_stack_top -
                                                   kernel_frame_size);
    frame->rax = frame->rbx = frame->rcx = frame->rdx = 0;
    frame->rsi = frame->rdi = frame->rbp = 0;
    frame->r8 = frame->r9 = frame->r10 = frame->r11 = 0;
    frame->r12 = (uint64_t)(uintptr_t)next;
    frame->r13 = frame->r14 = frame->r15 = 0;
    frame->rip = (uint64_t)(uintptr_t)thread_start_trampoline;
    frame->cs = 0x08;
    frame->rflags = 0x202;
    frame->user_rsp = kernel_stack_top;
    frame->user_ss = 0; /* Long-mode kernel SS is the permitted null selector. */
    next->interrupt_frame = frame;
    next->interrupt_frame_kind = PROS_INTERRUPT_FRAME_KERNEL;
    if (frame_kind == PROS_INTERRUPT_FRAME_USER)
        syscall_debug_selected_frame(frame);
    return frame;
}

int thread_block_kind(void *wait_channel, enum pros_thread_wait_kind kind) {
    if (!current_thread || !wait_channel ||
        (kind != PROS_THREAD_WAIT_IPC && kind != PROS_THREAD_WAIT_EVENT) ||
        current_thread->state != PROS_THREAD_RUNNING ||
        current_thread->wait_channel || current_thread->wait_kind != PROS_THREAD_WAIT_NONE)
        return -1;
    /*
     * Legacy IPC/EVENT waits are represented as one-entry ANY registrations.
     * Check the descriptor before publishing any blocked-thread metadata.
     */
    struct pros_wait_registration *registration =
        &current_thread->wait_registration;
    if (!thread_wait_registration_empty(registration))
        return -1;
    current_thread->wait_channel = wait_channel;
    current_thread->wait_kind = (uint32_t)kind;
    registration->entries[0].object = wait_channel;
    registration->entries[0].kind = (uint32_t)kind;
    registration->entries[0].owns_reference = 1u;
    registration->entry_count = 1u;
    registration->mode = PROS_WAIT_MODE_ANY;
    registration->winner_index = UINT32_MAX;
    registration->completed = 0u;
    registration->result = 0u;
    current_thread->blocked_syscall_result = 0u;
    current_thread->blocked_syscall_resume = 0u;
    current_thread->wait_deadline_tick = 0u;
    current_thread->state = PROS_THREAD_BLOCKED;
    return 0;
}

int thread_block(void *wait_channel) {
    return thread_block_kind(wait_channel, PROS_THREAD_WAIT_IPC);
}

int thread_wake(struct pros_thread *thread) {
    if (!thread || thread->state != PROS_THREAD_BLOCKED ||
        !thread_process_runnable(thread))
        return -1;

    /*
     * The legacy wake path removes exactly one object-queue registration.
     * Until coordinated multi-queue completion is installed, refusing a
     * multi-entry descriptor is safer than waking it from only one object
     * and leaking the other retained references / queue links.
     */
    if (thread->wait_registration.entry_count > 1u ||
        (thread->wait_registration.entry_count == 1u &&
         !thread_wait_registration_single_valid(
             &thread->wait_registration, thread->wait_channel,
             thread->wait_kind)))
        return -1;

    if (thread->blocked_syscall != 0 &&
        (thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
         !thread_interrupt_frame_valid(
             thread->interrupt_frame, PROS_INTERRUPT_FRAME_USER) ||
         thread->interrupt_frame->rip < 2u))
        return -1;

    /*
     * Publish the completed syscall continuation before exposing this thread
     * on the run queue. Save the old words so a failed enqueue leaves the
     * blocked receiver's frame and wake state unchanged.
     */
    uint64_t blocked_syscall = thread->blocked_syscall;
    uint32_t completed_syscall = thread->blocked_syscall_resume;
    uint64_t original_rax = 0;
    uint64_t original_rip = 0;
    if (blocked_syscall != 0) {
        original_rax = thread->interrupt_frame->rax;
        original_rip = thread->interrupt_frame->rip;
        if (thread->blocked_syscall_resume) {
            /* The wait condition itself completed; return directly to CPL3. */
            thread->interrupt_frame->rax = thread->blocked_syscall_result;
        } else {
            /* Data-bearing waits such as IPC must replay the syscall. */
            thread->interrupt_frame->rax = blocked_syscall;
            thread->interrupt_frame->rip = original_rip - 2u;
        }
    } else if (thread->blocked_syscall_resume) {
        return -1;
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
    thread->blocked_syscall_result = 0u;
    thread->blocked_syscall_resume = 0u;
    /*
     * A timed IPC receive replays its syscall after data wakeup. Preserve its
     * absolute deadline across that replay; timeout completion clears it.
     */
    if (blocked_syscall != PROSENJIT_SYS_IPC_RECEIVE_TIMEOUT ||
        completed_syscall)
        thread->wait_deadline_tick = 0u;
    thread->wait_channel = 0;
    thread->wait_kind = PROS_THREAD_WAIT_NONE;
    thread_wait_registration_reset(thread);
    return 0;
}

int thread_wake_complete(struct pros_thread *thread, uint64_t result)
{
    if (!thread || thread->blocked_syscall == 0u ||
        thread->blocked_syscall_resume)
        return -1;
    thread->blocked_syscall_result = result;
    thread->blocked_syscall_resume = 1u;
    if (thread_wake(thread) == 0)
        return 0;
    thread->blocked_syscall_result = 0u;
    thread->blocked_syscall_resume = 0u;
    return -1;
}

/*
 * One deadline worker owns timeout dispatch for every typed wait. The
 * registry is stable while interrupts are disabled; wait-kind-specific code
 * performs the object-locked unlink and drops the waiter's object reference.
 */
void thread_wait_timeout_tick(void)
{
    uint64_t flags = thread_irq_save();
    uint64_t now = timer_ticks();

    /*
     * The registry is stable with local interrupts disabled on this UP
     * scheduler. Validate both the per-thread transaction and its object queue
     * before dispatch; a corrupt/stale link must never be woken as a timeout.
     */
    for (struct pros_thread *waiter = thread_registry; waiter;
         waiter = waiter->registry_next) {
        if (waiter->state != PROS_THREAD_BLOCKED ||
            waiter->wait_deadline_tick == 0u ||
            waiter->wait_deadline_tick > now)
            continue;

        if (!waiter->wait_channel ||
            !thread_wait_registration_single_valid(
                &waiter->wait_registration, waiter->wait_channel,
                waiter->wait_kind)) {
            ++wait_timeout_invalid;
            continue;
        }

        int queue_valid = 0;
        int dispatch_rc = 0;
        if (waiter->wait_kind == PROS_THREAD_WAIT_IPC) {
            queue_valid = ipc_channel_waiter_valid(
                (struct pros_ipc_channel *)waiter->wait_channel, waiter);
            if (queue_valid)
                dispatch_rc = ipc_timeout_waiter(waiter, now);
        } else if (waiter->wait_kind == PROS_THREAD_WAIT_EVENT) {
            queue_valid = event_waiter_valid(
                (struct pros_event *)waiter->wait_channel, waiter);
            if (queue_valid)
                dispatch_rc = event_timeout_waiter(waiter, now);
        } else {
            ++wait_timeout_invalid;
            continue;
        }

        if (!queue_valid || dispatch_rc == 0) {
            ++wait_timeout_invalid;
        } else if (dispatch_rc < 0) {
            /* Failed frame publication/enqueue remains queued for next tick. */
            ++wait_timeout_retries;
        } else {
            ++wait_timeout_completed;
        }
    }
    thread_irq_restore(flags);
}

uint64_t thread_wait_timeout_completed_count(void)
{
    return wait_timeout_completed;
}

uint64_t thread_wait_timeout_retry_count(void)
{
    return wait_timeout_retries;
}

uint64_t thread_wait_timeout_invalid_count(void)
{
    return wait_timeout_invalid;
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
        !thread_kernel_stack_valid(&probe) ||
        !thread_wait_registration_empty(&probe.wait_registration))
        return -3;

    /* The generic descriptor accepts one owned wait entry and rejects
     * inconsistent multi-entry metadata until coordinated queues are active. */
    probe.wait_registration.entries[0].object = &probe;
    probe.wait_registration.entries[0].kind = PROS_THREAD_WAIT_EVENT;
    probe.wait_registration.entries[0].owns_reference = 1u;
    probe.wait_registration.entry_count = 1u;
    probe.wait_channel = &probe;
    probe.wait_kind = PROS_THREAD_WAIT_EVENT;
    if (!thread_wait_registration_single_valid(&probe.wait_registration,
            &probe, PROS_THREAD_WAIT_EVENT) ||
        !thread_wait_registration_matches(
            &probe, &probe, PROS_THREAD_WAIT_EVENT) ||
        thread_wait_registration_matches(
            &probe, &probe, PROS_THREAD_WAIT_IPC) ||
        thread_wait_registration_empty(&probe.wait_registration))
        return -3;
    probe.wait_registration.entries[1].object = &probe;
    probe.wait_registration.entries[1].kind = PROS_THREAD_WAIT_EVENT;
    probe.wait_registration.entries[1].owns_reference = 1u;
    if (thread_wait_registration_single_valid(&probe.wait_registration,
            &probe, PROS_THREAD_WAIT_EVENT))
        return -3;
    thread_wait_registration_reset(&probe);
    probe.wait_channel = 0;
    probe.wait_kind = PROS_THREAD_WAIT_NONE;
    if (!thread_wait_registration_empty(&probe.wait_registration) ||
        thread_wait_registration_matches(
            &probe, &probe, PROS_THREAD_WAIT_EVENT))
        return -3;

    /*
     * Descriptor-only contract for coordinated multi-object waits. This does
     * not claim that IPC/EVENT queues are linked yet; it validates the bounded
     * registration set before queue integration is introduced.
     */
    probe.wait_registration.entries[0].object = &probe;
    probe.wait_registration.entries[0].kind = PROS_THREAD_WAIT_IPC;
    probe.wait_registration.entries[0].owns_reference = 1u;
    probe.wait_registration.entries[1].object = &probe.wait_registration;
    probe.wait_registration.entries[1].kind = PROS_THREAD_WAIT_EVENT;
    probe.wait_registration.entries[1].owns_reference = 1u;
    probe.wait_registration.entry_count = 2u;
    probe.wait_registration.mode = PROS_WAIT_MODE_ANY;
    if (!thread_wait_registration_multi_valid(&probe.wait_registration))
        return -3;
    probe.wait_registration.mode = PROS_WAIT_MODE_ALL;
    if (!thread_wait_registration_multi_valid(&probe.wait_registration))
        return -3;

    /*
     * Exercise the full fixed-capacity descriptor, including mixed IPC/EVENT
     * entries. This is still descriptor validation only: no queue links or
     * multi-object wake semantics are implied by this fixture.
     */
    probe.wait_registration.entries[2].object = &probe.context;
    probe.wait_registration.entries[2].kind = PROS_THREAD_WAIT_IPC;
    probe.wait_registration.entries[2].owns_reference = 1u;
    probe.wait_registration.entries[3].object =
        &probe.user_interrupt_frame_storage;
    probe.wait_registration.entries[3].kind = PROS_THREAD_WAIT_EVENT;
    probe.wait_registration.entries[3].owns_reference = 1u;
    probe.wait_registration.entry_count = PROS_THREAD_WAIT_OBJECTS_MAX;
    probe.wait_registration.mode = PROS_WAIT_MODE_ANY;
    if (!thread_wait_registration_multi_valid(&probe.wait_registration))
        return -3;
    probe.wait_registration.mode = PROS_WAIT_MODE_ALL;
    if (!thread_wait_registration_multi_valid(&probe.wait_registration))
        return -3;
    thread_wait_registration_reset(&probe);
    if (!thread_wait_registration_empty(&probe.wait_registration))
        return -3;
    probe.wait_registration.entries[0].object = &probe;
    probe.wait_registration.entries[0].kind = PROS_THREAD_WAIT_IPC;
    probe.wait_registration.entries[0].owns_reference = 1u;
    probe.wait_registration.entries[1].object = &probe.wait_registration;
    probe.wait_registration.entries[1].kind = PROS_THREAD_WAIT_EVENT;
    probe.wait_registration.entries[1].owns_reference = 1u;
    probe.wait_registration.entry_count = 2u;
    probe.wait_registration.mode = PROS_WAIT_MODE_ALL;
    probe.wait_registration.winner_index = UINT32_MAX;

    /*
     * The legacy single-object wake path must not publish a multi-object
     * registration as READY: it cannot unlink the other object queues.
     */
    probe.state = PROS_THREAD_BLOCKED;
    if (thread_wake(&probe) == 0 ||
        probe.state != PROS_THREAD_BLOCKED || thread_is_queued(&probe))
        return -3;
    probe.state = PROS_THREAD_NEW;

    /*
     * Reject every malformed transaction field independently. Keep the
     * baseline valid between probes so one corruption cannot mask another.
     */
    probe.wait_registration.mode = 2u;
    if (thread_wait_registration_multi_valid(&probe.wait_registration))
        return -3;
    probe.wait_registration.mode = PROS_WAIT_MODE_ALL;
    probe.wait_registration.winner_index = 0u;
    if (thread_wait_registration_multi_valid(&probe.wait_registration))
        return -3;
    probe.wait_registration.winner_index = UINT32_MAX;
    probe.wait_registration.completed = 1u;
    if (thread_wait_registration_multi_valid(&probe.wait_registration))
        return -3;
    probe.wait_registration.completed = 0u;
    probe.wait_registration.result = 1u;
    if (thread_wait_registration_multi_valid(&probe.wait_registration))
        return -3;
    probe.wait_registration.result = 0u;

    void *saved_object = probe.wait_registration.entries[1].object;
    uint32_t saved_kind = probe.wait_registration.entries[1].kind;
    probe.wait_registration.entries[1].object = 0;
    if (thread_wait_registration_multi_valid(&probe.wait_registration))
        return -3;
    probe.wait_registration.entries[1].object = saved_object;
    probe.wait_registration.entries[1].kind = PROS_THREAD_WAIT_NONE;
    if (thread_wait_registration_multi_valid(&probe.wait_registration))
        return -3;
    probe.wait_registration.entries[1].kind = saved_kind;
    probe.wait_registration.entries[1].owns_reference = 0u;
    if (thread_wait_registration_multi_valid(&probe.wait_registration))
        return -3;
    probe.wait_registration.entries[1].owns_reference = 1u;
    probe.wait_registration.entries[1].reserved[2] = 1u;
    if (thread_wait_registration_multi_valid(&probe.wait_registration))
        return -3;
    probe.wait_registration.entries[1].reserved[2] = 0u;

    probe.wait_registration.entry_count = 1u;
    if (thread_wait_registration_multi_valid(&probe.wait_registration))
        return -3;
    probe.wait_registration.entry_count = PROS_THREAD_WAIT_OBJECTS_MAX + 1u;
    if (thread_wait_registration_multi_valid(&probe.wait_registration))
        return -3;
    probe.wait_registration.entry_count = 2u;

    probe.wait_registration.entries[2].kind = PROS_THREAD_WAIT_EVENT;
    if (thread_wait_registration_multi_valid(&probe.wait_registration))
        return -3;
    probe.wait_registration.entries[2].kind = PROS_THREAD_WAIT_NONE;
    probe.wait_registration.entries[1].object =
        probe.wait_registration.entries[0].object;
    if (thread_wait_registration_multi_valid(&probe.wait_registration))
        return -3;
    thread_wait_registration_reset(&probe);
    if (!thread_wait_registration_empty(&probe.wait_registration))
        return -3;

    /*
     * Regression: two registry records must never validate the same kernel
     * stack allocation. A rejected process reap must leave both records and
     * the original stack allocation untouched.
     */
    static struct pros_thread alias_probe;
    if (alias_probe.registry_next || alias_probe.kernel_stack_base ||
        thread_init_kernel(&alias_probe, UINT64_MAX - 2u,
                           (uint64_t)(uintptr_t)thread_kernel_selftest_entry) != 0)
        return -3;
    void *alias_stack_base = alias_probe.kernel_stack_base;
    uint64_t alias_stack_size = alias_probe.kernel_stack_size;
    uint64_t alias_stack_pages[4];
    for (uint32_t i = 0; i < 4u; ++i)
        alias_stack_pages[i] = alias_probe.kernel_stack_pages[i];
    uint32_t alias_stack_slot = alias_probe.kernel_stack_slot;

    alias_probe.kernel_stack_base = probe.kernel_stack_base;
    alias_probe.kernel_stack_size = probe.kernel_stack_size;
    alias_probe.kernel_stack_slot = probe.kernel_stack_slot;
    for (uint32_t i = 0; i < 4u; ++i)
        alias_probe.kernel_stack_pages[i] = probe.kernel_stack_pages[i];
    probe.process = (struct pros_process *)(uintptr_t)1u;
    alias_probe.process = probe.process;
    probe.state = PROS_THREAD_DEAD;
    alias_probe.state = PROS_THREAD_DEAD;
    struct pros_thread *probe_registry_next = probe.registry_next;
    struct pros_thread *alias_registry_next = alias_probe.registry_next;
    if (thread_kernel_stack_valid(&probe) ||
        thread_kernel_stack_valid(&alias_probe) ||
        thread_process_reapable(probe.process) ||
        thread_reap_process(probe.process) != -1 ||
        probe.registry_next != probe_registry_next ||
        alias_probe.registry_next != alias_registry_next ||
        probe.kernel_stack_base == 0 || alias_probe.kernel_stack_base == 0) {
        probe.process = 0;
        alias_probe.process = 0;
        return -3;
    }

    probe.process = 0;
    alias_probe.process = 0;
    probe.state = PROS_THREAD_NEW;
    alias_probe.kernel_stack_base = alias_stack_base;
    alias_probe.kernel_stack_size = alias_stack_size;
    alias_probe.kernel_stack_slot = alias_stack_slot;
    for (uint32_t i = 0; i < 4u; ++i)
        alias_probe.kernel_stack_pages[i] = alias_stack_pages[i];
    alias_probe.state = PROS_THREAD_DEAD;
    if (!thread_kernel_stack_valid(&probe) ||
        !thread_kernel_stack_valid(&alias_probe) ||
        thread_reap_kernel(&alias_probe) != 0 ||
        alias_probe.kernel_stack_base || alias_probe.registry_next)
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
        thread_state(&probe) != PROS_THREAD_READY)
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
     * A blocked user syscall must be repaired before queue publication, and
     * an enqueue rejection must restore the original continuation exactly.
     */
    static struct pros_interrupt_frame wake_frame;
    probe.owner_kind = PROS_THREAD_OWNER_PROCESS;
    probe.process = saved_process;
    probe.state = PROS_THREAD_BLOCKED;
    probe.interrupt_frame = &wake_frame;
    probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    probe.wait_channel = &probe;
    probe.blocked_syscall = 0x55u;
    wake_frame = (struct pros_interrupt_frame){0};
    wake_frame.rip = 0x1002u;
    wake_frame.cs = 0x1Bu;
    wake_frame.rflags = 0x202u;
    wake_frame.user_rsp = 0x70000000u;
    wake_frame.user_ss = 0x23u;
    wake_frame.rax = 0xDEADBEEFu;
    probe.next = &probe; /* Force thread_enqueue() to reject this attempt. */
    if (thread_wake(&probe) == 0 ||
        probe.state != PROS_THREAD_BLOCKED ||
        probe.blocked_syscall != 0x55u ||
        wake_frame.rax != 0xDEADBEEFu ||
        wake_frame.rip != 0x1002u ||
        probe.wait_channel != &probe)
        return -6;
    probe.next = 0;
    if (thread_wake(&probe) != 0 ||
        probe.state != PROS_THREAD_READY ||
        probe.blocked_syscall != 0 ||
        wake_frame.rax != 0x55u ||
        wake_frame.rip != 0x1000u ||
        probe.wait_channel != 0 ||
        !thread_is_queued(&probe) ||
        thread_remove_queued(&probe) != 0)
        return -6;
    /*
     * A data-bearing timed IPC receive must replay with its original absolute
     * deadline intact. The deadline is cleared only by terminal completion.
     */
    probe.state = PROS_THREAD_BLOCKED;
    probe.wait_channel = &probe;
    probe.wait_kind = PROS_THREAD_WAIT_IPC;
    probe.blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE_TIMEOUT;
    probe.wait_deadline_tick = 77u;
    wake_frame.rax = 0x12345678u;
    wake_frame.rip = 0x3002u;
    if (thread_wake(&probe) != 0 ||
        probe.state != PROS_THREAD_READY ||
        probe.blocked_syscall != 0u ||
        probe.wait_deadline_tick != 77u ||
        wake_frame.rax != PROSENJIT_SYS_IPC_RECEIVE_TIMEOUT ||
        wake_frame.rip != 0x3000u ||
        probe.wait_channel != 0 ||
        thread_remove_queued(&probe) != 0)
        return -6;
    probe.wait_deadline_tick = 0u;
    probe.wait_kind = PROS_THREAD_WAIT_NONE;

    /*
     * EVENT-style waits complete at the saved USER continuation rather than
     * replaying INT 0x80 after an auto-reset signal has already been consumed.
     * A failed enqueue must restore the exact frame and clear the temporary
     * completion marker so the scheduler can retry safely.
     */
    probe.state = PROS_THREAD_BLOCKED;
    probe.wait_channel = &probe;
    probe.blocked_syscall = 0x66u;
    probe.blocked_syscall_result = 0u;
    probe.blocked_syscall_resume = 0u;
    wake_frame.rax = 0xA5A5A5A5u;
    wake_frame.rip = 0x2002u;
    probe.next = &probe;
    if (thread_wake_complete(&probe, 0u) == 0 ||
        probe.state != PROS_THREAD_BLOCKED ||
        probe.blocked_syscall != 0x66u ||
        probe.blocked_syscall_resume != 0u ||
        wake_frame.rax != 0xA5A5A5A5u ||
        wake_frame.rip != 0x2002u ||
        probe.wait_channel != &probe)
        return -6;
    probe.next = 0;
    if (thread_wake_complete(&probe, 0u) != 0 ||
        probe.state != PROS_THREAD_READY ||
        probe.blocked_syscall != 0u ||
        probe.blocked_syscall_resume != 0u ||
        wake_frame.rax != 0u ||
        wake_frame.rip != 0x2002u ||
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
    thread_wait_registration_reset(&probe);
    probe.blocked_syscall = 0;

    /*
     * A process must not discard a thread's saved CPL0 continuation: that
     * thread may still own VFS operation pins or other kernel resources.
     */
    static struct pros_interrupt_frame termination_frame;
    struct pros_process *termination_probe_process =
        (struct pros_process *)(uintptr_t)1u;
    probe.owner_kind = PROS_THREAD_OWNER_PROCESS;
    probe.process = termination_probe_process;
    probe.state = PROS_THREAD_READY;
    termination_frame = (struct pros_interrupt_frame){0};
    termination_frame.cs = 0x08u;
    probe.interrupt_frame = &termination_frame;
    probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_KERNEL;
    if (thread_process_termination_preflight(termination_probe_process) == 0)
        return -6;

    /* A valid saved USER continuation remains eligible for termination. */
    termination_frame.cs = 0x1Bu;
    termination_frame.user_ss = 0x23u;
    termination_frame.user_rsp = 0x70000000u;
    termination_frame.rflags = 0x202u;
    probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    if (thread_process_termination_preflight(termination_probe_process) != 0)
        return -6;

    probe.interrupt_frame = 0;
    probe.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    probe.process = 0;
    probe.owner_kind = PROS_THREAD_OWNER_KERNEL;
    probe.state = PROS_THREAD_BLOCKED;

    /*
     * Kernel workers must execute with the kernel page tables, not retain the
     * outgoing user process context. Restore the original process afterwards.
     */
    process_set_current(0);
    if (process_current() != 0) return -6;
    process_set_current(saved_process);
    if (process_current() != saved_process) return -6;

    /*
     * Process termination must cancel a thread-owned receive reservation,
     * release its transferred channel reference, and leave the queued message
     * available to another receiver before the thread/address space is reaped.
     */
    static struct pros_process receive_termination_process;
    static struct pros_thread receive_termination_thread;
    static struct pros_ipc_channel receive_termination_channel;
    static const uint8_t receive_termination_message[] = {0x71u, 0x72u};
    uint8_t receive_termination_copy[sizeof(receive_termination_message)] = {0};
    uint32_t receive_termination_length = 0u;
    uint64_t receive_termination_token = 0u;
    if (receive_termination_thread.registry_next ||
        receive_termination_thread.kernel_stack_base)
        return -90;
    receive_termination_process = (struct pros_process){0};
    object_init(&receive_termination_process.object, PROS_OBJECT_PROCESS);
    receive_termination_process.state = PROS_PROCESS_NEW;
    if (address_space_create(&receive_termination_process.address_space) != 0)
        return -91;
    uint64_t receive_buffer_physical = physical_page_alloc_user();
    uint64_t receive_length_physical = physical_page_alloc_user();
    if (!receive_buffer_physical || !receive_length_physical)
        return -92;
    if (address_space_map_user_page_owned(
            &receive_termination_process.address_space,
            PROSENJIT_USER_TEST_VA, receive_buffer_physical,
            PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0)
        return -93;
    if (address_space_map_user_page_owned(
            &receive_termination_process.address_space,
            PROSENJIT_USER_STACK_VA, receive_length_physical,
            PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0)
        return -94;
    if (ipc_channel_init(&receive_termination_channel) != PROSENJIT_IPC_OK)
        return -95;
    if (thread_init(&receive_termination_thread, &receive_termination_process,
                    UINT64_MAX - 3u,
                    (uint64_t)(uintptr_t)thread_kernel_selftest_entry) != 0)
        return -96;
    receive_termination_thread.state = PROS_THREAD_RUNNING;
    if (object_retain(&receive_termination_channel.object) != 0)
        return -97;
    if (ipc_channel_send(&receive_termination_channel,
                         receive_termination_message,
                         sizeof(receive_termination_message)) !=
        PROSENJIT_IPC_OK)
        return -98;
    if (ipc_channel_receive_reserve_for_thread(
            &receive_termination_channel, &receive_termination_thread,
            receive_termination_copy, sizeof(receive_termination_copy),
            &receive_termination_length, &receive_termination_token) !=
        PROSENJIT_IPC_OK || receive_termination_token == 0u)
        return -99;
    if (address_space_usercopy_pin(
            &receive_termination_process.address_space,
            PROSENJIT_USER_TEST_VA, sizeof(receive_termination_message), 1,
            &receive_termination_thread.ipc_receive_buffer_pin) != 0)
        return -100;
    if (address_space_usercopy_pin(
            &receive_termination_process.address_space,
            PROSENJIT_USER_STACK_VA, sizeof(receive_termination_length), 1,
            &receive_termination_thread.ipc_receive_length_pin) != 0)
        return -101;
    if (!ipc_channel_receive_reservation_valid_for_thread(
            &receive_termination_thread))
        return -102;
    if (receive_termination_channel.object.refcount != 2u)
        return -103;
    if (address_space_unmap_user_page(
            &receive_termination_process.address_space,
            PROSENJIT_USER_TEST_VA, 0) != -3)
        return -104;
    if (address_space_destroy(&receive_termination_process.address_space) != -4)
        return -105;
    /*
     * Teardown preflight must reject a token whose metadata no longer matches
     * the registered pinned range, without cancelling the reservation or
     * changing process/thread state. Restore the exact token and retry.
     */
    uint64_t saved_receive_pin_size =
        receive_termination_thread.ipc_receive_buffer_pin.size;
    receive_termination_thread.ipc_receive_buffer_pin.size = UINT64_MAX;
    if (thread_process_termination_preflight(
            &receive_termination_process) == 0 ||
        receive_termination_thread.state != PROS_THREAD_RUNNING ||
        receive_termination_channel.receive_reserved != 1u ||
        receive_termination_channel.object.refcount != 2u)
        return -106;
    receive_termination_thread.ipc_receive_buffer_pin.size =
        saved_receive_pin_size;
    if (thread_process_termination_preflight(
            &receive_termination_process) != 0)
        return -113;
    if (thread_terminate_process(&receive_termination_process) != 0)
        return -107;
    if (receive_termination_thread.state != PROS_THREAD_DEAD ||
        receive_termination_thread.ipc_receive_channel ||
        receive_termination_thread.ipc_receive_token != 0u ||
        receive_termination_thread.ipc_receive_buffer_pin.active != 0u ||
        receive_termination_thread.ipc_receive_buffer_pin.owner != 0 ||
        receive_termination_thread.ipc_receive_buffer_pin.next != 0 ||
        receive_termination_thread.ipc_receive_length_pin.active != 0u ||
        receive_termination_thread.ipc_receive_length_pin.owner != 0 ||
        receive_termination_thread.ipc_receive_length_pin.next != 0)
        return -108;
    if (receive_termination_channel.receive_reserved != 0u ||
        receive_termination_channel.object.refcount != 1u ||
        ipc_channel_count(&receive_termination_channel) != 1u)
        return -109;
    if (thread_reap_process(&receive_termination_process) != 0)
        return -110;
    if (receive_termination_thread.registry_next ||
        receive_termination_thread.kernel_stack_base)
        return -111;
    if (!address_space_can_destroy(
            &receive_termination_process.address_space))
        return -112;
    if (address_space_destroy(
            &receive_termination_process.address_space) != 0)
        return -113;
    if (ipc_channel_receive(&receive_termination_channel,
            receive_termination_copy, sizeof(receive_termination_copy),
            &receive_termination_length) != PROSENJIT_IPC_OK)
        return -114;
    if (receive_termination_length != sizeof(receive_termination_message) ||
        receive_termination_copy[0] != receive_termination_message[0] ||
        receive_termination_copy[1] != receive_termination_message[1])
        return -115;
    if (ipc_channel_destroy(&receive_termination_channel) !=
        PROSENJIT_IPC_OK)
        return -116;
    if (object_release_owner(&receive_termination_process.object) != 0 ||
        receive_termination_process.object.type != PROS_OBJECT_NONE ||
        receive_termination_process.object.refcount != 0u)
        return -117;

    probe.state = PROS_THREAD_DEAD;
    if (cpu_get_kernel_stack() ==
        (uint64_t)(uintptr_t)probe.kernel_stack_base + probe.kernel_stack_size)
        return -7;
    if (thread_reap_kernel(&probe) != 0 ||
        probe.registry_next || probe.kernel_stack_base ||
        probe.kernel_stack_size)
        return -8;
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
