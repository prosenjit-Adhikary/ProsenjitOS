#ifndef PROSENJIT_CPU_LOCAL_H
#define PROSENJIT_CPU_LOCAL_H

#include <stdint.h>
#include "cpu_topology.h"
#include "cpu_local_offsets.h"

#define PROS_CPU_LOCAL_OK 0
#define PROS_CPU_LOCAL_EINVAL -1
#define PROS_CPU_LOCAL_EFORMAT -2
#define PROS_CPU_LOCAL_EDUPLICATE -3
#define PROS_CPU_LOCAL_EBUSY -4
#define PROS_CPU_LOCAL_EOVERFLOW -5
#define PROS_CPU_LOCAL_ESTATE -6

/*
 * Cache-line-aligned CPU-local storage.
 *
 * The registry is initialized on the BSP before any AP can be started.
 * Each executing CPU installs its own GS_BASE from this validated record:
 * BSP during boot and AP during the private GDT/TSS/IDT C-entry handshake.
 * AP records remain offline and unschedulable until the separate SMP gates pass.
 */
struct pros_cpu_arch_state;

struct pros_cpu_local {
    uint32_t logical_id;
    uint32_t apic_id;
    uint32_t processor_uid;
    uint32_t topology_index;
    uint32_t is_bsp;
    volatile uint32_t online;
    uint32_t reserved0;
    uint64_t self;
    uint64_t kernel_stack_top;
    /* Per-CPU idle/bootstrap stack, distinct from the currently selected RSP0. */
    uint64_t bootstrap_stack_top;
    uint64_t ist1_stack_top;
    uint64_t ist2_stack_top;
    uint64_t ist3_stack_top;
    uint64_t gdt_base;
    uint16_t gdt_limit;
    uint16_t tss_selector;
    uint32_t reserved1;
    uint64_t idt_base;
    uint16_t idt_limit;
    uint16_t reserved2;
    uint32_t reserved3;
    uint64_t current_thread;
    uint64_t current_process;
    /* Thread whose CPU execution reference is released after stack switch. */
    uint64_t pending_thread_release;
    /* Prepared private GDT/TSS storage; zero until architecture preparation. */
    uint64_t arch_state;
    /* Fault-fixup state is private to this CPU; assembly receives these
     * addresses explicitly and never shares recovery state across CPUs. */
    volatile uint64_t usercopy_fault_active;
    volatile uint64_t usercopy_fault_rip;
    /* Lock-free diagnostic counts maintained by the executing CPU. */
    volatile uint64_t nmi_entry_count;
    volatile uint64_t smp_ipi_entry_count;
    volatile uint64_t smp_ipi_eoi_count;
    /* Local timer accounting; global uptime remains BSP-owned. */
    volatile uint64_t timer_local_tick_count;
    volatile uint64_t timer_last_preempt_tick;
    volatile uint64_t lapic_timer_eoi_count;
    /* AP one-shot timer diagnostic: 0 = pending, 1 = verified, 2 = failed. */
    volatile uint32_t ap_timer_test_state;
    /* Set after this CPU's private IDT, GS and local APIC are ready. */
    volatile uint32_t ipi_ready;
    /* Deferred scheduler work requested by a reschedule IPI. */
    volatile uint32_t reschedule_pending;
    /*
     * One outstanding remote TLB invalidation per target CPU:
     * 0 idle, 1 pending, 2 abandoned+ACKed but still owned by its ticket,
     * 3 target owns the handler through local INVLPG, LAPIC EOI and ACK
     * publication so a duplicate IPI cannot claim the generation. Only the original ticket's finish releases
     * state 2; a different address space must not steal a late ACK.
     */
    volatile uint32_t tlb_ipi_busy;
    volatile uint64_t tlb_ipi_request_generation;
    volatile uint64_t tlb_ipi_ack_generation;
    /* Sender-timeout generation; cleared only when its original ticket retires. */
    volatile uint64_t tlb_ipi_abandoned_generation;
    volatile uint64_t tlb_ipi_virtual_address;
    volatile uint64_t tlb_ipi_invalidation_count;
    /* Thread dequeued for this CPU but not yet published as current_thread. */
    volatile uint64_t pending_thread_acquire;
    /*
     * Per-CPU seqlock for the related LAPIC timer tick/EOI diagnostics.
     * Odd means the local timer ISR is publishing one interrupt's counters.
     */
    volatile uint32_t timer_stats_sequence;
    /* CPUID hybrid metadata is sampled by the executing logical CPU itself. */
    uint32_t hybrid_part;
    uint32_t core_type_valid;
    uint32_t core_type;
    uint32_t native_model_id;
} __attribute__((aligned(64)));

struct pros_cpu_local_timer_stats {
    uint64_t ticks;
    uint64_t last_preempt_tick;
    uint64_t eoi_count;
};

struct pros_cpu_local_registry {
    uint32_t count;
    uint32_t bsp_index;
    struct pros_cpu_local cpus[PROS_CPU_TOPOLOGY_MAX_CPUS];
};

int pros_cpu_local_init(struct pros_cpu_local_registry *registry,
                        const struct pros_cpu_topology *topology);
int pros_cpu_local_validate(const struct pros_cpu_local_registry *registry);
/* Full state validation with a bounded per-CPU timer-seqlock retry budget. */
int pros_cpu_local_validate_retry(
    const struct pros_cpu_local_registry *registry,
    uint32_t timer_stats_max_attempts);
/* Validate immutable CPU identity only; safe while AP timer state changes. */
int pros_cpu_local_validate_identity(
    const struct pros_cpu_local_registry *registry);
/* Resolve by immutable logical ID without sampling live timer/descriptor state. */
struct pros_cpu_local *pros_cpu_local_candidate_by_id(
    struct pros_cpu_local_registry *registry, uint32_t logical_id);
int pros_cpu_local_timer_stats_snapshot(
    const struct pros_cpu_local *cpu,
    struct pros_cpu_local_timer_stats *out);
/* Retry transient odd/changing seqlock observations up to max_attempts. */
int pros_cpu_local_timer_stats_snapshot_retry(
    const struct pros_cpu_local *cpu,
    struct pros_cpu_local_timer_stats *out,
    uint32_t max_attempts);
int pros_cpu_local_find_apic_id(
    const struct pros_cpu_local_registry *registry,
    uint32_t apic_id, uint32_t *logical_id);
/*
 * Resolve a validated xAPIC candidate, including an AP that is still offline.
 * The caller must separately establish this CPU's kernel GS_BASE and online
 * publication before treating the record as the current execution context.
 */
int pros_cpu_local_find_candidate_xapic(
    struct pros_cpu_local_registry *registry,
    uint32_t id_register, struct pros_cpu_local **cpu_out);
/* Resolve an online CPU from an xAPIC ID-register snapshot. */
int pros_cpu_local_current_xapic(
    struct pros_cpu_local_registry *registry,
    uint32_t id_register, struct pros_cpu_local **cpu_out);
struct pros_cpu_local *pros_cpu_local_by_id(
    struct pros_cpu_local_registry *registry, uint32_t logical_id);
const struct pros_cpu_local *pros_cpu_local_by_id_const(
    const struct pros_cpu_local_registry *registry, uint32_t logical_id);

typedef void (*pros_cpu_local_tlb_invalidate_fn)(void *context,
                                                  uint64_t virtual_address);
/* Single-flight per-target request state; abandoned generations remain
 * quarantined until the matching invalidate acknowledgement is observed. */
int pros_cpu_local_tlb_request_begin(struct pros_cpu_local *cpu,
                                     uint64_t virtual_address,
                                     uint64_t *generation_out);
int pros_cpu_local_tlb_request_finish(struct pros_cpu_local *cpu,
                                      uint64_t generation,
                                      uint8_t timed_out);
int pros_cpu_local_tlb_request_handle(
    struct pros_cpu_local *cpu,
    pros_cpu_local_tlb_invalidate_fn invalidate,
    void *context);
#if defined(PROSENJIT_TEST_BOOT)
/* Hold one real target-CPU TLB handler after INVLPG+EOI but before ACK. */
int pros_cpu_local_test_hold_next_tlb_ack(uint32_t logical_cpu_id);
uint32_t pros_cpu_local_test_tlb_ack_hold_entered(void);
void pros_cpu_local_test_release_tlb_ack(void);
#endif

#endif
