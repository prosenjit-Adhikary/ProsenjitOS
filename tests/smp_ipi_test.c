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

    puts("smp_ipi_test: PASS (TLB invalidate-before-ACK, duplicate suppression, late-ACK quarantine, fail-closed VA validation, reschedule publication and exactly-once EOI)");
    return 0;
}
