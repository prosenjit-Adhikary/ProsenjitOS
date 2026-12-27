#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "smp_ipi.h"

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "smp_ipi_test:%d: %s\n", __LINE__, #x); return 1; \
} } while (0)

struct fake_irq_ops {
    uint64_t invalidated_address;
    uint32_t invalidations;
    uint32_t eois;
    uint32_t sends;
    uint32_t last_apic_id;
    uint32_t last_vector;
    uint8_t fail;
};

static void fake_invalidate(void *context, uint64_t address)
{
    struct fake_irq_ops *fake = (struct fake_irq_ops *)context;
    fake->invalidated_address = address;
    ++fake->invalidations;
}

static void fake_eoi(void *context)
{
    struct fake_irq_ops *fake = (struct fake_irq_ops *)context;
    ++fake->eois;
}

static int fake_send_reschedule(void *context, uint8_t apic_id,
                                uint8_t vector)
{
    struct fake_irq_ops *fake = (struct fake_irq_ops *)context;
    ++fake->sends;
    fake->last_apic_id = apic_id;
    fake->last_vector = vector;
    return fake->fail ? -1 : 0;
}

int main(void)
{
    struct pros_cpu_local cpu;
    struct fake_irq_ops fake;
    struct pros_smp_ipi_dispatch_ops ops;
    memset(&cpu, 0, sizeof(cpu));
    memset(&fake, 0, sizeof(fake));
    cpu.self = (uint64_t)(uintptr_t)&cpu;
    cpu.online = 1u;
    cpu.ipi_ready = 1u;

    ops.context = &fake;
    ops.invalidate_page = fake_invalidate;
    ops.eoi = fake_eoi;

    /* A pending TLB request is invalidated before its ACK is published. */
    cpu.tlb_ipi_busy = 1u;
    cpu.tlb_ipi_request_generation = 7u;
    cpu.tlb_ipi_ack_generation = 6u;
    cpu.tlb_ipi_virtual_address = 0x0000000000400000ULL;
    CHECK(pros_smp_ipi_dispatch_local(
              &cpu, PROS_APIC_VECTOR_TLB_SHOOTDOWN, &ops) ==
          PROS_SMP_IPI_OK);
    CHECK(fake.invalidations == 1u);
    CHECK(fake.invalidated_address == 0x0000000000400000ULL);
    CHECK(cpu.tlb_ipi_ack_generation == 7u);
    CHECK(cpu.tlb_ipi_invalidation_count == 1u);
    CHECK(fake.eois == 1u);

    CHECK(pros_cpu_local_tlb_request_finish(&cpu, 7u, 0u) ==
          PROS_CPU_LOCAL_OK);

    /* Duplicate/stale delivery acknowledges the vector but never repeats
     * the completed generation's INVLPG operation. */
    CHECK(pros_smp_ipi_dispatch_local(
              &cpu, PROS_APIC_VECTOR_TLB_SHOOTDOWN, &ops) ==
          PROS_SMP_IPI_EALREADY);
    CHECK(fake.invalidations == 1u);
    CHECK(fake.eois == 2u);

    /* A request abandoned by its owner becomes busy=2 only after the late ACK. */
    cpu.tlb_ipi_busy = 1u;
    cpu.tlb_ipi_request_generation = 8u;
    cpu.tlb_ipi_ack_generation = 7u;
    cpu.tlb_ipi_abandoned_generation = 8u;
    cpu.tlb_ipi_virtual_address = 0x0000000000401000ULL;
    CHECK(pros_smp_ipi_dispatch_local(
              &cpu, PROS_APIC_VECTOR_TLB_SHOOTDOWN, &ops) ==
          PROS_SMP_IPI_OK);
    CHECK(cpu.tlb_ipi_ack_generation == 8u);
    CHECK(cpu.tlb_ipi_busy == 2u);
    CHECK(cpu.tlb_ipi_abandoned_generation == 8u);
    CHECK(pros_cpu_local_tlb_request_finish(&cpu, 8u, 1u) ==
          PROS_CPU_LOCAL_OK);
    CHECK(fake.invalidations == 2u);
    CHECK(fake.invalidated_address == 0x0000000000401000ULL);
    CHECK(fake.eois == 3u);

    /* Non-canonical/non-page-aligned request data is rejected and not ACKed. */
    cpu.tlb_ipi_busy = 1u;
    cpu.tlb_ipi_request_generation = 9u;
    cpu.tlb_ipi_ack_generation = 8u;
    cpu.tlb_ipi_abandoned_generation = 0u;
    cpu.tlb_ipi_virtual_address = 0x0000800000000000ULL;
    CHECK(pros_smp_ipi_dispatch_local(
              &cpu, PROS_APIC_VECTOR_TLB_SHOOTDOWN, &ops) ==
          PROS_SMP_IPI_EFORMAT);
    CHECK(cpu.tlb_ipi_ack_generation == 8u);
    CHECK(fake.invalidations == 2u);
    CHECK(fake.eois == 4u);

    cpu.tlb_ipi_virtual_address = 0x0000000000401001ULL;
    CHECK(pros_smp_ipi_dispatch_local(
              &cpu, PROS_APIC_VECTOR_TLB_SHOOTDOWN, &ops) ==
          PROS_SMP_IPI_EFORMAT);
    CHECK(cpu.tlb_ipi_ack_generation == 8u);
    CHECK(fake.invalidations == 2u);
    CHECK(fake.eois == 5u);

    /* The reschedule vector publishes only a per-CPU pending bit. It does
     * not run the scheduler from the hard-IPI receive path. */
    CHECK(cpu.reschedule_pending == 0u);
    CHECK(pros_smp_ipi_dispatch_local(
              &cpu, PROS_APIC_VECTOR_RESCHEDULE, &ops) ==
          PROS_SMP_IPI_OK);
    CHECK(__atomic_load_n(&cpu.reschedule_pending, __ATOMIC_ACQUIRE) == 1u);
    CHECK(pros_smp_ipi_take_reschedule_local(&cpu) == 1);
    CHECK(__atomic_load_n(&cpu.reschedule_pending, __ATOMIC_ACQUIRE) == 0u);
    CHECK(pros_smp_ipi_take_reschedule_local(&cpu) == 0);

    /* Offline/not-ready CPUs retain the request instead of scheduling. */
    cpu.reschedule_pending = 1u;
    cpu.ipi_ready = 0u;
    CHECK(pros_smp_ipi_take_reschedule_local(&cpu) == 0);
    CHECK(cpu.reschedule_pending == 1u);
    cpu.ipi_ready = 1u;
    cpu.online = 0u;
    CHECK(pros_smp_ipi_take_reschedule_local(&cpu) == 0);
    CHECK(cpu.reschedule_pending == 1u);
    cpu.online = 1u;
    CHECK(pros_smp_ipi_take_reschedule_local(&cpu) == 1);
    CHECK(cpu.reschedule_pending == 0u);
    CHECK(fake.eois == 6u);

    CHECK(pros_smp_ipi_dispatch_local(&cpu, 0x44u, &ops) ==
          PROS_SMP_IPI_EUNSUPPORTED);
    CHECK(fake.eois == 7u);
    CHECK(cpu.smp_ipi_entry_count == 7u);
    CHECK(cpu.smp_ipi_eoi_count == 7u);

    /* Remote reschedule sends are physical-unicast and publish pending first. */
    {
        struct pros_cpu_local_registry registry;
        struct pros_smp_ipi_send_ops send_ops;
        struct fake_irq_ops send_fake;
        uint32_t sent = 0u;

        memset(&registry, 0, sizeof(registry));
        memset(&send_fake, 0, sizeof(send_fake));
        registry.count = 3u;
        for (uint32_t i = 0u; i < registry.count; ++i) {
            struct pros_cpu_local *peer = &registry.cpus[i];
            peer->logical_id = i;
            peer->topology_index = i;
            peer->apic_id = 20u + i;
            peer->self = (uint64_t)(uintptr_t)peer;
            peer->online = 1u;
            peer->ipi_ready = 1u;
        }
        send_ops.context = &send_fake;
        send_ops.send_fixed_ipi = fake_send_reschedule;

        CHECK(pros_smp_ipi_send_reschedule_local(
                  &registry, 0u, 1u, &send_ops) == PROS_SMP_IPI_OK);
        CHECK(registry.cpus[1].reschedule_pending == 1u);
        CHECK(send_fake.sends == 1u);
        CHECK(send_fake.last_apic_id == 21u);
        CHECK(send_fake.last_vector == PROS_APIC_VECTOR_RESCHEDULE);

        /* Repeated requests keep one bit set but safely re-notify the peer. */
        CHECK(pros_smp_ipi_send_reschedule_local(
                  &registry, 0u, 1u, &send_ops) == PROS_SMP_IPI_OK);
        CHECK(send_fake.sends == 2u);
        CHECK(registry.cpus[1].reschedule_pending == 1u);

        CHECK(pros_smp_ipi_send_reschedule_local(
                  &registry, 0u, 0u, &send_ops) == PROS_SMP_IPI_OK);
        CHECK(registry.cpus[0].reschedule_pending == 1u);
        CHECK(send_fake.sends == 2u);

        CHECK(pros_smp_ipi_send_reschedule_all_local(
                  &registry, 0u, &send_ops, &sent) == PROS_SMP_IPI_OK);
        CHECK(sent == 2u);
        CHECK(send_fake.sends == 4u);

        registry.cpus[2].ipi_ready = 0u;
        sent = 99u;
        CHECK(pros_smp_ipi_send_reschedule_all_local(
                  &registry, 0u, &send_ops, &sent) == PROS_SMP_IPI_OK);
        CHECK(sent == 1u);
        CHECK(send_fake.sends == 5u);

        registry.cpus[2].ipi_ready = 1u;
        registry.cpus[2].reschedule_pending = 0u;
        registry.cpus[2].apic_id = 0xFFu;
        CHECK(pros_smp_ipi_send_reschedule_local(
                  &registry, 0u, 2u, &send_ops) ==
              PROS_SMP_IPI_EUNSUPPORTED);
        CHECK(registry.cpus[2].reschedule_pending == 0u);

        send_fake.fail = 1u;
        CHECK(pros_smp_ipi_send_reschedule_local(
                  &registry, 0u, 1u, &send_ops) ==
              PROS_SMP_IPI_ETRANSPORT);
        CHECK(registry.cpus[1].reschedule_pending == 1u);
        send_fake.fail = 0u;
    }

    puts("smp_ipi_test: PASS (TLB invalidate-before-ACK, duplicate suppression, late-ACK quarantine, fail-closed VA validation, gated physical-unicast reschedule sender/receiver and exactly-once EOI)");
    return 0;
}
