#include <stddef.h>
#include <stdatomic.h>
#include "thread.h"
#include "ap_cpu_prepare.h"
#ifndef PROSENJIT_HOST_TEST
#include "segment_state.h"
#include "kernel_cpu.h"
#include "cpu_local.h"
#else
extern int cpu_set_kernel_stack(uint64_t stack_top);
#endif
#include "ipc.h"
#include "heap.h"
#include "memory.h"
#include "paging.h"
#include "ticket_lock.h"
#include "scheduler_cpu_admission.h"
#ifndef PROSENJIT_HOST_TEST
#include "smp_ipi.h"
#endif

#if !defined(PROSENJIT_HOST_TEST) && !defined(PROSENJIT_TEST_BOOT)
extern int kernel_native_init_admit_idle_aps(void);
#endif

static struct pros_thread *runq_head;
static struct pros_thread *runq_tail;
static struct pros_thread *thread_registry;
/* One-shot stack reaper claim and permanent bootstrap-process admission tombstone. */
static struct pros_process *thread_bootstrap_reap_process;
static struct pros_process *thread_bootstrap_retired_process;
/* Protects run-queue links/state transitions, not current-thread lifetime. */
static struct pros_ticket_lock thread_runq_lock = PROS_TICKET_LOCK_INITIALIZER;
/* Protects thread_registry links and the lifetime of records being traversed. */
static struct pros_ticket_lock thread_registry_lock = PROS_TICKET_LOCK_INITIALIZER;
static uint64_t thread_registry_lock_acquire(void)
{
    return pros_ticket_lock_acquire(&thread_registry_lock);
}
static void thread_registry_lock_release(uint64_t flags)
{
    pros_ticket_lock_release(&thread_registry_lock, flags);
}

/* Caller holds thread_registry_lock. */
static int thread_bootstrap_admission_closed_locked(
    const struct pros_process *process)
{
    return process &&
        __atomic_load_n(&thread_bootstrap_retired_process, __ATOMIC_ACQUIRE) ==
            process;
}
/* Used by the production bootstrap-stack park path before its definition. */
static int thread_pending_release_begin(struct pros_thread *thread);
static int thread_process_runnable(const struct pros_thread *thread);
static uint32_t thread_ineligible_state(const struct pros_thread *thread);
#ifndef PROSENJIT_HOST_TEST
static int thread_pending_acquire_matches_locked(
    const struct pros_thread *thread);
static int thread_pending_acquire_on_any_cpu_locked(
    const struct pros_thread *thread);
static void thread_pending_acquire_clear_locked(
    const struct pros_thread *thread);
#endif
#ifdef PROSENJIT_HOST_TEST
/* Host fixtures model one CPU; production reads the executing CPU-local slot. */
static struct pros_thread *host_current_thread;
static uint64_t host_pending_thread_release;
#endif
static struct pros_thread *thread_current_local(void)
{
#ifdef PROSENJIT_HOST_TEST
    return host_current_thread;
#else
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu)
        return 0;
    return (struct pros_thread *)(uintptr_t)
        __atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE);
#endif
}
static int thread_set_current_local(struct pros_thread *thread)
{
#ifdef PROSENJIT_HOST_TEST
    host_current_thread = thread;
    return 0;
#else
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu)
        return -1;
    __atomic_store_n(&cpu->current_thread, (uint64_t)(uintptr_t)thread,
                     __ATOMIC_RELEASE);
    return 0;
#endif
}
static int thread_is_current_on_any_cpu(const struct pros_thread *thread)
{
    if (!thread)
        return 0;
#ifdef PROSENJIT_HOST_TEST
    return thread_current_local() == thread;
#else
    struct pros_cpu_local_registry *registry = kernel_cpu_local_registry();
    if (!registry || registry->count == 0u ||
        registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS)
        return 1;
    for (uint32_t i = 0u; i < registry->count; ++i) {
        const struct pros_cpu_local *cpu = &registry->cpus[i];
        if (__atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE) ==
                (uint64_t)(uintptr_t)thread ||
            __atomic_load_n(&cpu->pending_thread_release, __ATOMIC_ACQUIRE) ==
                (uint64_t)(uintptr_t)thread ||
            __atomic_load_n(&cpu->pending_thread_acquire, __ATOMIC_ACQUIRE) ==
                (uint64_t)(uintptr_t)thread)
            return 1;
    }
    return 0;
#endif
}
static int thread_stack_active_on_any_cpu(const struct pros_thread *thread)
{
#ifdef PROSENJIT_HOST_TEST
    (void)thread;
    return 0;
#else
    struct pros_cpu_local_registry *registry = kernel_cpu_local_registry();
    uint64_t base, top;
    if (!thread || !thread->kernel_stack_base ||
        thread->kernel_stack_size == 0u)
        return 0;
    base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
    if (base > UINT64_MAX - thread->kernel_stack_size)
        return 1;
    top = base + thread->kernel_stack_size;
    if (!registry || registry->count == 0u ||
        registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS)
        return 1;
    for (uint32_t i = 0u; i < registry->count; ++i) {
        const struct pros_cpu_local *cpu = &registry->cpus[i];
        if (__atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE) ==
                (uint64_t)(uintptr_t)thread ||
            __atomic_load_n(&cpu->pending_thread_release, __ATOMIC_ACQUIRE) ==
                (uint64_t)(uintptr_t)thread ||
            __atomic_load_n(&cpu->pending_thread_acquire, __ATOMIC_ACQUIRE) ==
                (uint64_t)(uintptr_t)thread ||
            __atomic_load_n(&cpu->kernel_stack_top, __ATOMIC_ACQUIRE) == top)
            return 1;
    }
    return 0;
#endif
}
static int thread_process_current_on_any_cpu(
    const struct pros_process *process)
{
    int found = 0;
    uint64_t registry_flags;
    if (!process)
        return 0;
    /* A reaper cannot clear thread->process while this scan is in progress. */
    registry_flags = thread_registry_lock_acquire();
#ifdef PROSENJIT_HOST_TEST
    {
        struct pros_thread *current = thread_current_local();
        found = (current && current->process == process) ||
                process_current() == process;
    }
#else
    struct pros_cpu_local_registry *registry = kernel_cpu_local_registry();
    if (!registry || registry->count == 0u ||
        registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS) {
        found = 1;
    } else {
        for (uint32_t i = 0u; i < registry->count; ++i) {
            uint64_t raw = __atomic_load_n(&registry->cpus[i].current_thread,
                                           __ATOMIC_ACQUIRE);
            struct pros_thread *current =
                (struct pros_thread *)(uintptr_t)raw;
            uint64_t pending_raw = __atomic_load_n(
                &registry->cpus[i].pending_thread_acquire, __ATOMIC_ACQUIRE);
            struct pros_thread *pending =
                (struct pros_thread *)(uintptr_t)pending_raw;
            uint64_t current_process = __atomic_load_n(
                &registry->cpus[i].current_process, __ATOMIC_ACQUIRE);
            if ((current && current->process == process) ||
                (pending && pending->process == process) ||
                current_process == (uint64_t)(uintptr_t)process) {
                found = 1;
                break;
            }
        }
    }
#endif
    thread_registry_lock_release(registry_flags);
    return found;
}
static uint64_t thread_runq_lock_acquire(void)
{
    return pros_ticket_lock_acquire(&thread_runq_lock);
}
static void thread_runq_lock_release(uint64_t flags)
{
    pros_ticket_lock_release(&thread_runq_lock, flags);
}
static int thread_scheduler_cpu_execution_allowed(void)
{
#ifdef PROSENJIT_HOST_TEST
    return 1;
#else
    return pros_scheduler_cpu_admitted(kernel_cpu_current_local());
#endif
}

#ifdef PROSENJIT_HOST_TEST
static void thread_segment_state_fail_closed(void) { __builtin_trap(); }
static uint64_t thread_irq_save_disable(void) { return 0u; }
static void thread_irq_restore(uint64_t flags) { (void)flags; }
static int thread_set_kernel_stack(uint64_t top)
{
    return cpu_set_kernel_stack(top);
}
static void thread_clear_current_segment_state(void)
{
    thread_set_current_local(0);
}
static int thread_publish_current(struct pros_thread *next)
{
    thread_set_current_local(next);
    thread_current_local()->state = PROS_THREAD_RUNNING;
    return 0;
}
#else
static void thread_segment_state_fail_closed(void)
{
    for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
}

static uint64_t thread_irq_save_disable(void)
{
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

static void thread_irq_restore(uint64_t flags)
{
    if (flags & (1ULL << 9))
        __asm__ volatile ("sti" : : : "memory");
}

static int thread_set_kernel_stack(uint64_t top)
{
    return kernel_cpu_set_kernel_stack(top);
}

static void thread_clear_current_segment_state(void)
{
    uint64_t flags = thread_irq_save_disable();
    struct pros_thread *current = thread_current_local();
    /*
     * Keep the old execution stack unreapable until the bootstrap park has
     * physically moved RSP away and calls thread_finish_switch there.
     */
    if (current && thread_pending_release_begin(current) != 0)
        thread_segment_state_fail_closed();
    if (pros_segment_state_detach_current(current) !=
        PROS_SEGMENT_STATE_OK)
        thread_segment_state_fail_closed();
    /* The bootstrap stack and idle loop are kernel-address-space resources. */
    process_set_current(0);
    if (process_current() != 0)
        thread_segment_state_fail_closed();
    if (thread_set_current_local(0) != 0)
        thread_segment_state_fail_closed();
    thread_irq_restore(flags);
}

static int thread_publish_current(struct pros_thread *next)
{
    uint64_t flags = thread_irq_save_disable();
    uint64_t process_flags;
    uint64_t registry_flags;

    /*
     * Hold process admission before the thread registry lock. This is the
     * final serialization point with process_exit(): either this thread is
     * fully published before reaping starts, or it cannot become current.
     */
    if (process_thread_publish_begin(next->process, &process_flags) != 0) {
        thread_irq_restore(flags);
        return -1;
    }
    registry_flags = thread_registry_lock_acquire();

    if (!thread_pending_acquire_matches_locked(next) ||
        next->state != PROS_THREAD_READY ||
        !thread_process_runnable(next)) {
        thread_registry_lock_release(registry_flags);
        process_thread_publish_end(process_flags);
        thread_irq_restore(flags);
        return -1;
    }
    if (pros_segment_state_switch(thread_current_local(), next) !=
        PROS_SEGMENT_STATE_OK)
        thread_segment_state_fail_closed();
    if (thread_set_current_local(next) != 0)
        thread_segment_state_fail_closed();
    next->state = PROS_THREAD_RUNNING;
    thread_pending_acquire_clear_locked(next);
    thread_registry_lock_release(registry_flags);
    process_thread_publish_end(process_flags);
    thread_irq_restore(flags);
    return 0;
}
#endif

/*
 * Pin the outgoing thread until execution has physically left its old stack.
 * The per-CPU slot is published before the thread is placed on the global
 * run queue, and is cleared only from the destination/bootstrap stack.
 */
static int thread_pending_release_begin(struct pros_thread *thread)
{
    uint64_t expected = 0u;
    uint64_t value = (uint64_t)(uintptr_t)thread;
    if (!thread || value == 0u)
        return -1;
#ifdef PROSENJIT_HOST_TEST
    return __atomic_compare_exchange_n(&host_pending_thread_release,
                                       &expected, value, 0,
                                       __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)
               ? 0 : -1;
#else
    {
        struct pros_cpu_local *cpu = kernel_cpu_current_local();
        if (!cpu)
            return -1;
        return __atomic_compare_exchange_n(&cpu->pending_thread_release,
                                           &expected, value, 0,
                                           __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)
                   ? 0 : -1;
    }
#endif
}

static void thread_pending_release_cancel(struct pros_thread *thread)
{
    uint64_t expected = (uint64_t)(uintptr_t)thread;
    if (!thread || expected == 0u)
        thread_segment_state_fail_closed();
#ifdef PROSENJIT_HOST_TEST
    if (!__atomic_compare_exchange_n(&host_pending_thread_release, &expected,
                                    0u, 0, __ATOMIC_RELEASE,
                                    __ATOMIC_ACQUIRE))
        thread_segment_state_fail_closed();
#else
    {
        struct pros_cpu_local *cpu = kernel_cpu_current_local();
        if (!cpu ||
            !__atomic_compare_exchange_n(&cpu->pending_thread_release,
                                         &expected, 0u, 0, __ATOMIC_RELEASE,
                                         __ATOMIC_ACQUIRE))
            thread_segment_state_fail_closed();
    }
#endif
}

/* Assembly calls this only after RSP is on the selected thread/bootstrap stack. */
void thread_finish_switch(void)
{
#ifdef PROSENJIT_HOST_TEST
    uint64_t pending = __atomic_load_n(&host_pending_thread_release,
                                       __ATOMIC_ACQUIRE);
    if (pending != 0u) {
        if (pending == (uint64_t)(uintptr_t)thread_current_local())
            thread_segment_state_fail_closed();
        thread_pending_release_cancel(
            (struct pros_thread *)(uintptr_t)pending);
    }
#else
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    uint64_t pending;
    uint64_t current;
    if (!cpu)
        thread_segment_state_fail_closed();
    pending = __atomic_load_n(&cpu->pending_thread_release,
                              __ATOMIC_ACQUIRE);
    if (pending != 0u) {
        current = __atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE);
        if (current == pending)
            thread_segment_state_fail_closed();
        if (!__atomic_compare_exchange_n(&cpu->pending_thread_release,
                                         &pending, 0u, 0, __ATOMIC_RELEASE,
                                         __ATOMIC_ACQUIRE))
            thread_segment_state_fail_closed();
    }
#endif

    /*
     * This one-shot cleanup runs only after RSP is on the bootstrap stack and
     * the outgoing stack pin has been cleared. Reap all retired self-test
     * threads without tearing down their still-live parent process.
     */
#ifndef PROSENJIT_HOST_TEST
    struct pros_process *reap_process = 0;
    /*
     * The drain/reap operation may block while peers leave the retiring
     * process. Run it only from an idle bootstrap stack (no current thread or
     * process), never from a destination thread's stack in context_switch.asm.
     */
    if (!thread_current_local() && process_current() == 0)
        reap_process = __atomic_exchange_n(&thread_bootstrap_reap_process, 0,
                                           __ATOMIC_ACQ_REL);
    if (reap_process) {
        int quiesced = 0;

        /*
         * thread_terminate_process() removes queued tasks and marks every
         * owned thread DEAD, but unlike process_exit() it does not perform
         * the remote-CPU drain (the bootstrap parent remains alive because
         * it owns the newly admitted native /init child). Kick every online
         * peer and wait until no CPU/current/pending slot still references
         * this process before reclaiming any of its stacks.
         */
        (void)pros_smp_ipi_kick_online_cpus();
        for (uint32_t spins = 0u; spins < 100000000u; ++spins) {
            if (thread_process_reapable(reap_process)) {
                quiesced = 1;
                break;
            }
            if ((spins & 0x3FFFu) == 0u)
                (void)pros_smp_ipi_kick_online_cpus();
            __asm__ volatile ("pause" ::: "memory");
        }
        if (!quiesced || thread_reap_process(reap_process) != 0)
            thread_segment_state_fail_closed();

        /*
         * Native boot's APs are admitted only after every bootstrap/test
         * thread stack is reclaimed. The callback proves the BSP-pinned init
         * task is the sole runnable task before publishing any AP ONLINE.
         */
#if !defined(PROSENJIT_HOST_TEST) && !defined(PROSENJIT_TEST_BOOT)
        if (kernel_native_init_admit_idle_aps() < 0)
            thread_segment_state_fail_closed();
#endif
    }
#endif /* !PROSENJIT_HOST_TEST */
}

/*
 * The selected CPL3 frame can live in thread-owned storage, and a saved
 * kernel frame can occupy the top of its RSP0 stack. Run deferred-release C
 * only on the per-CPU bootstrap stack, which is reserved while a thread runs.
 */
uint64_t thread_switch_completion_stack_top(void)
{
#ifdef PROSENJIT_HOST_TEST
    return 0u;
#else
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    uint64_t top;
    if (!cpu)
        thread_segment_state_fail_closed();
    top = __atomic_load_n(&cpu->bootstrap_stack_top, __ATOMIC_ACQUIRE);
    if (top == 0u || (top & 0xFULL) != 0u)
        thread_segment_state_fail_closed();
    return top;
#endif
}

static volatile uint64_t user_user_handoff_count;
static struct pros_process *user_handoff_probe_process;
static volatile uint64_t *user_handoff_probe_counter;

/* Caller holds thread_registry_lock. */
static int thread_registry_contains_locked(const struct pros_thread *thread)
{
    if (!thread)
        return 0;
    for (struct pros_thread *it = thread_registry; it; it = it->registry_next)
        if (it == thread)
            return 1;
    return 0;
}

#ifndef PROSENJIT_HOST_TEST
/* Caller holds thread_registry_lock; the pending slot protects this record. */
static int thread_pending_acquire_matches_locked(
    const struct pros_thread *thread)
{
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    return cpu && thread_registry_contains_locked(thread) &&
        __atomic_load_n(&cpu->pending_thread_acquire, __ATOMIC_ACQUIRE) ==
            (uint64_t)(uintptr_t)thread;
}

static int thread_pending_acquire_on_any_cpu_locked(
    const struct pros_thread *thread)
{
    struct pros_cpu_local_registry *registry = kernel_cpu_local_registry();
    if (!thread || !registry || registry->count == 0u ||
        registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS)
        return 1;
    for (uint32_t i = 0u; i < registry->count; ++i) {
        if (__atomic_load_n(&registry->cpus[i].pending_thread_acquire,
                            __ATOMIC_ACQUIRE) ==
            (uint64_t)(uintptr_t)thread)
            return 1;
    }
    return 0;
}

static void thread_pending_acquire_clear_locked(
    const struct pros_thread *thread)
{
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    uint64_t expected = (uint64_t)(uintptr_t)thread;
    if (!cpu || expected == 0u ||
        !__atomic_compare_exchange_n(&cpu->pending_thread_acquire, &expected,
                                     0u, 0, __ATOMIC_RELEASE,
                                     __ATOMIC_ACQUIRE))
        thread_segment_state_fail_closed();
}
#else
static int thread_pending_acquire_on_any_cpu_locked(
    const struct pros_thread *thread)
{
    (void)thread;
    return 0;
}
#endif

extern uint64_t cpu_get_kernel_stack(void);

static uint64_t thread_active_kernel_stack_top(void)
{
#ifdef PROSENJIT_HOST_TEST
    /* Host fixtures model a single legacy TSS. */
    return cpu_get_kernel_stack();
#else
    return kernel_cpu_current_kernel_stack_top();
#endif
}
extern char stack_top[];

#define PROS_THREAD_STACK_ARENA_BASE 0xFFFF800800000000ULL
#define PROS_THREAD_STACK_SLOT_PAGES 6ULL
#define PROS_THREAD_STACK_SLOT_COUNT 64u
#define PROS_THREAD_STACK_PAGE_COUNT 4u

/* Stack-slot reservation is serialized; paging and PMM work stay unlocked. */
static uint64_t thread_stack_slots[(PROS_THREAD_STACK_SLOT_COUNT + 63u) / 64u];
/* Slot metadata only; never hold across paging or PMM operations. */
static struct pros_ticket_lock thread_stack_slot_lock = PROS_TICKET_LOCK_INITIALIZER;
static uint32_t thread_stack_slot_reserve(void)
{
    uint64_t flags = pros_ticket_lock_acquire(&thread_stack_slot_lock);
    uint32_t slot = PROS_THREAD_STACK_SLOT_COUNT;
    for (uint32_t i = 0; i < PROS_THREAD_STACK_SLOT_COUNT; ++i) {
        uint64_t mask = 1ULL << (i & 63u);
        if (!(thread_stack_slots[i >> 6] & mask)) {
            thread_stack_slots[i >> 6] |= mask;
            slot = i;
            break;
        }
    }
    pros_ticket_lock_release(&thread_stack_slot_lock, flags);
    return slot;
}
static void thread_stack_slot_release(uint32_t slot)
{
    if (slot >= PROS_THREAD_STACK_SLOT_COUNT) return;
    uint64_t flags = pros_ticket_lock_acquire(&thread_stack_slot_lock);
    thread_stack_slots[slot >> 6] &= ~(1ULL << (slot & 63u));
    pros_ticket_lock_release(&thread_stack_slot_lock, flags);
}
static int thread_stack_slot_is_reserved(uint32_t slot)
{
    if (slot >= PROS_THREAD_STACK_SLOT_COUNT) return 0;
    uint64_t flags = pros_ticket_lock_acquire(&thread_stack_slot_lock);
    int reserved = !!(thread_stack_slots[slot >> 6] & (1ULL << (slot & 63u)));
    pros_ticket_lock_release(&thread_stack_slot_lock, flags);
    return reserved;
}
static int thread_kernel_stack_allocate(struct pros_thread *thread) {
    uint32_t slot = thread_stack_slot_reserve();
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
    thread->kernel_stack_unmapped_mask = 0u;
    thread->kernel_stack_tlb_ticket =
        (struct pros_tlb_shootdown_ticket){0};
    for (uint32_t i = 0; i < PROS_THREAD_STACK_PAGE_COUNT; ++i)
        thread->kernel_stack_pages[i] = pages[i];
    return 0;

rollback:
    /*
     * Publish every allocated frame into caller-owned cleanup state before
     * returning. Successfully mapped pages remain mapped; allocated pages
     * after the failed map are tagged as already-unmapped. The caller then
     * uses the same checked/TLB-safe release path as ordinary stack reaping.
     */
    thread->kernel_stack_base = (void *)(uintptr_t)stack_base;
    thread->kernel_stack_size = PROS_THREAD_KERNEL_STACK_SIZE;
    thread->kernel_stack_slot = slot;
    thread->kernel_stack_unmapped_mask = 0u;
    thread->kernel_stack_tlb_ticket =
        (struct pros_tlb_shootdown_ticket){0};
    for (uint32_t i = 0; i < PROS_THREAD_STACK_PAGE_COUNT; ++i) {
        thread->kernel_stack_pages[i] = pages[i];
        if (pages[i] && i >= mapped)
            thread->kernel_stack_unmapped_mask |= 1u << i;
    }
    return -1;
}

static int thread_kernel_stack_valid(const struct pros_thread *thread) {
    if (!thread || thread->kernel_stack_slot >= PROS_THREAD_STACK_SLOT_COUNT ||
        !thread->kernel_stack_base ||
        thread->kernel_stack_size != PROS_THREAD_KERNEL_STACK_SIZE)
        return 0;

    uint32_t slot = thread->kernel_stack_slot;
    if (!thread_stack_slot_is_reserved(slot))
        return 0;

    uint64_t slot_base = PROS_THREAD_STACK_ARENA_BASE +
                         (uint64_t)slot * PROS_THREAD_STACK_SLOT_PAGES *
                         PROSENJIT_PAGE_SIZE;
    uint64_t expected_base = slot_base + PROSENJIT_PAGE_SIZE;
    if ((uint64_t)(uintptr_t)thread->kernel_stack_base != expected_base ||
        paging_translate(slot_base) != 0u ||
        paging_translate(slot_base + 5u * PROSENJIT_PAGE_SIZE) != 0u)
        return 0;

    if ((thread->kernel_stack_unmapped_mask &
         ~((1u << PROS_THREAD_STACK_PAGE_COUNT) - 1u)) != 0u)
        return 0;
    for (uint32_t i = 0; i < PROS_THREAD_STACK_PAGE_COUNT; ++i) {
        uint64_t va = expected_base + (uint64_t)i * PROSENJIT_PAGE_SIZE;
        uint64_t physical = thread->kernel_stack_pages[i];
        uint64_t mapped = paging_translate(va);
        uint32_t bit = 1u << i;
        if (physical == 0u) {
            if (mapped != 0u ||
                (thread->kernel_stack_unmapped_mask & bit) != 0u)
                return 0;
            continue;
        }
        if (!physical_page_is_allocated(physical))
            return 0;
        if (thread->kernel_stack_unmapped_mask & bit) {
            if (mapped != 0u)
                return 0;
        } else if (mapped != physical) {
            return 0;
        }
    }
    if (thread->kernel_stack_tlb_ticket.magic != 0u) {
        uint64_t pending_va = thread->kernel_stack_tlb_ticket.virtual_address;
        if (thread->kernel_stack_tlb_ticket.magic !=
                PROS_TLB_SHOOTDOWN_TICKET_MAGIC ||
            pending_va < expected_base ||
            pending_va >= expected_base +
                PROS_THREAD_STACK_PAGE_COUNT * PROSENJIT_PAGE_SIZE ||
            ((pending_va - expected_base) & (PROSENJIT_PAGE_SIZE - 1u)) != 0u ||
            !(thread->kernel_stack_unmapped_mask &
              (1u << ((pending_va - expected_base) / PROSENJIT_PAGE_SIZE))))
            return 0;
    }
    return 1;
}

#ifndef PROSENJIT_HOST_TEST
#define THREAD_STACK_TLB_POLL_LIMIT 100000u
static int thread_stack_tlb_send_fixed_ipi(
    void *context, uint8_t destination_apic_id, uint8_t vector)
{
    const struct pros_apic_lapic_probe *probe = context;
    if (!probe || vector != PROS_APIC_VECTOR_TLB_SHOOTDOWN)
        return PROS_APIC_EUNSUPPORTED;
    return pros_apic_send_ipi(probe, destination_apic_id,
                              PROS_APIC_IPI_FIXED, vector, 1u, 0u);
}

static void thread_stack_tlb_pause(void *context)
{
    (void)context;
    __asm__ volatile ("pause" ::: "memory");
}

static void thread_stack_tlb_invalidate_local(void *context,
                                               uint64_t virtual_address)
{
    (void)context;
    __asm__ volatile ("invlpg (%0)" :
                      : "r"((void *)(uintptr_t)virtual_address) : "memory");
}

static int thread_stack_tlb_service_local_target(
    struct pros_cpu_local *current,
    struct pros_tlb_shootdown_ticket *ticket)
{
    uint32_t cpu_id;
    uint64_t bit, generation, acknowledged;
    int rc;
    if (!current || !ticket ||
        current->logical_id >= PROS_CPU_TOPOLOGY_MAX_CPUS)
        return PROS_TLB_SHOOTDOWN_ESTATE;
    cpu_id = current->logical_id;
    bit = 1ULL << cpu_id;
    if (!(ticket->pending_mask & bit))
        return PROS_TLB_SHOOTDOWN_OK;
    generation = ticket->generation[cpu_id];
    if (generation == 0u)
        return PROS_TLB_SHOOTDOWN_ESTATE;
    acknowledged = __atomic_load_n(&current->tlb_ipi_ack_generation,
                                   __ATOMIC_ACQUIRE);
    if (acknowledged == generation)
        return PROS_TLB_SHOOTDOWN_OK;
    if (__atomic_load_n(&current->tlb_ipi_request_generation,
                        __ATOMIC_ACQUIRE) != generation)
        return PROS_TLB_SHOOTDOWN_ESTATE;
    rc = pros_cpu_local_tlb_request_handle(
        current, thread_stack_tlb_invalidate_local, 0);
    if (rc != PROS_CPU_LOCAL_OK &&
        __atomic_load_n(&current->tlb_ipi_ack_generation,
                        __ATOMIC_ACQUIRE) != generation)
        return PROS_TLB_SHOOTDOWN_ESTATE;
    return __atomic_load_n(&current->tlb_ipi_ack_generation,
                           __ATOMIC_ACQUIRE) == generation
        ? PROS_TLB_SHOOTDOWN_OK : PROS_TLB_SHOOTDOWN_ESTATE;
}
#endif

#if defined(PROSENJIT_TEST_BOOT)
static volatile uint32_t thread_test_stack_tlb_wait_fail;
void thread_test_fail_next_stack_tlb_wait(void)
{
    __atomic_store_n(&thread_test_stack_tlb_wait_fail, 1u, __ATOMIC_RELEASE);
}
static int thread_test_stack_tlb_wait_should_fail(void)
{
    return __atomic_exchange_n(&thread_test_stack_tlb_wait_fail, 0u,
                               __ATOMIC_ACQ_REL) != 0u;
}
#else
static int thread_test_stack_tlb_wait_should_fail(void)
{
    return 0;
}
#endif

static int thread_kernel_stack_tlb_progress(
    struct pros_thread *thread, uint64_t virtual_address)
{
#ifdef PROSENJIT_HOST_TEST
    (void)thread;
    (void)virtual_address;
    return 0; /* Host fixtures model one CPU and have no remote TLBs. */
#else
    struct pros_cpu_local *current = kernel_cpu_current_local();
    struct pros_cpu_local_registry *registry = kernel_cpu_local_registry();
    const struct pros_apic_lapic_probe *probe = kernel_cpu_lapic_probe();
    struct pros_tlb_shootdown_ticket *ticket;
    struct pros_tlb_shootdown_ops ops;
    uint64_t active_mask;
    uint32_t initiator;
    int start_rc = PROS_TLB_SHOOTDOWN_ESTATE;
    int wait_rc;
    uint64_t irq_flags;

    if (!thread || !current || !registry ||
        registry->count == 0u ||
        registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS ||
        current->logical_id >= registry->count ||
        __atomic_load_n(&current->online, __ATOMIC_ACQUIRE) != 1u)
        return -1;
    ticket = &thread->kernel_stack_tlb_ticket;
    if (ticket->magic == 0u) {
        active_mask = 0u;
        for (uint32_t i = 0u; i < registry->count; ++i) {
            struct pros_cpu_local *cpu = &registry->cpus[i];
            if (__atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 1u)
                continue;
            /* The initiator performs its own INVLPG; every remote target must
             * already be able to receive and retire the dedicated IPI vector. */
            if (i != current->logical_id &&
                __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 1u)
                return -1;
            active_mask |= 1ULL << i;
        }
        initiator = current->logical_id;
        if (!(active_mask & (1ULL << initiator)))
            return -1;
        *ticket = (struct pros_tlb_shootdown_ticket){0};
    } else {
        if (ticket->magic != PROS_TLB_SHOOTDOWN_TICKET_MAGIC ||
            ticket->virtual_address != virtual_address ||
            ticket->initiator_cpu_id >= registry->count)
            return -1;
        initiator = ticket->initiator_cpu_id;
        active_mask = ticket->target_mask | (1ULL << initiator);
        if (current->logical_id != initiator &&
            __atomic_load_n(&current->ipi_ready, __ATOMIC_ACQUIRE) != 1u)
            return -1;
    }

    for (uint32_t attempt = 0u; attempt < 4u; ++attempt) {
        start_rc = pros_tlb_shootdown_start(
            registry, active_mask, initiator, virtual_address, ticket);
        if (start_rc == PROS_TLB_SHOOTDOWN_OK)
            break;
        if (start_rc != PROS_TLB_SHOOTDOWN_EBUSY ||
            ticket->pending_mask == 0u)
            return -1;
        if (probe) {
            ops.context = (void *)probe;
            ops.send_fixed_ipi = thread_stack_tlb_send_fixed_ipi;
            ops.pause = thread_stack_tlb_pause;
            if (thread_stack_tlb_service_local_target(current, ticket) !=
                    PROS_TLB_SHOOTDOWN_OK)
                return -1;
            irq_flags = thread_irq_save_disable();
            wait_rc = pros_tlb_shootdown_wait(
                registry, ticket, &ops, THREAD_STACK_TLB_POLL_LIMIT);
            thread_irq_restore(irq_flags);
            if (wait_rc == PROS_TLB_SHOOTDOWN_ETIMEOUT ||
                wait_rc == PROS_TLB_SHOOTDOWN_ETRANSPORT ||
                wait_rc == PROS_TLB_SHOOTDOWN_ESTATE ||
                ticket->pending_mask != 0u)
                return -1;
        } else {
            return -1;
        }
    }
    if (start_rc != PROS_TLB_SHOOTDOWN_OK)
        return -1;
    /*
     * N-17: after PTE detach and publication of the remote generations, inject
     * a one-shot retryable wait failure. Keep the exact ticket and frame-owned
     * thread record intact so the next reaper resumes those same generations.
     */
    if (ticket->pending_mask != 0u &&
        thread_test_stack_tlb_wait_should_fail())
        return -1;
    if (ticket->pending_mask == 0u) {
        *ticket = (struct pros_tlb_shootdown_ticket){0};
        return 0;
    }
    if (!probe)
        return -1;
    ops.context = (void *)probe;
    ops.send_fixed_ipi = thread_stack_tlb_send_fixed_ipi;
    ops.pause = thread_stack_tlb_pause;
    if (thread_stack_tlb_service_local_target(current, ticket) !=
            PROS_TLB_SHOOTDOWN_OK)
        return -1;
    irq_flags = thread_irq_save_disable();
    wait_rc = pros_tlb_shootdown_wait(
        registry, ticket, &ops, THREAD_STACK_TLB_POLL_LIMIT);
    thread_irq_restore(irq_flags);
    if (wait_rc != PROS_TLB_SHOOTDOWN_OK || ticket->pending_mask != 0u)
        return -1;
    *ticket = (struct pros_tlb_shootdown_ticket){0};
    return 0;
#endif
}

#if defined(PROSENJIT_TEST_BOOT)
static volatile uint32_t thread_test_stack_unmap_fail_page = UINT32_MAX;
static void thread_test_fail_stack_unmap_once(uint32_t page_index)
{
    __atomic_store_n(&thread_test_stack_unmap_fail_page, page_index,
                     __ATOMIC_RELEASE);
}
static int thread_test_stack_unmap_should_fail(uint32_t page_index)
{
    uint32_t expected = page_index;
    return __atomic_compare_exchange_n(
        &thread_test_stack_unmap_fail_page, &expected, UINT32_MAX, 0,
        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
#else
static int thread_test_stack_unmap_should_fail(uint32_t page_index)
{
    (void)page_index;
    return 0;
}
#endif

static int thread_kernel_stack_release(struct pros_thread *thread) {
    if (!thread_kernel_stack_valid(thread)) return -1;
    uint32_t slot = thread->kernel_stack_slot;
    uint64_t stack_base = (uint64_t)(uintptr_t)thread->kernel_stack_base;

    for (uint32_t i = 0; i < PROS_THREAD_STACK_PAGE_COUNT; ++i) {
        uint64_t va = stack_base + (uint64_t)i * PROSENJIT_PAGE_SIZE;
        uint64_t physical = thread->kernel_stack_pages[i];
        uint32_t bit = 1u << i;
        uint64_t mapped;
        if (physical == 0u) {
            if (paging_translate(va) != 0u)
                return -1;
            continue;
        }
        if (!physical_page_is_allocated(physical))
            return -1;
        mapped = paging_translate(va);
        if (!(thread->kernel_stack_unmapped_mask & bit)) {
            if (mapped == physical) {
                if (thread_test_stack_unmap_should_fail(i) ||
                    paging_unmap_page_checked(va) != 0)
                    return -1;
            } else if (mapped != 0u) {
                return -1;
            }
            __atomic_fetch_or(&thread->kernel_stack_unmapped_mask, bit,
                              __ATOMIC_RELEASE);
        } else if (mapped != 0u) {
            return -1;
        }

        if (thread_kernel_stack_tlb_progress(thread, va) != 0)
            return -1;
        if (physical_page_free_checked(physical) != 0)
            return -1;
        thread->kernel_stack_pages[i] = 0u;
        __atomic_fetch_and(&thread->kernel_stack_unmapped_mask, ~bit,
                           __ATOMIC_RELEASE);
        thread->kernel_stack_tlb_ticket =
            (struct pros_tlb_shootdown_ticket){0};
    }

    thread_stack_slot_release(slot);
    thread->kernel_stack_base = 0;
    thread->kernel_stack_size = 0;
    thread->kernel_stack_slot = PROS_THREAD_STACK_SLOT_COUNT;
    thread->kernel_stack_unmapped_mask = 0u;
    thread->kernel_stack_tlb_ticket =
        (struct pros_tlb_shootdown_ticket){0};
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

    return kernel_cpu_set_kernel_stack(top);
}

static uint64_t thread_current_bootstrap_stack_top(void)
{
#ifdef PROSENJIT_HOST_TEST
    uint64_t top = (uint64_t)(uintptr_t)stack_top;
#else
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    uint64_t top;
    if (!cpu)
        thread_segment_state_fail_closed();
    top = __atomic_load_n(&cpu->bootstrap_stack_top, __ATOMIC_ACQUIRE);
#endif
    if (!pros_ap_cpu_bootstrap_stack_top_valid(top))
        thread_segment_state_fail_closed();
    return top;
}

static int thread_activate_bootstrap_stack(void) {
    uint64_t top = thread_current_bootstrap_stack_top();
    return thread_set_kernel_stack(top);
}

/*
 * Cancel a queued waiter or release a channel pin retained by a receiver
 * that has already been woken but has not retried IPC receive yet.
 */
static void thread_cancel_ipc_wait(struct pros_thread *thread)
{
    struct pros_object *blocked_object;
    if (!thread) return;
    blocked_object = __atomic_load_n(&thread->blocked_object, __ATOMIC_ACQUIRE);
    if (blocked_object &&
        __atomic_load_n(&blocked_object->type, __ATOMIC_ACQUIRE) ==
            PROS_OBJECT_IPC) {
        (void)ipc_channel_cancel_waiter(
            (struct pros_ipc_channel *)blocked_object, thread);
    } else if (thread->wait_channel) {
        (void)ipc_channel_cancel_waiter(
            (struct pros_ipc_channel *)thread->wait_channel, thread);
    }
    thread->wait_channel = 0;
}

static void thread_activate_bootstrap_stack_or_halt(void)
{
    if (thread_activate_bootstrap_stack() != 0)
        thread_segment_state_fail_closed();
}

static __attribute__((noreturn)) void thread_park_on_bootstrap_stack(void)
{
    uint64_t top = thread_current_bootstrap_stack_top();
    thread_activate_bootstrap_stack_or_halt();
#ifdef PROSENJIT_HOST_TEST
    (void)top;
    __builtin_trap();
#else
    __asm__ volatile (
        "movq %0, %%rsp\n"
        "andq $-16, %%rsp\n"
        "call thread_finish_switch\n"
        "sti\n"
        "1: hlt\n"
        "jmp 1b\n"
        : : "r"(top)
        : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10",
          "r11", "cc", "memory");
    __builtin_unreachable();
#endif
}

/*
 * Enter the interruptible scheduler idle loop from the boot CPU. The bootstrap
 * kernel_main thread is a test/bootstrap context, not a production task: retire
 * it before clearing the CPU-local current-thread publication. The first timer
 * interrupt then schedules a queued thread from a NULL predecessor state.
 */
__attribute__((noreturn)) void thread_scheduler_idle(void)
{
    struct pros_thread *current;
    struct pros_process *retire_process;

    if (!thread_scheduler_cpu_execution_allowed())
        thread_segment_state_fail_closed();

    (void)thread_irq_save_disable();
    current = thread_current_local();
    if (!current || current->state != PROS_THREAD_RUNNING ||
        current->owner_kind != PROS_THREAD_OWNER_PROCESS ||
        !current->process)
        thread_segment_state_fail_closed();

    /*
     * Production boot follows a kernel self-test phase. Retire and reclaim
     * every bootstrap/test thread belonging to that process, not merely the
     * currently executing one, so no embedded worker can run after /init.
     */
    retire_process = current->process;
    {
        uint64_t registry_flags = thread_registry_lock_acquire();
        if (__atomic_load_n(&thread_bootstrap_retired_process,
                            __ATOMIC_ACQUIRE) != NULL)
            thread_segment_state_fail_closed();
        /* Serialize this permanent admission fence with thread_initialize(). */
        __atomic_store_n(&thread_bootstrap_retired_process, retire_process,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&thread_bootstrap_reap_process, retire_process,
                         __ATOMIC_RELEASE);
        thread_registry_lock_release(registry_flags);
    }
    if (thread_terminate_process(retire_process) != 0)
        thread_segment_state_fail_closed();

    /* thread_terminate_process parks when it retires the current thread. */
    thread_segment_state_fail_closed();
    __builtin_unreachable();
}

static void thread_restore_kernel_stack(const struct pros_thread *thread) {
    if (thread) {
        if (thread_activate_kernel_stack(thread) != 0)
            thread_segment_state_fail_closed();
        return;
    }
    if (thread_activate_bootstrap_stack() != 0)
        thread_segment_state_fail_closed();
}

/* Caller holds thread_runq_lock. */
static int thread_is_queued_locked(const struct pros_thread *thread)
{
    return thread && (thread == runq_head || thread->next || thread->prev);
}
int thread_is_queued(const struct pros_thread *thread)
{
    uint64_t flags = thread_runq_lock_acquire();
    int queued = thread_is_queued_locked(thread);
    thread_runq_lock_release(flags);
    return queued;
}
static int thread_remove_queued(struct pros_thread *thread)
{
    if (!thread) return -1;
    uint64_t flags = thread_runq_lock_acquire();
    struct pros_thread *it = runq_head;
    while (it && it != thread) it = it->next;
    if (!it) {
        thread_runq_lock_release(flags);
        return -1;
    }
    if (it->prev) it->prev->next = it->next;
    else runq_head = it->next;
    if (it->next) it->next->prev = it->prev;
    else runq_tail = it->prev;
    it->next = 0;
    it->prev = 0;
    thread_runq_lock_release(flags);
    return 0;
}

static int thread_process_runnable(const struct pros_thread *thread) {
    if (!thread) return 0;
    if (thread->owner_kind == PROS_THREAD_OWNER_KERNEL)
        return thread->process == 0;
    if (thread->owner_kind != PROS_THREAD_OWNER_PROCESS || !thread->process)
        return 0;

    const struct pros_process *process = thread->process;
    uint32_t state = process_state(process);
    uint8_t exec_state = process_exec_state(process);

    /* Reaping closes scheduler admission before another CPU can pick a
     * process-owned thread, even while the process state remains RUNNING.
     * POISONED is terminal: incomplete executable rollback must never leave
     * an already-queued process thread eligible for CPL3 execution. */
    /*
     * Only EMPTY (ordinary setup) and SPENT (the already-published one-shot
     * image) are scheduler-admissible. Every in-flight, unauthorized,
     * poisoned, and unknown lifecycle state fails closed.
     */
    if (__atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE) != 0u ||
        atomic_load_explicit(&process->quarantined,
                             memory_order_acquire) != 0u ||
        (exec_state != PROS_EXEC_EMPTY && exec_state != PROS_EXEC_SPENT) ||
        (state != PROS_PROCESS_READY && state != PROS_PROCESS_RUNNING))
        return 0;
    return 1;
}

/*
 * The syscall IRET path must use the same fail-closed predicate as every
 * scheduler selection. A quarantined or poisoned current user process may
 * not return to CPL3 merely because the syscall itself returned normally.
 */
int thread_current_user_return_allowed(void)
{
    struct pros_thread *current = thread_current_local();
    return current &&
           current->owner_kind == PROS_THREAD_OWNER_PROCESS &&
           current->process &&
           __atomic_load_n(&current->state, __ATOMIC_ACQUIRE) ==
               PROS_THREAD_RUNNING &&
           thread_process_runnable(current);
}

/*
 * The syscall assembly invokes this after scheduling and before restoring a
 * selected CPL3 frame. A failed/aborted switch must never fall through to the
 * old quarantined frame merely because the selector returned a non-NULL frame.
 */
void thread_park_current_if_user_return_denied(void)
{
    struct pros_thread *current = thread_current_local();
    if (thread_current_user_return_allowed())
        return;
    if (current && current->state == PROS_THREAD_RUNNING)
        current->state = thread_ineligible_state(current);
    thread_clear_current_segment_state();
    thread_park_on_bootstrap_stack();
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
    uint8_t exec_state = process_exec_state(thread->process);
    if ((exec_state != PROS_EXEC_EMPTY && exec_state != PROS_EXEC_SPENT) ||
        state == PROS_PROCESS_DEAD || state == PROS_PROCESS_ZOMBIE)
        return PROS_THREAD_DEAD;
    return (atomic_load_explicit(&thread->process->quarantined,
                                 memory_order_acquire) != 0u ||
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
    /* Keep the dead thread's stack pinned until the bootstrap handoff. */
    (void)thread_irq_save_disable();
    thread->state = PROS_THREAD_DEAD;
    thread_clear_current_segment_state();
    thread_park_on_bootstrap_stack();
}
extern void thread_start_trampoline(void);

int thread_manager_init(void) {
    if (!thread_scheduler_cpu_execution_allowed()) return -1;
    {
        uint64_t flags = thread_runq_lock_acquire();
        runq_head = 0;
        runq_tail = 0;
        thread_runq_lock_release(flags);
    }
    if (thread_set_current_local(0) != 0) return -1;
    {
        uint64_t flags = thread_registry_lock_acquire();
        thread_registry = 0;
        __atomic_store_n(&thread_bootstrap_reap_process, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&thread_bootstrap_retired_process, 0, __ATOMIC_RELEASE);
        thread_registry_lock_release(flags);
    }
    user_user_handoff_count = 0u;
    __atomic_store_n(&user_handoff_probe_process, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&user_handoff_probe_counter, 0, __ATOMIC_RELAXED);
    uint64_t flags = pros_ticket_lock_acquire(&thread_stack_slot_lock);
    for (uint32_t i = 0; i < (PROS_THREAD_STACK_SLOT_COUNT + 63u) / 64u; ++i)
        thread_stack_slots[i] = 0u;
    pros_ticket_lock_release(&thread_stack_slot_lock, flags);
    return 0;
}

static int thread_initialize(struct pros_thread *thread,
                              struct pros_process *process,
                              uint32_t owner_kind,
                              uint64_t tid, uint64_t entry,
                              int user_publication)
{
    uint64_t attach_flags = 0u;
    int process_reference = 0;
    int stack_allocated = 0;
    int attach_locked = 0;
    int duplicate = 0;
    uint64_t registry_flags;

    if (!thread_scheduler_cpu_execution_allowed()) return -1;
    if (!thread || tid == 0u || entry == 0u ||
        (owner_kind != PROS_THREAD_OWNER_PROCESS &&
         owner_kind != PROS_THREAD_OWNER_KERNEL) ||
        (owner_kind == PROS_THREAD_OWNER_PROCESS && !process) ||
        (owner_kind == PROS_THREAD_OWNER_KERNEL && process))
        return -1;

    /*
     * Pin a registered process before inspecting its state or allocating a
     * stack. Reap may start after this point, but it cannot free the process;
     * the commit gate below will reject publication if reaping won the race.
     */
    if (process) {
        int attach_rc = user_publication
            ? process_thread_attach_begin_user(process)
            : process_thread_attach_begin(process);
        if (attach_rc != 0)
            return -1;
        process_reference = 1;
    }

    registry_flags = thread_registry_lock_acquire();
    /* The bootstrap parent remains alive for native /init, but must not
     * admit new self-test threads after its retirement has started. */
    if (thread_bootstrap_admission_closed_locked(process))
        duplicate = 1;
    for (struct pros_thread *existing = thread_registry;
         existing && !duplicate; existing = existing->registry_next) {
        /* Registry nodes are embedded in caller-owned thread objects. */
        if (existing == thread ||
            (existing->tid == tid && existing->state != PROS_THREAD_DEAD)) {
            duplicate = 1;
            break;
        }
    }
    thread_registry_lock_release(registry_flags);
    if (duplicate)
        goto fail;

    if (thread_kernel_stack_allocate(thread) != 0) {
        if (thread->kernel_stack_base &&
            thread_kernel_stack_release(thread) != 0)
            thread_segment_state_fail_closed();
        goto fail;
    }
    stack_allocated = 1;

    uint64_t stack_top = (uint64_t)(uintptr_t)thread->kernel_stack_base +
                         thread->kernel_stack_size;
    thread->tid = tid;
    atomic_init(&thread->process, process);
    thread->owner_kind = owner_kind;
    pros_user_segment_state_init(&thread->user_segments);
    atomic_init(&thread->state, PROS_THREAD_NEW);
    thread->priority = 0;
    thread->cpu_affinity_mask = 0u;
    thread->entry = entry;
    thread->interrupt_frame = 0;
    thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    for (size_t i = 0; i < sizeof(thread->user_interrupt_frame_storage) /
                            sizeof(uint64_t); ++i)
        ((uint64_t *)&thread->user_interrupt_frame_storage)[i] = 0;
    atomic_init(&thread->wait_channel, NULL);
    thread->blocked_object = 0;
    thread->blocked_syscall = 0;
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
    *(--stack) = (uint64_t)(uintptr_t)thread_start_trampoline;
    *(--stack) = 0;
    *(--stack) = 0;
    *(--stack) = (uint64_t)(uintptr_t)thread;
    *(--stack) = 0;
    *(--stack) = 0;
    *(--stack) = 0;
    thread->context.rsp = (uint64_t)(uintptr_t)stack;
    thread->context.rip = entry;
    thread->context.rflags = 0x202;
    thread->next = 0;
    thread->prev = 0;

    /*
     * A user interrupt frame is part of the thread object before registry
     * insertion. PUBLISHING closes scheduler admission until the lifecycle
     * commit, but registry readers must never observe an incomplete CPL3 frame.
     */
    if (user_publication) {
        struct pros_interrupt_frame *frame =
            &thread->user_interrupt_frame_storage;
        *frame = (struct pros_interrupt_frame){0};
        frame->rip = entry;
        frame->cs = 0x1Bu;
        frame->rflags = 0x202u;
        frame->user_rsp = process->user_stack_top;
        frame->user_ss = 0x23u;
        thread->interrupt_frame = frame;
        thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    }

    /*
     * Process-owned publication is a two-phase transaction. The process gate
     * is held only for the final validation + registry insertion, never while
     * allocating or freeing the guarded stack pages.
     */
    if (process) {
        int attach_rc = user_publication
            ? process_thread_attach_lock_user(process, &attach_flags)
            : process_thread_attach_lock(process, &attach_flags);
        if (attach_rc != 0)
            goto fail;
        attach_locked = 1;
    }

    duplicate = 0;
    registry_flags = thread_registry_lock_acquire();
    /*
     * Recheck at the publication point. Retirement may have published its
     * tombstone while this thread was allocating its stack; a preflight-only
     * check would allow a late process-thread registration after quiescence.
     */
    if (thread_bootstrap_admission_closed_locked(process))
        duplicate = 1;
    for (struct pros_thread *existing = thread_registry;
         existing && !duplicate; existing = existing->registry_next) {
        if (existing == thread ||
            (existing->tid == tid && existing->state != PROS_THREAD_DEAD)) {
            duplicate = 1;
            break;
        }
    }
    if (!duplicate) {
        thread->registry_next = thread_registry;
        thread_registry = thread;
    }
    thread_registry_lock_release(registry_flags);
    if (duplicate)
        goto fail;
    if (attach_locked) {
        process_thread_attach_unlock(attach_flags);
        attach_locked = 0;
    }
    if (process_reference) {
        (void)object_release(&process->object);
        process_reference = 0;
    }
    return 0;

fail:
    if (attach_locked)
        process_thread_attach_unlock(attach_flags);
    if (stack_allocated)
        (void)thread_kernel_stack_release(thread);
    if (process_reference)
        (void)object_release(&process->object);
    return -1;
}

int thread_init(struct pros_thread *thread, struct pros_process *process,
                uint64_t tid, uint64_t entry) {
    return thread_initialize(thread, process, PROS_THREAD_OWNER_PROCESS,
                             tid, entry, 0);
}

int thread_init_user(struct pros_thread *thread, struct pros_process *process,
                     uint64_t tid)
{
    uint64_t entry_physical = 0u, entry_flags = 0u;
    uint64_t stack_physical = 0u, stack_flags = 0u;
    int rc = -1;

    /* Basic pointer checks precede the irreversible one-shot claim. */
    if (!thread || !process)
        return -1;
    if (process_exec_user_claim(process) != 0)
        return -1;
#if defined(PROSENJIT_TEST_BOOT)
    /* Pause after the real PUBLISHING claim so the BSP can race unload/exit. */
    kernel_exec_race_after_user_claim(process);
#endif

    /* Every failure after AUTHORIZED -> PUBLISHING consumes the authority. */
    if (process->user_entry == 0u || process->user_stack_top == 0u ||
        process->user_stack_top >= 0x0000800000000000ULL ||
        (process->user_stack_top & 0xFULL) != 0u)
        goto spent;

    if (address_space_translate_user(&process->address_space,
            process->user_entry, &entry_physical, &entry_flags) != 0 ||
        !(entry_flags & PROSENJIT_PAGE_USER) ||
        (entry_flags & (PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX)) != 0u)
        goto spent;

    if (address_space_translate_user(&process->address_space,
            process->user_stack_top - 1u, &stack_physical,
            &stack_flags) != 0 ||
        !(stack_flags & PROSENJIT_PAGE_USER) ||
        !(stack_flags & PROSENJIT_PAGE_WRITABLE) ||
        !(stack_flags & PROSENJIT_PAGE_NX) ||
        address_space_validate_user_range(&process->address_space,
            process->user_stack_top - 1u, 1u, 1) != 0)
        goto spent;

    if (thread_initialize(thread, process, PROS_THREAD_OWNER_PROCESS,
                          tid, process->user_entry, 1) != 0)
        goto spent;

    rc = 0;

spent:
    if (process_exec_user_finish(process) != 0)
        return -1;
    return rc;
}

int thread_init_kernel(struct pros_thread *thread, uint64_t tid,
                       uint64_t entry) {
    return thread_initialize(thread, 0, PROS_THREAD_OWNER_KERNEL, tid, entry, 0);
}

int thread_process_is_current(const struct pros_process *process) {
    if (!thread_scheduler_cpu_execution_allowed()) return 0;
    return thread_process_current_on_any_cpu(process);
}

int thread_process_has_live(const struct pros_process *process) {
    int live = 0;
    uint64_t registry_flags;
    /*
     * Return ERROR/UNKNOWN as -1, never as "no live thread". Destructive
     * unload/reap callers treat every nonzero result as a hard stop.
     */
    if (!thread_scheduler_cpu_execution_allowed() || !process)
        return -1;
    registry_flags = thread_registry_lock_acquire();
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process == process &&
            thread->state != PROS_THREAD_DEAD) {
            live = 1;
            break;
        }
    }
    thread_registry_lock_release(registry_flags);
    return live;
}

int thread_process_reapable(const struct pros_process *process) {
    uint64_t registry_flags;
    int reapable = 1;
    if (!thread_scheduler_cpu_execution_allowed() || !process ||
        thread_process_is_current(process))
        return 0;
    registry_flags = thread_registry_lock_acquire();
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process != process)
            continue;
        if (thread->state != PROS_THREAD_DEAD || thread->wait_channel ||
            __atomic_load_n(&thread->blocked_object, __ATOMIC_ACQUIRE) != 0 ||
            thread_is_queued(thread) ||
            thread_stack_active_on_any_cpu(thread)) {
            reapable = 0;
            break;
        }
    }
    thread_registry_lock_release(registry_flags);
    return reapable;
}

int thread_cpu_has_user_process_current(const struct pros_cpu_local *cpu)
{
#ifdef PROSENJIT_HOST_TEST
    (void)cpu;
    return 0;
#else
    uint64_t registry_flags;
    uint64_t thread_first, thread_second;
    uint64_t process_first, process_second;
    struct pros_thread *thread;
    struct pros_process *process;
    int valid = 0;

    if (!cpu)
        return 0;
    registry_flags = thread_registry_lock_acquire();
    thread_first = __atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE);
    process_first = __atomic_load_n(&cpu->current_process, __ATOMIC_ACQUIRE);
    if (thread_first == 0u || process_first == 0u ||
        __atomic_load_n(&cpu->pending_thread_acquire, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&cpu->pending_thread_release, __ATOMIC_ACQUIRE) != 0u)
        goto out;

    thread = (struct pros_thread *)(uintptr_t)thread_first;
    process = (struct pros_process *)(uintptr_t)process_first;
    if (!thread_registry_contains_locked(thread) ||
        thread->owner_kind != PROS_THREAD_OWNER_PROCESS ||
        atomic_load_explicit(&thread->process, memory_order_acquire) != process ||
        atomic_load_explicit(&thread->state, memory_order_acquire) !=
            PROS_THREAD_RUNNING ||
        __atomic_load_n(&thread->interrupt_frame_kind, __ATOMIC_ACQUIRE) !=
            PROS_INTERRUPT_FRAME_USER ||
        __atomic_load_n(&thread->interrupt_frame, __ATOMIC_ACQUIRE) !=
            &thread->user_interrupt_frame_storage)
        goto out;

    thread_second = __atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE);
    process_second = __atomic_load_n(&cpu->current_process, __ATOMIC_ACQUIRE);
    valid = thread_first == thread_second &&
            process_first == process_second &&
            __atomic_load_n(&cpu->pending_thread_acquire, __ATOMIC_ACQUIRE) == 0u &&
            __atomic_load_n(&cpu->pending_thread_release, __ATOMIC_ACQUIRE) == 0u;
out:
    thread_registry_lock_release(registry_flags);
    return valid;
#endif
}

int thread_terminate_process(struct pros_process *process) {
    if (!thread_scheduler_cpu_execution_allowed()) return -1;
    if (!process) return -1;
#ifndef PROSENJIT_HOST_TEST
    uint64_t entry_flags;
    __asm__ volatile ("pushfq; popq %0" : "=r"(entry_flags));
    if (entry_flags & (1ULL << 9))
        thread_segment_state_fail_closed();
#endif

    int terminated_current = 0;
    uint64_t registry_flags = thread_registry_lock_acquire();

    /*
     * Global lock order is registry -> run queue. The registry lock keeps
     * embedded nodes alive while the run-queue lock serializes queue/state
     * changes. IPC waiter cancellation runs only after the run-queue unlock.
     */
    uint64_t runq_flags = thread_runq_lock_acquire();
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
        if (thread->process != process)
            continue;
        if (thread == thread_current_local())
            terminated_current = 1;
        thread->state = PROS_THREAD_DEAD;
        thread->blocked_syscall = 0;
        thread->interrupt_frame = 0;
        thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
        thread->next = 0;
        thread->prev = 0;
    }
    thread_runq_lock_release(runq_flags);

    /* Cancel IPC pins without holding the run-queue lock. */
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process == process &&
            (thread->wait_channel ||
             __atomic_load_n(&thread->blocked_object, __ATOMIC_ACQUIRE) != 0))
            thread_cancel_ipc_wait(thread);
    }
    thread_registry_lock_release(registry_flags);

    /* No dead process thread may remain visible as the current thread. */
    if (terminated_current) {
        thread_clear_current_segment_state();
        /* The dead thread may be reaped only after RSP leaves its old stack. */
        thread_park_on_bootstrap_stack();
    }

    return 0;
}

static void thread_reinsert_reap_list(struct pros_thread *list)
{
    uint64_t registry_flags = thread_registry_lock_acquire();
    while (list) {
        struct pros_thread *next = list->registry_next;
        list->registry_next = thread_registry;
        thread_registry = list;
        list = next;
    }
    thread_registry_lock_release(registry_flags);
}

int thread_reap_process(struct pros_process *process)
{
    struct pros_thread *reap_list = 0;
    uint64_t registry_flags;
    uint64_t runq_flags;
    uint32_t previous_reap_state = PROS_PROCESS_REAP_IDLE;
    int valid = 1;
    if (!thread_scheduler_cpu_execution_allowed() || !process ||
        process_thread_reap_begin(process, &previous_reap_state) != 0)
        return -1;
    if (!thread_process_reapable(process)) {
        process_thread_reap_end(process, previous_reap_state);
        return -1;
    }

    uint64_t rsp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    uint64_t active_tss_stack = thread_active_kernel_stack_top();

    registry_flags = thread_registry_lock_acquire();
    runq_flags = thread_runq_lock_acquire();
    /* Revalidate under both admission locks before detaching registry nodes. */
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread->process != process)
            continue;
        uint64_t stack_base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
        if (thread->state != PROS_THREAD_DEAD || thread->wait_channel ||
            __atomic_load_n(&thread->blocked_object, __ATOMIC_ACQUIRE) != 0 ||
            thread_is_queued_locked(thread) ||
            thread_stack_active_on_any_cpu(thread)) {
            valid = 0;
            break;
        }
        if (thread->kernel_stack_base) {
            if (stack_base > UINT64_MAX - thread->kernel_stack_size) {
                valid = 0;
                break;
            }
            uint64_t stack_top = stack_base + thread->kernel_stack_size;
            if (active_tss_stack == stack_top ||
                (rsp >= stack_base && rsp < stack_top)) {
                valid = 0;
                break;
            }
        } else if (thread->kernel_stack_size != 0u ||
                   thread->kernel_stack_slot != PROS_THREAD_STACK_SLOT_COUNT ||
                   thread->kernel_stack_unmapped_mask != 0u ||
                   thread->kernel_stack_tlb_ticket.magic != 0u ||
                   thread->kernel_stack_pages[0] ||
                   thread->kernel_stack_pages[1] ||
                   thread->kernel_stack_pages[2] ||
                   thread->kernel_stack_pages[3]) {
            valid = 0;
            break;
        }
    }
    thread_runq_lock_release(runq_flags);
    if (!valid) {
        thread_registry_lock_release(registry_flags);
        process_thread_reap_end(process, previous_reap_state);
        return -1;
    }

    /*
     * Detach the dead records while holding only the registry lock. The
     * process reaping claim has closed new attach/publication; reclaim the
     * kernel stacks after dropping both registry locks, with ownership
     * retained in each detached record until every TLB ACK and PMM free passes.
     */
    struct pros_thread **link = &thread_registry;
    while (*link) {
        struct pros_thread *thread = *link;
        if (thread->process != process) {
            link = &thread->registry_next;
            continue;
        }
        *link = thread->registry_next;
        thread->registry_next = reap_list;
        reap_list = thread;
    }
    thread_registry_lock_release(registry_flags);

    for (struct pros_thread *thread = reap_list; thread;
         thread = thread->registry_next) {
        if (thread->kernel_stack_base &&
            thread_kernel_stack_release(thread) != 0) {
            thread_reinsert_reap_list(reap_list);
            process_thread_reap_end(process, previous_reap_state);
            return -1;
        }
    }

    while (reap_list) {
        struct pros_thread *thread = reap_list;
        reap_list = thread->registry_next;
        thread->registry_next = 0;
        thread->process = 0;
        thread->interrupt_frame = 0;
        thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
        thread->wait_channel = 0;
        thread->blocked_object = 0;
        thread->blocked_syscall = 0;
    }
    process_thread_reap_end(process, previous_reap_state);
    return 0;
}

int thread_reap_kernel(struct pros_thread *thread)
{
    uint64_t registry_flags;
    uint64_t runq_flags;
    uint64_t rsp;
    struct pros_thread **link;
    if (!thread_scheduler_cpu_execution_allowed() || !thread)
        return -1;

    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    if (!thread->kernel_stack_base ||
        (uint64_t)(uintptr_t)thread->kernel_stack_base >
            UINT64_MAX - thread->kernel_stack_size)
        return -1;
    uint64_t stack_base = (uint64_t)(uintptr_t)thread->kernel_stack_base;
    uint64_t stack_top = stack_base + thread->kernel_stack_size;
    if (thread_active_kernel_stack_top() == stack_top ||
        (rsp >= stack_base && rsp < stack_top))
        return -1;

    registry_flags = thread_registry_lock_acquire();
    runq_flags = thread_runq_lock_acquire();
    if (thread->owner_kind != PROS_THREAD_OWNER_KERNEL ||
        thread->process || thread_is_current_on_any_cpu(thread) ||
        thread->state != PROS_THREAD_DEAD || thread->wait_channel ||
        __atomic_load_n(&thread->blocked_object, __ATOMIC_ACQUIRE) != 0 ||
        thread_is_queued_locked(thread) ||
        thread_stack_active_on_any_cpu(thread)) {
        thread_runq_lock_release(runq_flags);
        thread_registry_lock_release(registry_flags);
        return -1;
    }

    link = &thread_registry;
    while (*link && *link != thread)
        link = &(*link)->registry_next;
    if (!*link) {
        thread_runq_lock_release(runq_flags);
        thread_registry_lock_release(registry_flags);
        return -1;
    }
    *link = thread->registry_next;
    thread->registry_next = 0;
    thread_runq_lock_release(runq_flags);
    thread_registry_lock_release(registry_flags);

    /* No registry lock is held while paging, remote TLB, or PMM work runs. */
    if (thread_kernel_stack_release(thread) != 0) {
        thread_reinsert_reap_list(thread);
        return -1;
    }

    thread->interrupt_frame = 0;
    thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    thread->wait_channel = 0;
    thread->blocked_object = 0;
    thread->blocked_syscall = 0;
    return 0;
}

int thread_set_state(struct pros_thread *thread, uint32_t state) {
    uint64_t registry_flags;
    uint64_t runq_flags;
    if (!thread_scheduler_cpu_execution_allowed()) return -1;
    if (!thread || state > PROS_THREAD_DEAD) return -1;

    /* A selected-but-unpublished candidate is owned by its scheduler CPU. */
    registry_flags = thread_registry_lock_acquire();
    if (thread_pending_acquire_on_any_cpu_locked(thread)) {
        thread_registry_lock_release(registry_flags);
        return -1;
    }
    runq_flags = thread_runq_lock_acquire();
    if (thread->state == PROS_THREAD_DEAD && state != PROS_THREAD_DEAD) {
        thread_runq_lock_release(runq_flags);
        thread_registry_lock_release(registry_flags);
        return -1;
    }
    if (state != thread->state && thread_is_queued_locked(thread)) {
        thread_runq_lock_release(runq_flags);
        thread_registry_lock_release(registry_flags);
        return -1;
    }
    thread->state = state;
    thread_runq_lock_release(runq_flags);
    thread_registry_lock_release(registry_flags);
    return 0;
}

uint32_t thread_state(const struct pros_thread *thread) {
    return thread ? thread->state : PROS_THREAD_DEAD;
}

/* Caller holds thread_runq_lock. */
static int thread_enqueue_locked(struct pros_thread *thread, int allow_blocked)
{
    if (!thread || thread->state == PROS_THREAD_DEAD ||
        (thread->state == PROS_THREAD_BLOCKED && !allow_blocked) ||
        !thread_process_runnable(thread) ||
        thread->next || thread->prev || runq_head == thread)
        return -1;
    thread->state = PROS_THREAD_READY;
    thread->next = 0;
    thread->prev = runq_tail;
    if (runq_tail) runq_tail->next = thread;
    else runq_head = thread;
    runq_tail = thread;
    return 0;
}
int thread_enqueue(struct pros_thread *thread) {
    uint64_t registry_flags;
    uint64_t runq_flags;
    int rc;
    if (!thread_scheduler_cpu_execution_allowed() || !thread)
        return -1;

    /* Prevent an external enqueue from duplicating an in-flight scheduler pick. */
    registry_flags = thread_registry_lock_acquire();
    if (thread_pending_acquire_on_any_cpu_locked(thread)) {
        thread_registry_lock_release(registry_flags);
        return -1;
    }
    runq_flags = thread_runq_lock_acquire();
    rc = thread_enqueue_locked(thread, 0);
    thread_runq_lock_release(runq_flags);
    thread_registry_lock_release(registry_flags);
    return rc;
}

/*
 * Publish a pinned bootstrap task at the head of the shared queue. The
 * registry->runqueue lock order and pending-acquire exclusion are identical
 * to thread_enqueue(); affinity is checked by each CPU during dequeue.
 */
int thread_enqueue_first(struct pros_thread *thread)
{
    uint64_t registry_flags;
    uint64_t runq_flags;
    int rc;

    if (!thread_scheduler_cpu_execution_allowed() || !thread ||
        thread->cpu_affinity_mask == 0u)
        return -1;

    registry_flags = thread_registry_lock_acquire();
    if (thread_pending_acquire_on_any_cpu_locked(thread)) {
        thread_registry_lock_release(registry_flags);
        return -1;
    }
    runq_flags = thread_runq_lock_acquire();
    rc = thread_enqueue_locked(thread, 0);
    if (rc == 0 && runq_head != thread) {
        if (thread->prev)
            thread->prev->next = thread->next;
        if (thread->next)
            thread->next->prev = thread->prev;
        if (runq_tail == thread)
            runq_tail = thread->prev;
        thread->prev = 0;
        thread->next = runq_head;
        runq_head->prev = thread;
        runq_head = thread;
    }
    thread_runq_lock_release(runq_flags);
    thread_registry_lock_release(registry_flags);
    return rc;
}
/* Caller holds thread_runq_lock. */
static struct pros_thread *thread_dequeue_locked(uint32_t logical_id)
{
    struct pros_thread *previous = 0;
    struct pros_thread *thread = runq_head;

    /* Never dequeue a thread still executing/on transition slots or pinned elsewhere. */
    while (thread && (thread_is_current_on_any_cpu(thread) ||
           !pros_scheduler_thread_cpu_allowed(thread->cpu_affinity_mask,
                                               logical_id))) {
        previous = thread;
        thread = thread->next;
    }
    if (!thread)
        return 0;
    if (previous)
        previous->next = thread->next;
    else
        runq_head = thread->next;
    if (thread->next)
        thread->next->prev = previous;
    else
        runq_tail = previous;
    thread->next = 0;
    thread->prev = 0;
    return thread;
}

struct pros_thread *thread_dequeue(void)
{
    struct pros_thread *thread;
    uint32_t logical_id = 0u;
    if (!thread_scheduler_cpu_execution_allowed()) return 0;
#ifndef PROSENJIT_HOST_TEST
    {
        struct pros_cpu_local *current = kernel_cpu_current_local();
        struct pros_cpu_local_registry *registry =
            kernel_cpu_local_registry();
        if (!current || !registry || registry->count == 0u ||
            registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS ||
            current->logical_id >= registry->count)
            return 0;
        logical_id = current->logical_id;
        /* This unpinned compatibility API is BSP/bootstrap-only. */
        for (uint32_t i = 0u; i < registry->count; ++i) {
            if (i != current->logical_id &&
                __atomic_load_n(&registry->cpus[i].online,
                                __ATOMIC_ACQUIRE) != 0u)
                return 0;
        }
    }
#endif
    uint64_t flags = thread_runq_lock_acquire();
    thread = thread_dequeue_locked(logical_id);
    thread_runq_lock_release(flags);
    return thread;
}

/*
 * Atomically remove and pin a scheduler candidate against concurrent process
 * termination/reaping. Lock order is registry -> runqueue, matching all
 * lifecycle/reaper paths. The BSP boot self-test uses raw thread_dequeue()
 * before AP admission; all production schedulers use this pinned path.
 */
static struct pros_thread *thread_dequeue_pinned(void)
{
#ifdef PROSENJIT_HOST_TEST
    return thread_dequeue();
#else
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    struct pros_thread *thread;
    uint64_t registry_flags;
    uint64_t runq_flags;
    if (!cpu)
        return 0;
    registry_flags = thread_registry_lock_acquire();
    if (__atomic_load_n(&cpu->pending_thread_acquire, __ATOMIC_ACQUIRE) != 0u) {
        thread_registry_lock_release(registry_flags);
        thread_segment_state_fail_closed();
    }
    runq_flags = thread_runq_lock_acquire();
    thread = thread_dequeue_locked(cpu->logical_id);
    if (thread) {
        if (!thread_registry_contains_locked(thread)) {
            thread_runq_lock_release(runq_flags);
            thread_registry_lock_release(registry_flags);
            thread_segment_state_fail_closed();
        }
        __atomic_store_n(&cpu->pending_thread_acquire,
                         (uint64_t)(uintptr_t)thread, __ATOMIC_RELEASE);
    }
    thread_runq_lock_release(runq_flags);
    thread_registry_lock_release(registry_flags);
    return thread;
#endif
}

/*
 * Cancel a candidate pin. On a recoverable switch failure, requeue only after
 * revalidating registry membership and process admission under the same lock
 * order used by termination/reaping. A dying candidate is left for its reaper.
 */
static void thread_pending_acquire_cancel(struct pros_thread *thread,
                                          int requeue)
{
#ifdef PROSENJIT_HOST_TEST
    (void)thread;
    (void)requeue;
#else
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    uint64_t registry_flags;
    if (!cpu || !thread)
        thread_segment_state_fail_closed();
    registry_flags = thread_registry_lock_acquire();
    if (!thread_pending_acquire_matches_locked(thread))
        thread_segment_state_fail_closed();

    if (requeue && thread->state != PROS_THREAD_DEAD &&
        thread->state != PROS_THREAD_BLOCKED) {
        uint64_t runq_flags;
        if (!thread_process_runnable(thread))
            thread->state = thread_ineligible_state(thread);
        if (thread->state != PROS_THREAD_DEAD &&
            thread->state != PROS_THREAD_BLOCKED) {
            runq_flags = thread_runq_lock_acquire();
            if (!thread_is_queued_locked(thread) &&
                thread_enqueue_locked(thread, 0) != 0) {
                thread_runq_lock_release(runq_flags);
                thread_segment_state_fail_closed();
            }
            thread_runq_lock_release(runq_flags);
        }
    }

    thread_pending_acquire_clear_locked(thread);
    thread_registry_lock_release(registry_flags);
#endif
}
struct pros_thread *thread_current(void) {
    if (!thread_scheduler_cpu_execution_allowed()) return 0;
    return thread_current_local();
}
static int thread_schedule_internal(int defer_release)
{
    if (!thread_scheduler_cpu_execution_allowed()) return -2;
    uint64_t irq_flags = thread_irq_save_disable();
    int result = -1;
    int pending_set = 0;
    struct pros_thread *next;
    struct pros_thread *prev = thread_current_local();

    for (;;) {
        next = thread_dequeue_pinned();
        if (!next) goto out;
        if (!thread_process_runnable(next)) {
            /* A blocked kernel worker remains wakeable; invalid owners die. */
            next->state = thread_ineligible_state(next);
        }
        if (next->state == PROS_THREAD_DEAD ||
            next->state == PROS_THREAD_BLOCKED) {
            thread_pending_acquire_cancel(next, 0);
            next = 0;
            continue;
        }
        break;
    }

    /*
     * Publish the outgoing execution pin before making the thread visible to
     * another CPU through the shared run queue.
     */
    if (defer_release && prev && prev != next) {
        if (thread_pending_release_begin(prev) != 0) {
            thread_pending_acquire_cancel(next, 1);
            goto out;
        }
        pending_set = 1;
    }

    if (prev && prev != next && prev->state == PROS_THREAD_RUNNING) {
        if (thread_enqueue(prev) != 0) {
            if (pending_set)
                thread_pending_release_cancel(prev);
            thread_pending_acquire_cancel(next, 1);
            goto out;
        }
    }

    if (thread_activate_kernel_stack(next) != 0) {
        if (pending_set)
            thread_pending_release_cancel(prev);
        if (prev && prev != next && prev->state == PROS_THREAD_READY &&
            thread_remove_queued(prev) == 0)
            prev->state = PROS_THREAD_RUNNING;
        thread_pending_acquire_cancel(next, 1);
        goto out;
    }

    process_set_current(next->process);
    if (process_current() != next->process) {
        if (pending_set)
            thread_pending_release_cancel(prev);
        thread_restore_kernel_stack(prev);
        if (prev && prev != next && prev->state == PROS_THREAD_READY &&
            thread_remove_queued(prev) == 0)
            prev->state = PROS_THREAD_RUNNING;
        thread_pending_acquire_cancel(next, 1);
        goto out;
    }

    if (thread_publish_current(next) != 0) {
        thread_pending_acquire_cancel(next, 0);
        /* The target process closed admission after CR3 publication. Leave it
         * without restoring an interrupted frame from the old process stack. */
        thread_clear_current_segment_state();
        thread_park_on_bootstrap_stack();
    }
    result = 0;
out:
    thread_irq_restore(irq_flags);
    return result;
}

int thread_schedule(void)
{
    /* Synchronous callers do not transfer RSP and therefore need no pin. */
    return thread_schedule_internal(0);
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

/*
 * Validate and inspect an in-flight interrupt-scheduler candidate while the
 * registry lock excludes concurrent termination/reaping. The pending-acquire
 * slot keeps the object and its saved frame storage alive after this snapshot;
 * process_set_current() is the final process-exit admission gate.
 */
static int thread_pending_interrupt_candidate_valid(
    struct pros_thread *thread)
{
    uint64_t registry_flags;
    int valid;
    if (!thread)
        return 0;
    registry_flags = thread_registry_lock_acquire();
#ifndef PROSENJIT_HOST_TEST
    if (!thread_pending_acquire_matches_locked(thread))
        thread_segment_state_fail_closed();
#endif
    if (!thread_process_runnable(thread))
        thread->state = thread_ineligible_state(thread);
    if (thread->state != PROS_THREAD_DEAD &&
        thread->state != PROS_THREAD_BLOCKED &&
        ((thread->interrupt_frame &&
          !thread_interrupt_frame_valid(
              thread->interrupt_frame,
              (enum pros_interrupt_frame_kind)thread->interrupt_frame_kind)) ||
         (!thread->interrupt_frame &&
          thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE))) {
        /* Never restore a stale/mistagged frame belonging to another ABI. */
        thread->interrupt_frame = 0;
        thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
        thread->blocked_syscall = 0;
        thread->state = PROS_THREAD_DEAD;
    }
    valid = thread->state != PROS_THREAD_DEAD &&
            thread->state != PROS_THREAD_BLOCKED;
    thread_registry_lock_release(registry_flags);
    return valid;
}

static struct pros_interrupt_frame *thread_schedule_interrupt_internal(
    struct pros_interrupt_frame *current_frame,
    enum pros_interrupt_frame_kind frame_kind, int defer_release) {
    struct pros_thread *prev;
    int pending_set = 0;
    if (!current_frame || !thread_scheduler_cpu_execution_allowed())
        return current_frame;
    prev = thread_current_local();

    /* The selector privilege level must agree with the entry stub's tag. */
    if (!thread_interrupt_frame_valid(current_frame, frame_kind)) {
        /*
         * Never IRET through a frame whose kind/selectors disagree. Returning
         * it unchanged would turn a failed validation into an unsafe resume.
         * Detach the thread, cancel any IPC waiter, and park on the bootstrap
         * privilege stack until another eligible thread can be scheduled.
         */
        if (prev) {
            if (prev->wait_channel ||
                __atomic_load_n(&prev->blocked_object, __ATOMIC_ACQUIRE) != 0)
                thread_cancel_ipc_wait(prev);
            prev->blocked_syscall = 0;
            __atomic_store_n(&prev->interrupt_frame, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&prev->interrupt_frame_kind, PROS_INTERRUPT_FRAME_NONE, __ATOMIC_RELEASE);
            prev->state = PROS_THREAD_DEAD;
        }
        thread_clear_current_segment_state();
        thread_park_on_bootstrap_stack();
    }

    /*
     * thread_current_local() is NULL only while the scheduler is parked in its
     * interruptible idle loop because no runnable thread existed. In that
     * case this frame belongs to the idle loop, not to a blocked thread.
     */
    if (prev) {
        /* Invalidate the old privilege tag before publishing this new frame. */
        __atomic_store_n(&prev->interrupt_frame_kind, PROS_INTERRUPT_FRAME_NONE,
                         __ATOMIC_RELEASE);
        struct pros_interrupt_frame *saved_frame =
            thread_capture_interrupt_frame(prev, current_frame, frame_kind);
        __atomic_store_n(&prev->interrupt_frame, saved_frame, __ATOMIC_RELEASE);
        if (!saved_frame) {
            if (prev->wait_channel ||
                __atomic_load_n(&prev->blocked_object, __ATOMIC_ACQUIRE) != 0)
                thread_cancel_ipc_wait(prev);
            prev->blocked_syscall = 0;
            __atomic_store_n(&prev->interrupt_frame, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&prev->interrupt_frame_kind,
                             PROS_INTERRUPT_FRAME_NONE, __ATOMIC_RELEASE);
            prev->state = PROS_THREAD_DEAD;
            thread_clear_current_segment_state();
            thread_park_on_bootstrap_stack();
        }
        __atomic_store_n(&prev->interrupt_frame_kind, (uint32_t)frame_kind,
                         __ATOMIC_RELEASE);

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
    for (;;) {
        next = thread_dequeue_pinned();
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
                thread_clear_current_segment_state();
                thread_park_on_bootstrap_stack();
            }
            return current_frame;
        }
        if (!thread_pending_interrupt_candidate_valid(next)) {
            thread_pending_acquire_cancel(next, 0);
            next = 0;
            continue;
        }
        break;
    }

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
    if (defer_release && prev && prev != next) {
        if (thread_pending_release_begin(prev) != 0) {
            thread_pending_acquire_cancel(next, 1);
            return current_frame;
        }
        pending_set = 1;
    }

    if (prev && prev->state == PROS_THREAD_RUNNING) {
        if (!thread_process_runnable(prev)) {
            prev->state = thread_ineligible_state(prev);
        } else if (thread_enqueue(prev) != 0) {
            if (pending_set)
                thread_pending_release_cancel(prev);
            thread_pending_acquire_cancel(next, 1);
            return current_frame;
        }
    }

    if (thread_activate_kernel_stack(next) != 0) {
        /* Reject a candidate whose supervisor stack cannot safely own RSP0. */
        if (prev && prev->state == PROS_THREAD_READY &&
            thread_remove_queued(prev) == 0)
            prev->state = PROS_THREAD_RUNNING;
        thread_pending_acquire_cancel(next, 1);
        if (thread_interrupt_should_park_after_switch_failure(prev)) {
            prev->state = thread_ineligible_state(prev);
            thread_clear_current_segment_state();
            thread_park_on_bootstrap_stack();
        }
        if (pending_set)
            thread_pending_release_cancel(prev);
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
        thread_pending_acquire_cancel(next, 1);

        /* Never iret back into a process that became blocked/quarantined while
         * running, even if switching to its replacement failed. Keep the CPU
         * in an interruptible idle loop; a later IRQ can retry scheduling. */
        if (thread_interrupt_should_park_after_switch_failure(prev)) {
            prev->state = thread_ineligible_state(prev);
            thread_clear_current_segment_state();
            thread_park_on_bootstrap_stack();
        }
        if (pending_set)
            thread_pending_release_cancel(prev);
        thread_restore_kernel_stack(prev);
        return current_frame;
    }

    if (thread_publish_current(next) != 0) {
        thread_pending_acquire_cancel(next, 0);
        if (pending_set)
            thread_pending_release_cancel(prev);
        /*
         * The process exit won the admission race after the CR3 switch. Drop
         * the candidate pin and park away from the outgoing stack; never IRET
         * into a process thread that was marked DEAD during this window.
         */
        thread_clear_current_segment_state();
        thread_park_on_bootstrap_stack();
    }

    if (prev && prev != next &&
        frame_kind == PROS_INTERRUPT_FRAME_USER &&
        next->interrupt_frame_kind == PROS_INTERRUPT_FRAME_USER &&
        prev->process && prev->process == next->process) {
        struct pros_process *probe_process = __atomic_load_n(
            &user_handoff_probe_process, __ATOMIC_ACQUIRE);
        (void)__atomic_add_fetch(&user_user_handoff_count, 1u,
                                 __ATOMIC_RELAXED);
        if (probe_process == prev->process) {
            volatile uint64_t *probe = __atomic_load_n(
                &user_handoff_probe_counter, __ATOMIC_ACQUIRE);
            if (probe)
                (void)__atomic_add_fetch(probe, 1u, __ATOMIC_RELEASE);
        }
    }

    if (next->interrupt_frame)
        return next->interrupt_frame;

    /* First interrupt-driven run: synthesize a CPL0 iret frame. */
    /*
     * A first-run kernel frame has only the 15-GPR prefix plus the
     * three-qword CPL0 IRET tail. Do not reserve the CPL3-only RSP/SS words:
     * IRETQ will not consume them for a ring-0 return.
     */
    const size_t kernel_frame_size =
        __builtin_offsetof(struct pros_interrupt_frame, user_rsp);
    struct pros_interrupt_frame *frame =
        (struct pros_interrupt_frame *)(uintptr_t)(next->context.rsp -
                                                   kernel_frame_size);
    frame->rax = frame->rbx = frame->rcx = frame->rdx = 0;
    frame->rsi = frame->rdi = frame->rbp = 0;
    frame->r8 = frame->r9 = frame->r10 = frame->r11 = 0;
    frame->r12 = (uint64_t)(uintptr_t)next;
    frame->r13 = frame->r14 = frame->r15 = 0;
    frame->rip = (uint64_t)(uintptr_t)thread_start_trampoline;
    frame->cs = 0x08;
    /*
     * Keep IF clear across IRET into the first-run trampoline. Its incoming
     * RSP is a synthetic frame position; the trampoline first installs the
     * owned stack top, then executes STI before entering C. This closes the
     * IRET-to-first-instruction interrupt window on an AP.
     */
    frame->rflags = 0x2u;
    next->interrupt_frame = frame;
    next->interrupt_frame_kind = PROS_INTERRUPT_FRAME_KERNEL;
    return frame;
}


struct pros_interrupt_frame *thread_schedule_interrupt(
    struct pros_interrupt_frame *current_frame,
    enum pros_interrupt_frame_kind frame_kind)
{
    /* Direct kernel self-tests model selection without switching RSP. */
    return thread_schedule_interrupt_internal(current_frame, frame_kind, 0);
}

struct pros_interrupt_frame *thread_schedule_interrupt_deferred(
    struct pros_interrupt_frame *current_frame,
    enum pros_interrupt_frame_kind frame_kind)
{
    /* IDT entry uses the deferred-release protocol before IRET stack switch. */
    return thread_schedule_interrupt_internal(current_frame, frame_kind, 1);
}
int thread_block(void *wait_channel) {
    if (!thread_scheduler_cpu_execution_allowed()) return -1;
    uint64_t flags = thread_runq_lock_acquire();
    struct pros_thread *current = thread_current_local();
    if (!current || !wait_channel ||
        current->state != PROS_THREAD_RUNNING) {
        thread_runq_lock_release(flags);
        return -1;
    }
    current->wait_channel = wait_channel;
    current->state = PROS_THREAD_BLOCKED;
    thread_runq_lock_release(flags);
    return 0;
}

int thread_wake(struct pros_thread *thread) {
    if (!thread_scheduler_cpu_execution_allowed()) return -1;
    uint64_t flags = thread_runq_lock_acquire();
    if (!thread || thread->state != PROS_THREAD_BLOCKED ||
        !thread_process_runnable(thread)) {
        thread_runq_lock_release(flags);
        return -1;
    }
    if (thread->blocked_syscall != 0 &&
        (thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
         !thread_interrupt_frame_valid(thread->interrupt_frame, PROS_INTERRUPT_FRAME_USER) ||
         thread->interrupt_frame->rip < 2u)) {
        thread_runq_lock_release(flags);
        return -1;
    }
    uint64_t blocked_syscall = thread->blocked_syscall;
    uint64_t original_rax = 0;
    uint64_t original_rip = 0;
    if (blocked_syscall != 0) {
        original_rax = thread->interrupt_frame->rax;
        original_rip = thread->interrupt_frame->rip;
        thread->interrupt_frame->rax = blocked_syscall;
        thread->interrupt_frame->rip = original_rip - 2u;
    }
    if (thread_enqueue_locked(thread, 1) != 0) {
        if (blocked_syscall != 0) {
            thread->interrupt_frame->rax = original_rax;
            thread->interrupt_frame->rip = original_rip;
        }
        thread_runq_lock_release(flags);
        return -1;
    }
    if (blocked_syscall != 0) thread->blocked_syscall = 0;
    thread->wait_channel = 0;
    thread_runq_lock_release(flags);
#ifndef PROSENJIT_HOST_TEST
    /*
     * The runnable item is visible before peers are notified. If an IPI send
     * is ambiguous, its per-CPU pending bit remains published for retry.
     */
    (void)pros_smp_ipi_kick_online_cpus();
#endif
    return 0;
}

static void thread_kernel_selftest_entry(void) { }

int thread_kernel_selftest(void) {
    static struct pros_thread probe;
    if (!thread_scheduler_cpu_execution_allowed()) return -1;
    if (probe.registry_next || probe.kernel_stack_base) return -1;
    if (thread_init_kernel(&probe, UINT64_MAX,
                           (uint64_t)(uintptr_t)thread_kernel_selftest_entry) != 0)
        return -2;
    if (probe.process || probe.owner_kind != PROS_THREAD_OWNER_KERNEL ||
        probe.state != PROS_THREAD_NEW ||
        !thread_kernel_stack_valid(&probe))
        return -3;

#if defined(PROSENJIT_TEST_BOOT)
    /*
     * N-17 regression: a stack-page unmap failure after one page has already
     * been safely invalidated/freed must retain the thread record and every
     * remaining frame. A later retry must finish without double-free.
     */
    {
        static struct pros_thread partial_probe;
        uint64_t stack_base, first_page, second_page;
        int registered = 0;
        uint64_t registry_flags;
        if (partial_probe.registry_next || partial_probe.kernel_stack_base ||
            thread_init_kernel(&partial_probe, UINT64_MAX - 12u,
                (uint64_t)(uintptr_t)thread_kernel_selftest_entry) != 0)
            return -15;
        stack_base = (uint64_t)(uintptr_t)partial_probe.kernel_stack_base;
        first_page = partial_probe.kernel_stack_pages[0];
        second_page = partial_probe.kernel_stack_pages[1];
        partial_probe.state = PROS_THREAD_DEAD;
        thread_test_fail_stack_unmap_once(1u);
        if (thread_reap_kernel(&partial_probe) == 0)
            return -16;
        registry_flags = thread_registry_lock_acquire();
        for (struct pros_thread *it = thread_registry; it;
             it = it->registry_next)
            if (it == &partial_probe) {
                registered = 1;
                break;
            }
        thread_registry_lock_release(registry_flags);
        if (!registered || !partial_probe.kernel_stack_base ||
            partial_probe.kernel_stack_pages[0] != 0u ||
            partial_probe.kernel_stack_pages[1] != second_page ||
            paging_translate(stack_base) != 0u ||
            paging_translate(stack_base + PROSENJIT_PAGE_SIZE) != second_page ||
            physical_page_is_allocated(first_page) ||
            !physical_page_is_allocated(second_page) ||
            partial_probe.kernel_stack_unmapped_mask != 0u ||
            partial_probe.kernel_stack_tlb_ticket.magic != 0u)
            return -17;
        if (thread_reap_kernel(&partial_probe) != 0 ||
            partial_probe.kernel_stack_base ||
            partial_probe.kernel_stack_size ||
            partial_probe.registry_next)
            return -18;
    }
#endif

    /*
     * The trusted native init path must win the BSP's first dequeue even when
     * ordinary bootstrap work is already queued. Exercise head insertion and
     * the affinity filter before any AP is admitted.
     */
    {
        static struct pros_thread first_probe;
        static struct pros_thread tail_probe;
        struct pros_cpu_local *cpu = kernel_cpu_current_local();
        struct pros_thread *first, *tail;
        if (!cpu || cpu->logical_id >= 64u ||
            first_probe.registry_next || first_probe.kernel_stack_base ||
            tail_probe.registry_next || tail_probe.kernel_stack_base)
            return -9;
        if (thread_init_kernel(&tail_probe, UINT64_MAX - 10u,
                (uint64_t)(uintptr_t)thread_kernel_selftest_entry) != 0 ||
            thread_init_kernel(&first_probe, UINT64_MAX - 11u,
                (uint64_t)(uintptr_t)thread_kernel_selftest_entry) != 0)
            return -9;
        first_probe.cpu_affinity_mask = 1ULL << cpu->logical_id;
        if (thread_enqueue(&tail_probe) != 0 ||
            thread_enqueue_first(&first_probe) != 0)
            return -9;
        first = thread_dequeue();
        tail = thread_dequeue();
        if (first != &first_probe || tail != &tail_probe ||
            thread_is_queued(&first_probe) || thread_is_queued(&tail_probe))
            return -9;
        first_probe.state = PROS_THREAD_DEAD;
        tail_probe.state = PROS_THREAD_DEAD;
        if (thread_reap_kernel(&first_probe) != 0 ||
            thread_reap_kernel(&tail_probe) != 0)
            return -9;
    }

    /* Reject owner/process mismatches before they can enter the run queue. */
    struct pros_process *saved_process = process_current();
    if (!saved_process) return -4;
    {
        uint64_t flags = thread_registry_lock_acquire();
        if (__atomic_load_n(&thread_bootstrap_retired_process,
                            __ATOMIC_ACQUIRE) != NULL) {
            thread_registry_lock_release(flags);
            return -10;
        }
        __atomic_store_n(&thread_bootstrap_retired_process, saved_process,
                         __ATOMIC_RELEASE);
        int closed = thread_bootstrap_admission_closed_locked(saved_process);
        __atomic_store_n(&thread_bootstrap_retired_process, 0, __ATOMIC_RELEASE);
        thread_registry_lock_release(flags);
        if (!closed ||
            thread_bootstrap_admission_closed_locked(saved_process))
            return -10;
    }
    probe.process = saved_process;
    if (thread_process_runnable(&probe)) return -4;

    /*
     * Only EMPTY and SPENT are scheduler-admissible execution states.
     * Exercise every in-flight/denied state and an unknown future value so a
     * new enum value cannot become runnable by default.
     */
    {
        static struct pros_process runnable_probe_process;
        static const uint8_t denied_exec_states[] = {
            PROS_EXEC_LOADING, PROS_EXEC_AUTHORIZED, PROS_EXEC_PUBLISHING,
            PROS_EXEC_UNLOADING, PROS_EXEC_POISONED, UINT8_MAX
        };

        /*
         * The real bootstrap init process is intentionally NEW at this point.
         * Use a separate READY fixture to test the execution-state predicate
         * without weakening the production NEW-process admission rule.
         */
        object_init(&runnable_probe_process.object, PROS_OBJECT_PROCESS);
        atomic_store_explicit(&runnable_probe_process.state,
                              PROS_PROCESS_READY, memory_order_release);
        atomic_store_explicit(&runnable_probe_process.reaping, 0u,
                              memory_order_release);
        atomic_store_explicit(&runnable_probe_process.quarantined, 0u,
                              memory_order_release);
        atomic_store_explicit(&runnable_probe_process.exec_state,
                              PROS_EXEC_EMPTY, memory_order_release);
        probe.process = &runnable_probe_process;
        probe.owner_kind = PROS_THREAD_OWNER_PROCESS;

        for (uint32_t i = 0u;
             i < sizeof(denied_exec_states) / sizeof(denied_exec_states[0]);
             ++i) {
            atomic_store_explicit(&runnable_probe_process.exec_state,
                                  denied_exec_states[i], memory_order_release);
            if (thread_process_runnable(&probe) ||
                thread_ineligible_state(&probe) != PROS_THREAD_DEAD) {
                atomic_store_explicit(&runnable_probe_process.exec_state,
                                      PROS_EXEC_EMPTY, memory_order_release);
                return -11;
            }
        }

        atomic_store_explicit(&runnable_probe_process.exec_state,
                              PROS_EXEC_EMPTY, memory_order_release);
        if (!thread_process_runnable(&probe))
            return -12;

        atomic_store_explicit(&runnable_probe_process.exec_state,
                              PROS_EXEC_SPENT, memory_order_release);
        if (!thread_process_runnable(&probe)) {
            atomic_store_explicit(&runnable_probe_process.exec_state,
                                  PROS_EXEC_EMPTY, memory_order_release);
            return -13;
        }

        atomic_store_explicit(&runnable_probe_process.exec_state,
                              PROS_EXEC_EMPTY, memory_order_release);
        atomic_store_explicit(&runnable_probe_process.quarantined, 1u,
                              memory_order_release);
        if (thread_process_runnable(&probe) ||
            thread_ineligible_state(&probe) != PROS_THREAD_BLOCKED) {
            atomic_store_explicit(&runnable_probe_process.quarantined, 0u,
                                  memory_order_release);
            return -14;
        }
        atomic_store_explicit(&runnable_probe_process.quarantined, 0u,
                              memory_order_release);
        probe.owner_kind = PROS_THREAD_OWNER_KERNEL;
    }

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
     * The bootstrap init process remains NEW while its scheduler tasks are
     * prepared. A process-owned user thread must not be woken/enqueued until
     * the process's READY publication point.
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
    if (process_state(saved_process) != PROS_PROCESS_NEW ||
        thread_wake(&probe) == 0 ||
        probe.state != PROS_THREAD_BLOCKED ||
        probe.blocked_syscall != 0x55u ||
        wake_frame.rax != 0xDEADBEEFu ||
        wake_frame.rip != 0x1002u ||
        probe.wait_channel != &probe ||
        probe.next || probe.prev || thread_is_queued(&probe))
        return -6;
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
    process_set_current(0);
    if (process_current() != 0) return -6;
    process_set_current(saved_process);
    if (process_current() != saved_process) return -6;

    probe.state = PROS_THREAD_DEAD;
    if (thread_active_kernel_stack_top() ==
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
    uint64_t registry_flags;
    if (!thread_scheduler_cpu_execution_allowed()) return 0u;
    registry_flags = thread_registry_lock_acquire();
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next) {
        if (thread_process_runnable(thread) &&
            (thread->state == PROS_THREAD_READY ||
             thread->state == PROS_THREAD_RUNNING))
            ++count;
    }
    thread_registry_lock_release(registry_flags);
    return count;
}

uint64_t thread_blocked_count(void) {
    uint64_t count = 0;
    uint64_t registry_flags;
    if (!thread_scheduler_cpu_execution_allowed()) return 0u;
    registry_flags = thread_registry_lock_acquire();
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next)
        if (thread->state == PROS_THREAD_BLOCKED)
            ++count;
    thread_registry_lock_release(registry_flags);
    return count;
}

int thread_set_user_handoff_probe(struct pros_process *process,
                                  volatile uint64_t *counter)
{
    if (!process || !counter || ((uintptr_t)counter & 7u) != 0u)
        return -1;
    /*
     * The counter points into the kernel's direct-mapped backing page for
     * this process's user data. Publish it before the process identity so
     * AP timer handlers acquire a fully initialized probe.
     */
    __atomic_store_n(&user_handoff_probe_counter, counter, __ATOMIC_RELAXED);
    __atomic_store_n(&user_handoff_probe_process, process, __ATOMIC_RELEASE);
    return 0;
}

uint64_t thread_user_user_handoff_count(void)
{
    if (!thread_scheduler_cpu_execution_allowed()) return 0u;
    return __atomic_load_n(&user_user_handoff_count, __ATOMIC_ACQUIRE);
}

uint64_t thread_dead_count(void) {
    uint64_t count = 0;
    uint64_t registry_flags;
    if (!thread_scheduler_cpu_execution_allowed()) return 0u;
    registry_flags = thread_registry_lock_acquire();
    for (struct pros_thread *thread = thread_registry; thread;
         thread = thread->registry_next)
        if (thread->state == PROS_THREAD_DEAD)
            ++count;
    thread_registry_lock_release(registry_flags);
    return count;
}

int thread_has_runnable(void) {
    if (!thread_scheduler_cpu_execution_allowed()) return 0;
    uint64_t flags = thread_runq_lock_acquire();
    int found = 0;
    for (struct pros_thread *thread = runq_head; thread; thread = thread->next) {
        if (!thread_is_current_on_any_cpu(thread) &&
            thread_process_runnable(thread)) { found = 1; break; }
    }
    thread_runq_lock_release(flags);
    return found;
}

int thread_schedule_preempt(void) {
    if (!thread_scheduler_cpu_execution_allowed()) return -1;
    struct pros_thread *prev = thread_current_local();
    if (thread_schedule_internal(1) != 0) return -1;
    struct pros_thread *next = thread_current_local();
    if (prev && prev != next)
        thread_context_switch(prev, next);
    return 0;
}
