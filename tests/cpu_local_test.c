#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include "cpu_local.h"
#include "scheduler_cpu_admission.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "cpu_local_test:%d: %s\n", __LINE__, #x); return 1; } } while (0)

#define TIMER_STATS_STRESS_UPDATES 500000u

struct timer_stats_stress {
    struct pros_cpu_local cpu;
    volatile uint32_t writer_done;
    volatile uint32_t errors;
    volatile uint64_t successful_snapshots;
};

static void timer_stats_record_error(struct timer_stats_stress *stress)
{
    (void)__atomic_fetch_add(&stress->errors, 1u, __ATOMIC_RELAXED);
}

static void *timer_stats_writer(void *argument)
{
    struct timer_stats_stress *stress = argument;

    for (uint64_t tick = 1u; tick <= TIMER_STATS_STRESS_UPDATES; ++tick) {
        uint32_t sequence = __atomic_fetch_add(
            &stress->cpu.timer_stats_sequence, 1u, __ATOMIC_ACQ_REL);

        if ((sequence & 1u) != 0u)
            timer_stats_record_error(stress);

        __atomic_store_n(&stress->cpu.timer_local_tick_count, tick,
                         __ATOMIC_RELAXED);
        __atomic_store_n(&stress->cpu.lapic_timer_eoi_count, tick,
                         __ATOMIC_RELAXED);
        __atomic_fetch_add(&stress->cpu.timer_stats_sequence, 1u,
                           __ATOMIC_RELEASE);

        /* Match production: preemption marker is a second sequenced update. */
        if ((tick % 10u) == 0u) {
            sequence = __atomic_fetch_add(
                &stress->cpu.timer_stats_sequence, 1u, __ATOMIC_ACQ_REL);
            if ((sequence & 1u) != 0u)
                timer_stats_record_error(stress);
            __atomic_store_n(&stress->cpu.timer_last_preempt_tick, tick,
                             __ATOMIC_RELAXED);
            __atomic_fetch_add(&stress->cpu.timer_stats_sequence, 1u,
                               __ATOMIC_RELEASE);
        }

        if ((tick & 0x3FFu) == 0u)
            (void)sched_yield();
    }

    __atomic_store_n(&stress->writer_done, 1u, __ATOMIC_RELEASE);
    return NULL;
}

static void *timer_stats_reader(void *argument)
{
    struct timer_stats_stress *stress = argument;

    do {
        struct pros_cpu_local_timer_stats snapshot;
        int rc = pros_cpu_local_timer_stats_snapshot_retry(
            &stress->cpu, &snapshot, 1024u);

        if (rc == PROS_CPU_LOCAL_OK) {
            (void)__atomic_fetch_add(
                &stress->successful_snapshots, 1u, __ATOMIC_RELAXED);
            if (snapshot.ticks != snapshot.eoi_count ||
                snapshot.last_preempt_tick > snapshot.ticks)
                timer_stats_record_error(stress);
        } else if (rc != PROS_CPU_LOCAL_EBUSY) {
            timer_stats_record_error(stress);
        }
    } while (__atomic_load_n(&stress->writer_done, __ATOMIC_ACQUIRE) == 0u);

    return NULL;
}

static int timer_stats_concurrency_test(void)
{
    struct timer_stats_stress stress;
    struct pros_cpu_local_timer_stats final_snapshot;
    pthread_t writer;
    pthread_t reader;

    memset(&stress, 0, sizeof(stress));
    if (pthread_create(&reader, NULL, timer_stats_reader, &stress) != 0)
        return -1;
    if (pthread_create(&writer, NULL, timer_stats_writer, &stress) != 0) {
        __atomic_store_n(&stress.writer_done, 1u, __ATOMIC_RELEASE);
        (void)pthread_join(reader, NULL);
        return -1;
    }

    if (pthread_join(writer, NULL) != 0 ||
        pthread_join(reader, NULL) != 0)
        return -1;

    if (pros_cpu_local_timer_stats_snapshot_retry(
            &stress.cpu, &final_snapshot, 1024u) != PROS_CPU_LOCAL_OK ||
        final_snapshot.ticks != TIMER_STATS_STRESS_UPDATES ||
        final_snapshot.eoi_count != TIMER_STATS_STRESS_UPDATES ||
        final_snapshot.last_preempt_tick > final_snapshot.ticks ||
        __atomic_load_n(&stress.successful_snapshots,
                        __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&stress.errors, __ATOMIC_ACQUIRE) != 0u)
        return -1;

    printf("cpu_local_timer_stats_stress: PASS (500000 concurrent updates, %llu coherent snapshots)\\n",
           (unsigned long long)__atomic_load_n(
               &stress.successful_snapshots, __ATOMIC_ACQUIRE));
    return 0;
}

struct invalidate_probe {
    struct pros_cpu_local *cpu;
    uint64_t generation;
    uint64_t last_address;
    uint32_t calls;
    int finish_during_invalidate;
    int finish_result;
};

static void fake_invalidate(void *context, uint64_t virtual_address)
{
    struct invalidate_probe *probe = context;
    probe->last_address = virtual_address;
    ++probe->calls;
    if (probe->finish_during_invalidate) {
        probe->finish_result = pros_cpu_local_tlb_request_finish(
            probe->cpu, probe->generation, 1u);
    }
}

int main(void)
{
    struct pros_cpu_topology topology;
    struct pros_cpu_local_registry registry;
    struct pros_cpu_local_registry before;
    uint32_t logical_id = UINT32_MAX;

    /* An unpinned thread runs anywhere; pinned workers never migrate. */
    CHECK(pros_scheduler_thread_cpu_allowed(0u, 0u));
    CHECK(pros_scheduler_thread_cpu_allowed(0u, 63u));
    CHECK(pros_scheduler_thread_cpu_allowed(1ULL << 3, 3u));
    CHECK(!pros_scheduler_thread_cpu_allowed(1ULL << 3, 2u));
    CHECK(!pros_scheduler_thread_cpu_allowed(1ULL << 3, 64u));
    CHECK(pros_scheduler_thread_cpu_allowed(1ULL << 63, 63u));

    memset(&topology, 0, sizeof(topology));
    memset(&registry, 0xA5, sizeof(registry));
    topology.count = 3u;
    topology.bsp_index = 1u;
    topology.cpus[0] = (struct pros_cpu_topology_entry){10u, 2u, 0u, 0u};
    topology.cpus[1] = (struct pros_cpu_topology_entry){11u, 7u, 0u, 1u};
    topology.cpus[2] = (struct pros_cpu_topology_entry){12u, 9u, 0u, 0u};

    CHECK(pros_cpu_local_init(&registry, &topology) == PROS_CPU_LOCAL_OK);
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_OK);
    CHECK(pros_cpu_local_validate_identity(&registry) == PROS_CPU_LOCAL_OK);
    CHECK(pros_cpu_local_validate_retry(&registry, 1000000u) ==
          PROS_CPU_LOCAL_OK);
    CHECK(registry.count == 3u && registry.bsp_index == 1u);
    /*
     * A remote AP timer ISR may hold an odd stats sequence while the BSP
     * looks up a different startup candidate. Identity lookup must remain
     * available; the full-state accessor must fail closed on the same sample.
     */
    __atomic_store_n(&registry.cpus[0].timer_stats_sequence, 1u,
                     __ATOMIC_RELEASE);
    CHECK(pros_cpu_local_candidate_by_id(&registry, 2u) ==
          &registry.cpus[2]);
    CHECK(pros_cpu_local_validate_identity(&registry) == PROS_CPU_LOCAL_OK);
    CHECK(pros_cpu_local_by_id(&registry, 2u) == NULL);
    __atomic_store_n(&registry.cpus[0].timer_stats_sequence, 2u,
                     __ATOMIC_RELEASE);
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_OK);
    CHECK(((uintptr_t)&registry.cpus[0] & 63u) == 0u);
    CHECK(((uintptr_t)&registry.cpus[1] & 63u) == 0u);
    CHECK(registry.cpus[0].logical_id == 0u);
    CHECK(registry.cpus[0].apic_id == 2u);
    CHECK(registry.cpus[0].processor_uid == 10u);
    CHECK(registry.cpus[1].is_bsp == 1u);
    CHECK(__atomic_load_n(&registry.cpus[1].online, __ATOMIC_ACQUIRE) == 1u);
    CHECK(__atomic_load_n(&registry.cpus[0].online, __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[2].online, __ATOMIC_ACQUIRE) == 0u);
    /*
     * AP C-entry must be able to resolve its own validated record before the
     * private GDT/TSS/IDT handshake publishes it online. The online accessor
     * must continue to reject that same record until publication.
     */
    {
        struct pros_cpu_local *candidate = 0;
        struct pros_cpu_local *current = 0;
        CHECK(pros_cpu_local_find_candidate_xapic(
                  &registry, 2u << 24, &candidate) == PROS_CPU_LOCAL_OK);
        CHECK(candidate == &registry.cpus[0]);
        CHECK(__atomic_load_n(&candidate->online, __ATOMIC_ACQUIRE) == 0u);
        CHECK(pros_cpu_local_current_xapic(
                  &registry, 2u << 24, &current) == PROS_CPU_LOCAL_EFORMAT);
        CHECK(current == 0);

        /* Reserved-bit and unknown-ID failures must not overwrite output. */
        CHECK(pros_cpu_local_find_candidate_xapic(
                  &registry, (2u << 24) | 1u, &candidate) ==
              PROS_CPU_LOCAL_EFORMAT);
        CHECK(candidate == &registry.cpus[0]);
        CHECK(pros_cpu_local_find_candidate_xapic(
                  &registry, 0xFE000000u, &candidate) ==
              PROS_CPU_LOCAL_EFORMAT);
        CHECK(candidate == &registry.cpus[0]);
    }
    /*
     * AP-private descriptor preparation is mutable and may be incomplete
     * while another CPU resolves immutable identity. Candidate lookup must
     * still work, while online admission remains closed.
     */
    {
        struct pros_cpu_local *candidate = NULL;
        CHECK(pros_cpu_local_find_candidate_xapic(
                  &registry, 2u << 24, &candidate) == PROS_CPU_LOCAL_OK);
        CHECK(candidate == &registry.cpus[0]);
        registry.cpus[0].arch_state = 3u;
        CHECK(pros_cpu_local_find_candidate_xapic(
                  &registry, 2u << 24, &candidate) == PROS_CPU_LOCAL_OK);
        CHECK(candidate == &registry.cpus[0]);
        CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_EFORMAT);
        CHECK(__atomic_load_n(&candidate->online, __ATOMIC_ACQUIRE) == 0u);
        CHECK(pros_cpu_local_current_xapic(
                  &registry, 2u << 24, &candidate) == PROS_CPU_LOCAL_EFORMAT);
        registry.cpus[0].arch_state = 0u;
        CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_OK);
    }
    /* An AP without prepared private GDT/TSS and IDT metadata must never
     * validate as online or become a usable current-CPU record. */
    {
        struct pros_cpu_local *current = NULL;
        __atomic_store_n(&registry.cpus[0].online, 1u, __ATOMIC_RELEASE);
        CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_EFORMAT);
        CHECK(pros_cpu_local_current_xapic(
                  &registry, 2u << 24, &current) == PROS_CPU_LOCAL_EFORMAT);
        CHECK(current == NULL);
        __atomic_store_n(&registry.cpus[0].online, 0u, __ATOMIC_RELEASE);
        CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_OK);
    }
    /* Usercopy fault recovery storage is initialized and isolated per CPU. */
    CHECK(__atomic_load_n(&registry.cpus[0].usercopy_fault_active,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[0].usercopy_fault_rip,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[1].usercopy_fault_active,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[0].nmi_entry_count,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[1].nmi_entry_count,
                          __ATOMIC_ACQUIRE) == 0u);
    __atomic_store_n(&registry.cpus[0].nmi_entry_count,
                     7u, __ATOMIC_RELEASE);
    CHECK(__atomic_load_n(&registry.cpus[1].nmi_entry_count,
                          __ATOMIC_ACQUIRE) == 0u);
    __atomic_store_n(&registry.cpus[0].nmi_entry_count,
                     0u, __ATOMIC_RELEASE);
    CHECK(__atomic_load_n(&registry.cpus[0].timer_local_tick_count,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[1].timer_local_tick_count,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[0].timer_last_preempt_tick,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[1].timer_last_preempt_tick,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[0].lapic_timer_eoi_count,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[1].lapic_timer_eoi_count,
                          __ATOMIC_ACQUIRE) == 0u);
    {
        struct pros_cpu_local_timer_stats stats;
        struct pros_cpu_local *cpu = &registry.cpus[0];

        CHECK(pros_cpu_local_timer_stats_snapshot(cpu, &stats) ==
              PROS_CPU_LOCAL_OK);
        CHECK(stats.ticks == 0u && stats.last_preempt_tick == 0u &&
              stats.eoi_count == 0u);
        CHECK(pros_cpu_local_timer_stats_snapshot_retry(cpu, &stats, 0u) ==
              PROS_CPU_LOCAL_EINVAL);

        /* An odd sequence represents a timer ISR midway through publication. */
        __atomic_store_n(&cpu->timer_stats_sequence, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&cpu->timer_local_tick_count, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->lapic_timer_eoi_count, 0u, __ATOMIC_RELAXED);
        CHECK(pros_cpu_local_timer_stats_snapshot(cpu, &stats) ==
              PROS_CPU_LOCAL_EBUSY);
        CHECK(pros_cpu_local_timer_stats_snapshot_retry(cpu, &stats, 512u) ==
              PROS_CPU_LOCAL_EBUSY);
        CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_EBUSY);
        CHECK(pros_cpu_local_validate_retry(&registry, 512u) ==
              PROS_CPU_LOCAL_EBUSY);
        CHECK(pros_cpu_local_validate_retry(&registry, 0u) ==
              PROS_CPU_LOCAL_EINVAL);

        /* A stable even sequence returns one complete tick/EOI pair. */
        __atomic_store_n(&cpu->lapic_timer_eoi_count, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->timer_last_preempt_tick, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->timer_stats_sequence, 2u, __ATOMIC_RELEASE);
        CHECK(pros_cpu_local_timer_stats_snapshot(cpu, &stats) ==
              PROS_CPU_LOCAL_OK);
        CHECK(pros_cpu_local_timer_stats_snapshot_retry(cpu, &stats, 1u) ==
              PROS_CPU_LOCAL_OK);
        CHECK(stats.ticks == 1u && stats.last_preempt_tick == 1u &&
              stats.eoi_count == 1u);
        CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_OK);

        /* A stable but mismatched pair is a real invariant failure. */
        __atomic_store_n(&cpu->lapic_timer_eoi_count, 0u, __ATOMIC_RELAXED);
        CHECK(pros_cpu_local_timer_stats_snapshot(cpu, &stats) ==
              PROS_CPU_LOCAL_OK);
        CHECK(stats.ticks == 1u && stats.eoi_count == 0u);
        CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_EFORMAT);

        __atomic_store_n(&cpu->timer_local_tick_count, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->lapic_timer_eoi_count, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->timer_last_preempt_tick, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->timer_stats_sequence, 4u, __ATOMIC_RELEASE);
        CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_OK);
    }
    CHECK(__atomic_load_n(&registry.cpus[0].ap_timer_test_state,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[1].ap_timer_test_state,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[0].smp_ipi_entry_count,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[1].smp_ipi_entry_count,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[0].smp_ipi_eoi_count,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[1].smp_ipi_eoi_count,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[0].ipi_ready,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[1].ipi_ready,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[0].tlb_ipi_busy,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[1].tlb_ipi_busy,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[0].tlb_ipi_request_generation,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[1].tlb_ipi_ack_generation,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[0].tlb_ipi_abandoned_generation,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[1].tlb_ipi_abandoned_generation,
                          __ATOMIC_ACQUIRE) == 0u);
    __atomic_store_n(&registry.cpus[0].tlb_ipi_abandoned_generation,
                     1u, __ATOMIC_RELEASE);
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_EFORMAT);
    __atomic_store_n(&registry.cpus[0].tlb_ipi_abandoned_generation,
                     0u, __ATOMIC_RELEASE);
    CHECK(__atomic_load_n(&registry.cpus[0].tlb_ipi_invalidation_count,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[1].tlb_ipi_invalidation_count,
                          __ATOMIC_ACQUIRE) == 0u);
    __atomic_store_n(&registry.cpus[0].ipi_ready, 1u, __ATOMIC_RELEASE);
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_EFORMAT);
    __atomic_store_n(&registry.cpus[0].ipi_ready, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&registry.cpus[0].tlb_ipi_busy, 1u, __ATOMIC_RELEASE);
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_EFORMAT);
    __atomic_store_n(&registry.cpus[0].tlb_ipi_busy, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&registry.cpus[0].tlb_ipi_request_generation,
                     1u, __ATOMIC_RELEASE);
    __atomic_store_n(&registry.cpus[0].tlb_ipi_virtual_address,
                     0x0000008000001000ULL, __ATOMIC_RELEASE);
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_EFORMAT);
    __atomic_store_n(&registry.cpus[0].tlb_ipi_request_generation,
                     0u, __ATOMIC_RELEASE);
    __atomic_store_n(&registry.cpus[0].tlb_ipi_virtual_address,
                     0u, __ATOMIC_RELEASE);
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_OK);
    __atomic_store_n(&registry.cpus[0].tlb_ipi_invalidation_count,
                     5u, __ATOMIC_RELEASE);
    CHECK(__atomic_load_n(&registry.cpus[1].tlb_ipi_invalidation_count,
                          __ATOMIC_ACQUIRE) == 0u);
    __atomic_store_n(&registry.cpus[0].tlb_ipi_invalidation_count,
                     0u, __ATOMIC_RELEASE);
    __atomic_store_n(&registry.cpus[0].smp_ipi_entry_count,
                     3u, __ATOMIC_RELEASE);
    __atomic_store_n(&registry.cpus[0].smp_ipi_eoi_count,
                     3u, __ATOMIC_RELEASE);
    CHECK(__atomic_load_n(&registry.cpus[1].smp_ipi_entry_count,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[1].smp_ipi_eoi_count,
                          __ATOMIC_ACQUIRE) == 0u);
    __atomic_store_n(&registry.cpus[0].smp_ipi_entry_count,
                     0u, __ATOMIC_RELEASE);
    __atomic_store_n(&registry.cpus[0].smp_ipi_eoi_count,
                     0u, __ATOMIC_RELEASE);
    __atomic_store_n(&registry.cpus[0].usercopy_fault_rip,
                     0x12345678u, __ATOMIC_RELAXED);
    __atomic_store_n(&registry.cpus[0].usercopy_fault_active,
                     1u, __ATOMIC_RELEASE);
    CHECK(__atomic_load_n(&registry.cpus[1].usercopy_fault_active,
                          __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[1].usercopy_fault_rip,
                          __ATOMIC_ACQUIRE) == 0u);
    __atomic_store_n(&registry.cpus[0].usercopy_fault_active,
                     0u, __ATOMIC_RELEASE);
    __atomic_store_n(&registry.cpus[0].usercopy_fault_rip,
                     0u, __ATOMIC_RELAXED);
    CHECK(registry.cpus[2].self == (uint64_t)(uintptr_t)&registry.cpus[2]);
    CHECK(registry.cpus[0].current_thread == 0u && registry.cpus[0].current_process == 0u);
    CHECK(registry.cpus[1].current_thread == 0u && registry.cpus[1].current_process == 0u);
    /* Execution ownership slots must not alias between CPU records. */
    registry.cpus[0].current_thread = 0x1000u;
    registry.cpus[0].current_process = 0x2000u;
    CHECK(registry.cpus[1].current_thread == 0u && registry.cpus[1].current_process == 0u);
    registry.cpus[0].current_thread = 0u;
    registry.cpus[0].current_process = 0u;

    /* An offline AP cannot own a selected thread before ONLINE publication.
     * CPU 0 is an AP in this topology; CPU 1 is the BSP and is already ONLINE. */
    registry.cpus[0].pending_thread_acquire = 0x3000u;
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_EFORMAT);
    registry.cpus[0].pending_thread_acquire = 0u;
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_OK);

    /* Resolve the executing processor from the xAPIC ID register snapshot. */
    {
        struct pros_cpu_local *current = NULL;
        CHECK(pros_cpu_local_current_xapic(
                  &registry, 7u << 24, &current) == PROS_CPU_LOCAL_OK);
        CHECK(current == &registry.cpus[1]);
        current = &registry.cpus[0];
        CHECK(pros_cpu_local_current_xapic(
                  &registry, 2u << 24, &current) == PROS_CPU_LOCAL_EFORMAT);
        CHECK(current == &registry.cpus[0]); /* Output is unchanged on failure. */
        CHECK(pros_cpu_local_current_xapic(
                  &registry, 99u << 24, &current) == PROS_CPU_LOCAL_EFORMAT);
        CHECK(pros_cpu_local_current_xapic(
                  &registry, (7u << 24) | 1u, &current) ==
              PROS_CPU_LOCAL_EFORMAT);
        CHECK(pros_cpu_local_current_xapic(
                  &registry, 7u << 24, NULL) == PROS_CPU_LOCAL_EINVAL);
        CHECK(pros_cpu_local_current_xapic(
                  NULL, 7u << 24, &current) == PROS_CPU_LOCAL_EINVAL);
        registry.cpus[2].self = 0u;
        CHECK(pros_cpu_local_current_xapic(
                  &registry, 7u << 24, &current) == PROS_CPU_LOCAL_EFORMAT);
        registry.cpus[2].self =
            (uint64_t)(uintptr_t)&registry.cpus[2];
    }
    CHECK(registry.cpus[0].arch_state == 0u);
    CHECK(registry.cpus[0].bootstrap_stack_top == 0u);
    CHECK(registry.cpus[0].pending_thread_release == 0u);
    CHECK(registry.cpus[0].pending_thread_acquire == 0u);
    registry.cpus[0].pending_thread_acquire = 0x3000u;
    CHECK(registry.cpus[1].pending_thread_acquire == 0u);
    registry.cpus[0].pending_thread_acquire = 0u;
    registry.cpus[0].bootstrap_stack_top = 0x101000u;
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_EFORMAT);
    registry.cpus[0].bootstrap_stack_top = 0u;
    registry.cpus[0].gdt_base = 0x1000u;
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_EFORMAT);
    registry.cpus[0].gdt_base = 0u;
    registry.cpus[0].arch_state = 3u;
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_EFORMAT);
    registry.cpus[0].arch_state = (uint64_t)(uintptr_t)&registry.cpus[0];
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_EFORMAT);
    registry.cpus[0].arch_state = 0u;
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_OK);

    /* Optional per-CPU IDT metadata must be all-zero or a page-aligned 4 KiB image. */
    registry.cpus[0].idt_base = 0x2000u;
    registry.cpus[0].idt_limit = 4095u;
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_OK);
    registry.cpus[0].idt_base = 0x2001u;
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_EFORMAT);
    registry.cpus[0].idt_base = 0x2000u;
    registry.cpus[0].idt_limit = 4094u;
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_EFORMAT);
    registry.cpus[0].idt_base = 0u;
    registry.cpus[0].idt_limit = 0u;
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_OK);

    CHECK(pros_cpu_local_find_apic_id(&registry, 9u, &logical_id) == PROS_CPU_LOCAL_OK);
    CHECK(logical_id == 2u);
    CHECK(pros_cpu_local_find_apic_id(&registry, 0xFFFFu, &logical_id) == PROS_CPU_LOCAL_EFORMAT);
    CHECK(pros_cpu_local_find_apic_id(&registry, 2u, NULL) == PROS_CPU_LOCAL_EINVAL);

    /* Corrupt registry metadata must never leak an untrusted logical ID. */
    logical_id = UINT32_MAX;
    registry.cpus[0].logical_id = 7u;
    CHECK(pros_cpu_local_find_apic_id(&registry, 2u, &logical_id) ==
          PROS_CPU_LOCAL_EFORMAT);
    CHECK(logical_id == UINT32_MAX);
    registry.cpus[0].logical_id = 0u;
    registry.cpus[0].self = 0u;
    CHECK(pros_cpu_local_find_apic_id(&registry, 2u, &logical_id) ==
          PROS_CPU_LOCAL_EFORMAT);
    CHECK(logical_id == UINT32_MAX);
    CHECK(pros_cpu_local_by_id(&registry, 1u) == NULL);
    CHECK(pros_cpu_local_by_id_const(&registry, 1u) == NULL);
    registry.cpus[0].self = (uint64_t)(uintptr_t)&registry.cpus[0];
    CHECK(pros_cpu_local_by_id(&registry, 1u) == &registry.cpus[1]);
    CHECK(pros_cpu_local_by_id(&registry, 3u) == NULL);
    CHECK(pros_cpu_local_by_id(NULL, 0u) == NULL);
    CHECK(pros_cpu_local_by_id_const(&registry, 0u) == &registry.cpus[0]);

    /* A malformed topology must not destroy a previously valid registry. */
    before = registry;
    topology.cpus[2].apic_id = 0x100u;
    CHECK(pros_cpu_local_init(&registry, &topology) == PROS_CPU_LOCAL_EINVAL);
    CHECK(memcmp(&registry, &before, sizeof(registry)) == 0);

    topology.cpus[2].apic_id = topology.cpus[0].apic_id;
    CHECK(pros_cpu_local_init(&registry, &topology) == PROS_CPU_LOCAL_EINVAL);
    CHECK(memcmp(&registry, &before, sizeof(registry)) == 0);

    topology.cpus[2].apic_id = 9u;
    topology.cpus[1].is_bsp = 0u;
    CHECK(pros_cpu_local_init(&registry, &topology) == PROS_CPU_LOCAL_EINVAL);
    topology.cpus[1].is_bsp = 1u;

    registry.cpus[0].self = 0u;
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_EFORMAT);
    registry.cpus[0].self = (uint64_t)(uintptr_t)&registry.cpus[0];
    registry.cpus[2].apic_id = registry.cpus[0].apic_id;
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_EDUPLICATE);
    registry.cpus[2].apic_id = 9u;
    registry.cpus[2].processor_uid = registry.cpus[0].processor_uid;
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_EDUPLICATE);

    /*
     * Exercise the per-target TLB IPI request/ACK state machine without
     * privileged INVLPG or APIC MMIO. A real sender must call begin(), send
     * exactly one IPI, then finish(); the target calls handle() before EOI.
     */
    {
        struct pros_cpu_local *target = &registry.cpus[0];
        struct invalidate_probe probe;
        uint64_t generation = 0u;

        memset(&probe, 0, sizeof(probe));
        target->online = 1u;
        target->ipi_ready = 1u;
        CHECK(pros_cpu_local_tlb_request_begin(
                  target, 0x4000u, &generation) == PROS_CPU_LOCAL_OK);
        CHECK(generation == 1u);
        CHECK(target->tlb_ipi_virtual_address == 0x4000u);
        CHECK(pros_cpu_local_tlb_request_begin(
                  target, 0x5000u, &generation) == PROS_CPU_LOCAL_EBUSY);
        CHECK(pros_cpu_local_tlb_request_finish(
                  target, 1u, 0u) == PROS_CPU_LOCAL_EBUSY);
        probe.cpu = target;
        probe.generation = 1u;
        CHECK(pros_cpu_local_tlb_request_handle(
                  target, fake_invalidate, &probe) == PROS_CPU_LOCAL_OK);
        CHECK(probe.calls == 1u && probe.last_address == 0x4000u);
        CHECK(target->tlb_ipi_ack_generation == 1u);
        CHECK(target->tlb_ipi_invalidation_count == 1u);
        CHECK(pros_cpu_local_tlb_request_finish(
                  target, 1u, 0u) == PROS_CPU_LOCAL_OK);
        CHECK(target->tlb_ipi_busy == 0u);
        CHECK(target->tlb_ipi_abandoned_generation == 0u);

        /* Timeout before delivery leaves the generation quarantined. */
        CHECK(pros_cpu_local_tlb_request_begin(
                  target, 0x6000u, &generation) == PROS_CPU_LOCAL_OK);
        CHECK(generation == 2u);
        CHECK(pros_cpu_local_tlb_request_finish(
                  target, generation, 1u) == PROS_CPU_LOCAL_EBUSY);
        CHECK(target->tlb_ipi_abandoned_generation == generation);
        CHECK(pros_cpu_local_tlb_request_begin(
                  target, 0x7000u, &probe.generation) == PROS_CPU_LOCAL_EBUSY);
        memset(&probe, 0, sizeof(probe));
        probe.cpu = target;
        probe.generation = generation;
        probe.finish_during_invalidate = 1;
        CHECK(pros_cpu_local_tlb_request_handle(
                  target, fake_invalidate, &probe) == PROS_CPU_LOCAL_OK);
        CHECK(probe.finish_result == PROS_CPU_LOCAL_EBUSY);
        CHECK(target->tlb_ipi_busy == 2u);
        CHECK(target->tlb_ipi_ack_generation == generation);
        CHECK(pros_cpu_local_tlb_request_finish(
                  target, generation, 1u) == PROS_CPU_LOCAL_OK);
        CHECK(target->tlb_ipi_busy == 0u);
        CHECK(target->tlb_ipi_abandoned_generation == 0u);

        /* The target may ACK just before the sender marks timeout. */
        CHECK(pros_cpu_local_tlb_request_begin(
                  target, 0x8000u, &generation) == PROS_CPU_LOCAL_OK);
        memset(&probe, 0, sizeof(probe));
        CHECK(pros_cpu_local_tlb_request_handle(
                  target, fake_invalidate, &probe) == PROS_CPU_LOCAL_OK);
        CHECK(target->tlb_ipi_busy == 1u);
        CHECK(pros_cpu_local_tlb_request_finish(
                  target, generation, 1u) == PROS_CPU_LOCAL_OK);
        CHECK(target->tlb_ipi_busy == 0u);

        CHECK(pros_cpu_local_tlb_request_begin(
                  target, 0x8001u, &generation) == PROS_CPU_LOCAL_EINVAL);
        target->tlb_ipi_request_generation = UINT64_MAX;
        target->tlb_ipi_ack_generation = UINT64_MAX;
        CHECK(pros_cpu_local_tlb_request_begin(
                  target, 0x9000u, &generation) == PROS_CPU_LOCAL_EOVERFLOW);
        CHECK(target->tlb_ipi_busy == 0u);
        target->tlb_ipi_request_generation = 0u;
        target->tlb_ipi_ack_generation = 0u;
        target->tlb_ipi_virtual_address = 0u;
        target->tlb_ipi_abandoned_generation = 0u;
        target->tlb_ipi_invalidation_count = 0u;
        target->ipi_ready = 0u;
        target->online = 0u;
        CHECK(pros_cpu_local_tlb_request_begin(
                  target, 0xA000u, &generation) == PROS_CPU_LOCAL_ESTATE);
    }

    /* Registry storage is cache-line aligned; reject a misaligned caller
     * before reading or mutating its contents. */
    {
        uint8_t storage[sizeof(struct pros_cpu_local_registry) + 64u]
            __attribute__((aligned(64)));
        struct pros_cpu_local_registry *misaligned =
            (struct pros_cpu_local_registry *)(void *)(storage + 1u);
        memset(storage, 0xA5, sizeof(storage));
        CHECK(pros_cpu_local_init(misaligned, &topology) == PROS_CPU_LOCAL_EINVAL);
        CHECK(pros_cpu_local_validate(misaligned) == PROS_CPU_LOCAL_EINVAL);
        CHECK(pros_cpu_local_find_apic_id(misaligned, 7u, &logical_id) ==
              PROS_CPU_LOCAL_EINVAL);
        CHECK(pros_cpu_local_by_id(misaligned, 0u) == NULL);
        CHECK(pros_cpu_local_by_id_const(misaligned, 0u) == NULL);
        CHECK(storage[1] == 0xA5u);
    }
    CHECK(pros_cpu_local_init(NULL, &topology) == PROS_CPU_LOCAL_EINVAL);
    CHECK(pros_cpu_local_init(&registry, NULL) == PROS_CPU_LOCAL_EINVAL);
    CHECK(timer_stats_concurrency_test() == 0);
    puts("cpu_local_test: PASS");
    return 0;
}
