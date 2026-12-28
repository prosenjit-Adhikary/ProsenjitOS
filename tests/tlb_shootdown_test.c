#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "tlb_shootdown.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "tlb_shootdown_test:%d: %s\n", \
                __LINE__, #condition); \
        return 1; \
    } \
} while (0)

struct fake_transport {
    struct pros_cpu_local_registry *registry;
    uint32_t sends;
    uint32_t pauses;
    uint32_t invalidations;
    uint32_t drop_apic_id;
    uint32_t drop_count;
    uint32_t fail_apic_id;
    uint32_t fail_count;
    uint32_t ambiguous_apic_id;
    uint32_t ambiguous_count;
    uint64_t last_address;
};

static void fake_invalidate(void *context, uint64_t address)
{
    struct fake_transport *fake = context;
    ++fake->invalidations;
    fake->last_address = address;
}

static int fake_send(void *context, uint8_t apic_id, uint8_t vector)
{
    struct fake_transport *fake = context;
    struct pros_cpu_local *target = 0;

    ++fake->sends;
    if (vector != PROS_APIC_VECTOR_TLB_SHOOTDOWN)
        return -1;

    if (fake->drop_count != 0u && fake->drop_apic_id == apic_id) {
        --fake->drop_count;
        return 0;
    }

    /* Model a transport error before delivery; the ticket must stay live. */
    if (fake->fail_count != 0u && fake->fail_apic_id == apic_id) {
        --fake->fail_count;
        return -1;
    }

    for (uint32_t i = 0u; i < fake->registry->count; ++i) {
        if (fake->registry->cpus[i].apic_id == apic_id) {
            target = &fake->registry->cpus[i];
            break;
        }
    }
    if (!target)
        return -1;

    if (pros_cpu_local_tlb_request_handle(
            target, fake_invalidate, fake) != PROS_CPU_LOCAL_OK)
        return -1;

    /*
     * Model a post-send transport ambiguity: the target has executed INVLPG
     * and published its matching ACK, but the sender reports an error because
     * it cannot prove the ICR completion status.
     */
    if (fake->ambiguous_count != 0u &&
        fake->ambiguous_apic_id == apic_id) {
        --fake->ambiguous_count;
        return -1;
    }
    return 0;
}

static void fake_pause(void *context)
{
    struct fake_transport *fake = context;
    ++fake->pauses;
    __asm__ volatile ("pause");
}

static void registry_init(struct pros_cpu_local_registry *registry)
{
    memset(registry, 0, sizeof(*registry));
    registry->count = 3u;
    registry->bsp_index = 0u;

    for (uint32_t i = 0u; i < registry->count; ++i) {
        struct pros_cpu_local *cpu = &registry->cpus[i];
        cpu->logical_id = i;
        cpu->topology_index = i;
        cpu->apic_id = 10u + i;
        cpu->is_bsp = i == 0u ? 1u : 0u;
        cpu->self = (uint64_t)(uintptr_t)cpu;
        __atomic_store_n(&cpu->online, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&cpu->ipi_ready, i == 0u ? 0u : 1u,
                         __ATOMIC_RELEASE);
    }
}

static void transport_init(struct fake_transport *fake,
                           struct pros_cpu_local_registry *registry,
                           struct pros_tlb_shootdown_ops *ops)
{
    memset(fake, 0, sizeof(*fake));
    fake->registry = registry;
    ops->context = fake;
    ops->send_fixed_ipi = fake_send;
    ops->pause = fake_pause;
}

int main(void)
{
    struct pros_cpu_local_registry registry;
    struct pros_tlb_shootdown_ticket ticket;
    struct pros_tlb_shootdown_ops ops;
    struct fake_transport fake;

    registry_init(&registry);
    transport_init(&fake, &registry, &ops);
    memset(&ticket, 0, sizeof(ticket));

    /* A three-CPU snapshot excludes the sender and covers every peer. */
    CHECK(pros_tlb_shootdown_start(
              &registry, 0x7u, 0u, 0x4000u, &ticket) ==
          PROS_TLB_SHOOTDOWN_OK);
    CHECK(ticket.target_mask == 0x6u);
    CHECK(ticket.started_mask == 0x6u);
    CHECK(ticket.pending_mask == 0x6u);
    CHECK(ticket.generation[1] == 1u && ticket.generation[2] == 1u);
    CHECK(pros_tlb_shootdown_wait(&registry, &ticket, &ops, 8u) ==
          PROS_TLB_SHOOTDOWN_OK);
    CHECK(ticket.pending_mask == 0u);
    CHECK(fake.sends == 2u && fake.invalidations == 2u);
    CHECK(fake.last_address == 0x4000u);
    CHECK(registry.cpus[1].tlb_ipi_ack_generation == 1u);
    CHECK(registry.cpus[2].tlb_ipi_ack_generation == 1u);
    CHECK(registry.cpus[1].tlb_ipi_busy == 0u);
    CHECK(registry.cpus[2].tlb_ipi_busy == 0u);

    /* A not-ready AP yields a partial start without losing earlier tickets. */
    memset(&ticket, 0, sizeof(ticket));
    __atomic_store_n(&registry.cpus[2].ipi_ready, 0u, __ATOMIC_RELEASE);
    CHECK(pros_tlb_shootdown_start(
              &registry, 0x7u, 0u, 0x5000u, &ticket) ==
          PROS_TLB_SHOOTDOWN_ESTATE);
    CHECK(ticket.started_mask == 0x2u);
    CHECK(ticket.pending_mask == 0x2u);
    CHECK(pros_tlb_shootdown_wait(&registry, &ticket, &ops, 4u) ==
          PROS_TLB_SHOOTDOWN_EBUSY);
    CHECK(ticket.pending_mask == 0u);
    CHECK(registry.cpus[1].tlb_ipi_ack_generation == ticket.generation[1]);
    __atomic_store_n(&registry.cpus[2].ipi_ready, 1u, __ATOMIC_RELEASE);
    CHECK(pros_tlb_shootdown_start(
              &registry, 0x7u, 0u, 0x5000u, &ticket) ==
          PROS_TLB_SHOOTDOWN_OK);
    CHECK(ticket.started_mask == 0x6u);
    CHECK(pros_tlb_shootdown_wait(&registry, &ticket, &ops, 8u) ==
          PROS_TLB_SHOOTDOWN_OK);
    CHECK(ticket.pending_mask == 0u);

    /* Timeout quarantines the same generation; retry cannot allocate a new one. */
    memset(&ticket, 0, sizeof(ticket));
    fake.drop_apic_id = (uint32_t)registry.cpus[2].apic_id;
    fake.drop_count = 1u;
    CHECK(pros_tlb_shootdown_start(
              &registry, 0x7u, 0u, 0x6000u, &ticket) ==
          PROS_TLB_SHOOTDOWN_OK);
    CHECK(pros_tlb_shootdown_wait(&registry, &ticket, &ops, 4u) ==
          PROS_TLB_SHOOTDOWN_ETIMEOUT);
    CHECK(ticket.pending_mask == 0x4u);
    CHECK(registry.cpus[2].tlb_ipi_abandoned_generation ==
          ticket.generation[2]);
    CHECK(registry.cpus[2].tlb_ipi_busy == 1u);
    {
        uint64_t old_generation = ticket.generation[2];
        CHECK(pros_tlb_shootdown_wait(
                  &registry, &ticket, &ops, 8u) == PROS_TLB_SHOOTDOWN_OK);
        CHECK(ticket.pending_mask == 0u);
        CHECK(ticket.generation[2] == old_generation);
        CHECK(registry.cpus[2].tlb_ipi_ack_generation == old_generation);
        CHECK(registry.cpus[2].tlb_ipi_busy == 0u);
        CHECK(registry.cpus[2].tlb_ipi_abandoned_generation == 0u);
        CHECK(registry.cpus[1].tlb_ipi_busy == 0u);
        CHECK(registry.cpus[1].tlb_ipi_request_generation ==
              registry.cpus[1].tlb_ipi_ack_generation);
        CHECK(registry.cpus[1].tlb_ipi_abandoned_generation == 0u);
    }

    /*
     * A target may receive a delayed IPI after the initiating wait timed out,
     * but before the caller retries. The late ACK must retire the same
     * generation without sending a duplicate IPI or permitting address reuse.
     */
    memset(&ticket, 0, sizeof(ticket));
    fake.drop_apic_id = (uint32_t)registry.cpus[2].apic_id;
    fake.drop_count = 1u;
    {
        int start_rc = pros_tlb_shootdown_start(
            &registry, 0x7u, 0u, 0x65000u, &ticket);
        if (start_rc != PROS_TLB_SHOOTDOWN_OK) {
            fprintf(stderr,
                    "late-ACK start rc=%d cpu1 busy=%u req=%llu ack=%llu abandoned=%llu cpu2 busy=%u req=%llu ack=%llu abandoned=%llu\\n",
                    start_rc,
                    registry.cpus[1].tlb_ipi_busy,
                    (unsigned long long)registry.cpus[1].tlb_ipi_request_generation,
                    (unsigned long long)registry.cpus[1].tlb_ipi_ack_generation,
                    (unsigned long long)registry.cpus[1].tlb_ipi_abandoned_generation,
                    registry.cpus[2].tlb_ipi_busy,
                    (unsigned long long)registry.cpus[2].tlb_ipi_request_generation,
                    (unsigned long long)registry.cpus[2].tlb_ipi_ack_generation,
                    (unsigned long long)registry.cpus[2].tlb_ipi_abandoned_generation);
        }
        CHECK(start_rc == PROS_TLB_SHOOTDOWN_OK);
    }
    CHECK(pros_tlb_shootdown_wait(&registry, &ticket, &ops, 4u) ==
          PROS_TLB_SHOOTDOWN_ETIMEOUT);
    CHECK(ticket.pending_mask == 0x4u);
    {
        uint64_t late_generation = ticket.generation[2];
        uint64_t rejected_generation = 0xBADu;
        uint32_t sends_before_retry = fake.sends;

        CHECK(registry.cpus[2].tlb_ipi_busy == 1u);
        CHECK(registry.cpus[2].tlb_ipi_abandoned_generation ==
              late_generation);
        CHECK(pros_cpu_local_tlb_request_begin(
                  &registry.cpus[2], 0x66000u,
                  &rejected_generation) == PROS_CPU_LOCAL_EBUSY);
        CHECK(rejected_generation == 0xBADu);

        /* Deliver the delayed target interrupt after the timeout boundary. */
        CHECK(pros_cpu_local_tlb_request_handle(
                  &registry.cpus[2], fake_invalidate, &fake) ==
              PROS_CPU_LOCAL_OK);
        CHECK(registry.cpus[2].tlb_ipi_ack_generation == late_generation);
        CHECK(registry.cpus[2].tlb_ipi_busy == 2u);

        /*
         * Even though the ACK is visible, a different address-space sender
         * must not steal this generation before its original ticket retires.
         */
        CHECK(pros_cpu_local_tlb_request_begin(
                  &registry.cpus[2], 0x66000u,
                  &rejected_generation) == PROS_CPU_LOCAL_EBUSY);
        CHECK(rejected_generation == 0xBADu);
        CHECK(registry.cpus[2].tlb_ipi_request_generation == late_generation);
        CHECK(registry.cpus[2].tlb_ipi_ack_generation == late_generation);
        CHECK(registry.cpus[2].tlb_ipi_busy == 2u);

        /* The retry observes the ACK and retires without another IPI send. */
        CHECK(pros_tlb_shootdown_wait(
                  &registry, &ticket, &ops, 8u) == PROS_TLB_SHOOTDOWN_OK);
        CHECK(ticket.pending_mask == 0u);
        CHECK(ticket.generation[2] == late_generation);
        CHECK(fake.sends == sends_before_retry);
        CHECK(registry.cpus[2].tlb_ipi_busy == 0u);
        CHECK(registry.cpus[2].tlb_ipi_abandoned_generation == 0u);

        /* Only after original-ticket retirement may a later generation start. */
        {
            uint64_t next_generation = 0u;
            CHECK(pros_cpu_local_tlb_request_begin(
                      &registry.cpus[2], 0x66000u,
                      &next_generation) == PROS_CPU_LOCAL_OK);
            CHECK(next_generation == late_generation + 1u);
            CHECK(pros_cpu_local_tlb_request_handle(
                      &registry.cpus[2], fake_invalidate, &fake) ==
                  PROS_CPU_LOCAL_OK);
            CHECK(pros_cpu_local_tlb_request_finish(
                      &registry.cpus[2], next_generation, 0u) ==
                  PROS_CPU_LOCAL_OK);
        }
    }

    /*
     * A transport error must quarantine, not discard, the original generation.
     * The other target may ACK normally; the failed target remains pending and
     * is retried with the exact same generation on the next wait.
     */
    memset(&ticket, 0, sizeof(ticket));
    fake.fail_apic_id = (uint32_t)registry.cpus[2].apic_id;
    fake.fail_count = 1u;
    CHECK(pros_tlb_shootdown_start(
              &registry, 0x7u, 0u, 0xA000u, &ticket) ==
          PROS_TLB_SHOOTDOWN_OK);
    {
        uint64_t failed_generation = ticket.generation[2];
        CHECK(failed_generation != 0u);
        CHECK(pros_tlb_shootdown_wait(&registry, &ticket, &ops, 4u) ==
              PROS_TLB_SHOOTDOWN_ETRANSPORT);
        CHECK(ticket.started_mask == 0x6u);
        CHECK(ticket.pending_mask == 0x4u);
        CHECK(ticket.generation[2] == failed_generation);
        CHECK(registry.cpus[1].tlb_ipi_ack_generation ==
              ticket.generation[1]);
        CHECK(registry.cpus[1].tlb_ipi_busy == 0u);
        CHECK(registry.cpus[2].tlb_ipi_request_generation ==
              failed_generation);
        CHECK(registry.cpus[2].tlb_ipi_ack_generation !=
              failed_generation);
        CHECK(registry.cpus[2].tlb_ipi_abandoned_generation ==
              failed_generation);
        CHECK(registry.cpus[2].tlb_ipi_busy == 1u);

        CHECK(pros_tlb_shootdown_wait(&registry, &ticket, &ops, 8u) ==
              PROS_TLB_SHOOTDOWN_OK);
        CHECK(ticket.pending_mask == 0u);
        CHECK(ticket.generation[2] == failed_generation);
        CHECK(registry.cpus[2].tlb_ipi_ack_generation ==
              failed_generation);
        CHECK(registry.cpus[2].tlb_ipi_busy == 0u);
        CHECK(registry.cpus[2].tlb_ipi_abandoned_generation == 0u);
    }
    fake.fail_apic_id = 0u;
    fake.fail_count = 0u;

    /*
     * A post-send ambiguous return must not strand a generation when the
     * remote CPU has already completed INVLPG and published its ACK.
     */
    memset(&ticket, 0, sizeof(ticket));
    fake.ambiguous_apic_id = (uint32_t)registry.cpus[2].apic_id;
    fake.ambiguous_count = 1u;
    CHECK(pros_tlb_shootdown_start(
              &registry, 0x7u, 0u, 0xB000u, &ticket) ==
          PROS_TLB_SHOOTDOWN_OK);
    {
        uint64_t delivered_generation = ticket.generation[2];
        CHECK(pros_tlb_shootdown_wait(
                  &registry, &ticket, &ops, 8u) == PROS_TLB_SHOOTDOWN_OK);
        CHECK(ticket.pending_mask == 0u);
        CHECK(registry.cpus[2].tlb_ipi_request_generation ==
              delivered_generation);
        CHECK(registry.cpus[2].tlb_ipi_ack_generation ==
              delivered_generation);
        CHECK(registry.cpus[2].tlb_ipi_busy == 0u);
        CHECK(registry.cpus[2].tlb_ipi_abandoned_generation == 0u);
    }
    fake.ambiguous_apic_id = 0u;
    fake.ambiguous_count = 0u;

    /* Invalid snapshots and addresses never publish a target request. */
    memset(&ticket, 0, sizeof(ticket));
    CHECK(pros_tlb_shootdown_start(
              &registry, 0x8u, 0u, 0x7000u, &ticket) ==
          PROS_TLB_SHOOTDOWN_EINVAL);
    CHECK(ticket.magic == 0u);
    CHECK(pros_tlb_shootdown_start(
              &registry, 0x6u, 0u, 0x7000u, &ticket) ==
          PROS_TLB_SHOOTDOWN_EINVAL);
    CHECK(ticket.magic == 0u);
    CHECK(pros_tlb_shootdown_start(
              &registry, 0x7u, 0u, 0x7001u, &ticket) ==
          PROS_TLB_SHOOTDOWN_EINVAL);
    CHECK(ticket.magic == 0u);
    CHECK(pros_tlb_shootdown_start(
              &registry, 0x7u, 0u, 0x0000800000000000ULL, &ticket) ==
          PROS_TLB_SHOOTDOWN_EINVAL);
    CHECK(ticket.magic == 0u);

    /*
     * Isolate the reserved destination check from all other admission fields:
     * the target is otherwise a valid, IPI-ready online CPU.
     */
    __atomic_store_n(&registry.cpus[2].online, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&registry.cpus[2].ipi_ready, 1u, __ATOMIC_RELEASE);
    CHECK(registry.cpus[2].logical_id == 2u);
    CHECK(registry.cpus[2].topology_index == 2u);
    CHECK(registry.cpus[2].self ==
          (uint64_t)(uintptr_t)&registry.cpus[2]);
    CHECK(registry.cpus[2].tlb_ipi_busy == 0u);
    registry.cpus[2].apic_id = 0xFFu;
    memset(&ticket, 0, sizeof(ticket));
    {
        int broadcast_rc = pros_tlb_shootdown_start(
            &registry, 0x5u, 0u, 0x9000u, &ticket);
        if (broadcast_rc != PROS_TLB_SHOOTDOWN_EUNSUPPORTED) {
            fprintf(stderr,
                    "broadcast target admission returned %d (apic=%u online=%u ipi_ready=%u)\\n",
                    broadcast_rc, registry.cpus[2].apic_id,
                    __atomic_load_n(&registry.cpus[2].online, __ATOMIC_ACQUIRE),
                    __atomic_load_n(&registry.cpus[2].ipi_ready, __ATOMIC_ACQUIRE));
            return 1;
        }
    }
    CHECK(ticket.started_mask == 0u && ticket.pending_mask == 0u);
    registry.cpus[2].apic_id = 12u;

    /* Generation exhaustion fails closed without publishing a ticket bit. */
    registry.cpus[1].tlb_ipi_request_generation = UINT64_MAX;
    registry.cpus[1].tlb_ipi_ack_generation = UINT64_MAX;
    memset(&ticket, 0, sizeof(ticket));
    CHECK(pros_tlb_shootdown_start(
              &registry, 0x3u, 0u, 0x8000u, &ticket) ==
          PROS_TLB_SHOOTDOWN_ESTATE);
    CHECK(ticket.started_mask == 0u && ticket.pending_mask == 0u);
    registry.cpus[1].tlb_ipi_request_generation = 0u;
    registry.cpus[1].tlb_ipi_ack_generation = 0u;
    registry.cpus[1].tlb_ipi_virtual_address = 0u;

    puts("tlb_shootdown_test: PASS (active-mask fanout, all-target ACK, timeout quarantine, delayed late-ACK ticket ownership, same-generation retry, ambiguous post-delivery outcome and fail-closed validation)");
    return 0;
}
