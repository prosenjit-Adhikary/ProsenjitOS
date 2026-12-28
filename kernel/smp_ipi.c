#include "smp_ipi.h"

static int pros_smp_ipi_address_valid(uint64_t address)
{
    uint64_t upper = address >> 48;
    uint8_t sign = (uint8_t)((address >> 47) & 1u);

    if (address == 0u || (address & 0xFFFu) != 0u)
        return 0;
    return sign ? upper == 0xFFFFu : upper == 0u;
}

int pros_smp_ipi_dispatch_local(
    struct pros_cpu_local *cpu, uint8_t vector,
    const struct pros_smp_ipi_dispatch_ops *ops)
{
    int result = PROS_SMP_IPI_EUNSUPPORTED;

    if (!cpu || !ops || !ops->invalidate_page || !ops->eoi)
        return PROS_SMP_IPI_EINVAL;

    __atomic_fetch_add(&cpu->smp_ipi_entry_count, 1u, __ATOMIC_RELAXED);

    if (vector == PROS_APIC_VECTOR_TLB_SHOOTDOWN) {
        uint32_t busy = __atomic_load_n(&cpu->tlb_ipi_busy,
                                        __ATOMIC_ACQUIRE);
        uint64_t generation = __atomic_load_n(
            &cpu->tlb_ipi_request_generation, __ATOMIC_ACQUIRE);
        uint64_t acknowledged = __atomic_load_n(
            &cpu->tlb_ipi_ack_generation, __ATOMIC_ACQUIRE);
        uint64_t abandoned = __atomic_load_n(
            &cpu->tlb_ipi_abandoned_generation, __ATOMIC_ACQUIRE);
        uint64_t address = __atomic_load_n(
            &cpu->tlb_ipi_virtual_address, __ATOMIC_ACQUIRE);

        if (busy == 0u || busy == 2u || generation == 0u ||
            generation == acknowledged) {
            result = PROS_SMP_IPI_EALREADY;
        } else if (busy != 1u ||
                   (abandoned != 0u && abandoned != generation) ||
                   !pros_smp_ipi_address_valid(address)) {
            result = PROS_SMP_IPI_EFORMAT;
        } else {
            /*
             * Complete the local translation invalidation before publishing
             * the generation acknowledgement with release ordering.
             */
            ops->invalidate_page(ops->context, address);
            __atomic_store_n(&cpu->tlb_ipi_ack_generation,
                             generation, __ATOMIC_RELEASE);
            __atomic_fetch_add(&cpu->tlb_ipi_invalidation_count,
                               1u, __ATOMIC_RELAXED);

            /*
             * busy=2 is the durable late-ACK state: the request owner already
             * abandoned this generation. A later collector must observe the
             * matching ACK before clearing the quarantine state.
             *
             * CAS prevents racing the sender, which may observe the ACK and
             * clear busy=1 itself before this handler publishes busy=2.
             */
            if (abandoned == generation) {
                uint32_t expected = 1u;
                (void)__atomic_compare_exchange_n(
                    &cpu->tlb_ipi_busy, &expected, 2u, 0,
                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            }
            result = PROS_SMP_IPI_OK;
        }
    } else if (vector == PROS_APIC_VECTOR_RESCHEDULE) {
        __atomic_store_n(&cpu->reschedule_pending, 1u, __ATOMIC_RELEASE);
        result = PROS_SMP_IPI_OK;
    }

    /* A received fixed IPI must be retired even when its payload is stale. */
    ops->eoi(ops->context);
    __atomic_fetch_add(&cpu->smp_ipi_eoi_count, 1u, __ATOMIC_RELAXED);
    return result;
}

#ifndef PROSENJIT_HOST_TEST
#include "kernel_cpu.h"

static void pros_smp_ipi_invalidate_page(void *context,
                                         uint64_t virtual_address)
{
    (void)context;
    __asm__ volatile ("invlpg (%0)" : : "r"((void *)(uintptr_t)virtual_address)
                      : "memory");
}

static void pros_smp_ipi_lapic_eoi(void *context)
{
    const struct pros_apic_lapic_probe *probe =
        (const struct pros_apic_lapic_probe *)context;
    if (probe && probe->virtual_address)
        pros_apic_lapic_eoi(
            (volatile uint32_t *)(uintptr_t)probe->virtual_address);
}

void pros_smp_ipi_dispatch(uint64_t vector)
{
    const struct pros_apic_lapic_probe *probe =
        kernel_cpu_lapic_probe();
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    struct pros_smp_ipi_dispatch_ops ops;
    uint32_t ready;

    /* Without a validated local mapping there is no safe EOI target. */
    if (!probe || !probe->virtual_address)
        return;

    if (!cpu) {
        pros_apic_lapic_eoi(
            (volatile uint32_t *)(uintptr_t)probe->virtual_address);
        return;
    }

    ready = __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE);
    if (ready != 1u) {
        __atomic_fetch_add(&cpu->smp_ipi_entry_count, 1u,
                           __ATOMIC_RELAXED);
        pros_apic_lapic_eoi(
            (volatile uint32_t *)(uintptr_t)probe->virtual_address);
        __atomic_fetch_add(&cpu->smp_ipi_eoi_count, 1u,
                           __ATOMIC_RELAXED);
        return;
    }

    ops.context = (void *)probe;
    ops.invalidate_page = pros_smp_ipi_invalidate_page;
    ops.eoi = pros_smp_ipi_lapic_eoi;
    (void)pros_smp_ipi_dispatch_local(cpu, (uint8_t)vector, &ops);
}
#endif
