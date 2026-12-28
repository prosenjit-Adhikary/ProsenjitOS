#include "smp_ipi.h"

static int pros_smp_ipi_address_valid(uint64_t address)
{
    uint64_t upper = address >> 48;
    uint8_t sign = (uint8_t)((address >> 47) & 1u);

    if (address == 0u || (address & 0xFFFu) != 0u)
        return 0;
    return sign ? upper == 0xFFFFu : upper == 0u;
}

struct pros_smp_ipi_tlb_completion {
    struct pros_cpu_local *cpu;
    const struct pros_smp_ipi_dispatch_ops *ops;
    uint8_t eoi_completed;
};

/*
 * A TLB generation is not complete until the target has both invalidated the
 * page and issued LAPIC EOI. Keep EOI inside the request callback so the
 * release-published ACK cannot let the sender reclaim/reuse state too early.
 */
static void pros_smp_ipi_invalidate_and_eoi(void *context,
                                            uint64_t virtual_address)
{
    struct pros_smp_ipi_tlb_completion *completion = context;
    completion->ops->invalidate_page(completion->ops->context,
                                     virtual_address);
    completion->ops->eoi(completion->ops->context);
    __atomic_fetch_add(&completion->cpu->smp_ipi_eoi_count, 1u,
                       __ATOMIC_RELAXED);
    completion->eoi_completed = 1u;
}

int pros_smp_ipi_dispatch_local(
    struct pros_cpu_local *cpu, uint8_t vector,
    const struct pros_smp_ipi_dispatch_ops *ops)
{
    int result = PROS_SMP_IPI_EUNSUPPORTED;
    uint8_t eoi_completed = 0u;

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

        if (busy == 0u || busy == 2u || busy == 3u ||
            generation == 0u || generation == acknowledged) {
            /* Completed, quarantined, or currently-owned duplicate delivery. */
            result = PROS_SMP_IPI_EALREADY;
        } else if (busy != 1u ||
                   (abandoned != 0u && abandoned != generation) ||
                   !pros_smp_ipi_address_valid(address)) {
            result = PROS_SMP_IPI_EFORMAT;
        } else {
            struct pros_smp_ipi_tlb_completion completion = {
                .cpu = cpu,
                .ops = ops,
                .eoi_completed = 0u
            };
            int rc = pros_cpu_local_tlb_request_handle(
                cpu, pros_smp_ipi_invalidate_and_eoi, &completion);
            eoi_completed = completion.eoi_completed;
            result = rc == PROS_CPU_LOCAL_OK ? PROS_SMP_IPI_OK :
                     rc == PROS_CPU_LOCAL_EBUSY ? PROS_SMP_IPI_EALREADY :
                     PROS_SMP_IPI_EFORMAT;
        }
    } else if (vector == PROS_APIC_VECTOR_RESCHEDULE) {
        __atomic_store_n(&cpu->reschedule_pending, 1u, __ATOMIC_RELEASE);
        result = PROS_SMP_IPI_OK;
    }

    /*
     * A received fixed IPI must be retired even when its payload is stale or
     * rejected. The successful TLB owner already EOI'd before publishing ACK.
     */
    if (!eoi_completed) {
        ops->eoi(ops->context);
        __atomic_fetch_add(&cpu->smp_ipi_eoi_count, 1u, __ATOMIC_RELAXED);
    }
    return result;
}

static int pros_smp_ipi_registry_cpu(
    const struct pros_cpu_local_registry *registry, uint32_t logical_id,
    uint8_t require_ipi_ready, const struct pros_cpu_local **cpu_out)
{
    const struct pros_cpu_local *cpu;
    if (!registry || !cpu_out || registry->count == 0u ||
        registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS ||
        logical_id >= registry->count ||
        logical_id >= PROS_CPU_TOPOLOGY_MAX_CPUS)
        return PROS_SMP_IPI_EINVAL;
    cpu = &registry->cpus[logical_id];
    if (cpu->logical_id != logical_id ||
        cpu->topology_index != logical_id ||
        cpu->self != (uint64_t)(uintptr_t)cpu ||
        __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 1u)
        return PROS_SMP_IPI_ESTATE;
    if (require_ipi_ready &&
        __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 1u)
        return PROS_SMP_IPI_ESTATE;
    if (cpu->apic_id >= 0xFFu)
        return PROS_SMP_IPI_EUNSUPPORTED;
    *cpu_out = cpu;
    return PROS_SMP_IPI_OK;
}

int pros_smp_ipi_send_reschedule_local(
    const struct pros_cpu_local_registry *registry,
    uint32_t sender_logical_id, uint32_t target_logical_id,
    const struct pros_smp_ipi_send_ops *ops)
{
    const struct pros_cpu_local *sender;
    const struct pros_cpu_local *target;
    int rc;

    if (!ops || !ops->send_fixed_ipi ||
        sender_logical_id >= PROS_CPU_TOPOLOGY_MAX_CPUS ||
        target_logical_id >= PROS_CPU_TOPOLOGY_MAX_CPUS)
        return PROS_SMP_IPI_EINVAL;

    rc = pros_smp_ipi_registry_cpu(registry, sender_logical_id, 0u,
                                   &sender);
    if (rc != PROS_SMP_IPI_OK)
        return rc;
    rc = pros_smp_ipi_registry_cpu(registry, target_logical_id, 1u,
                                   &target);
    if (rc != PROS_SMP_IPI_OK)
        return rc;

    /* A local wake is serviced by the caller's next scheduler boundary. */
    if (sender == target) {
        __atomic_store_n((volatile uint32_t *)&target->reschedule_pending,
                         1u, __ATOMIC_RELEASE);
        return PROS_SMP_IPI_OK;
    }

    /*
     * Publish before touching the ICR. If delivery is ambiguous, the request
     * remains pending and a later wake/timer boundary may safely retry it.
     */
    __atomic_store_n((volatile uint32_t *)&target->reschedule_pending,
                     1u, __ATOMIC_RELEASE);
    if (ops->send_fixed_ipi(
            ops->context, (uint8_t)target->apic_id,
            PROS_APIC_VECTOR_RESCHEDULE) != 0)
        return PROS_SMP_IPI_ETRANSPORT;
    return PROS_SMP_IPI_OK;
}

int pros_smp_ipi_send_reschedule_all_local(
    const struct pros_cpu_local_registry *registry,
    uint32_t sender_logical_id,
    const struct pros_smp_ipi_send_ops *ops,
    uint32_t *sent_count_out)
{
    const struct pros_cpu_local *sender;
    uint32_t sent = 0u;
    int transport_error = 0;
    int rc;

    if (!sent_count_out || !ops || !ops->send_fixed_ipi)
        return PROS_SMP_IPI_EINVAL;
    *sent_count_out = 0u;
    rc = pros_smp_ipi_registry_cpu(registry, sender_logical_id, 0u,
                                   &sender);
    if (rc != PROS_SMP_IPI_OK)
        return rc;

    for (uint32_t i = 0u; i < registry->count; ++i) {
        const struct pros_cpu_local *target = &registry->cpus[i];
        if (target == sender)
            continue;
        if (__atomic_load_n(&target->online, __ATOMIC_ACQUIRE) != 1u ||
            __atomic_load_n(&target->ipi_ready, __ATOMIC_ACQUIRE) != 1u)
            continue;
        rc = pros_smp_ipi_send_reschedule_local(
            registry, sender_logical_id, i, ops);
        if (rc == PROS_SMP_IPI_OK)
            ++sent;
        else if (rc == PROS_SMP_IPI_ETRANSPORT)
            transport_error = 1;
        else
            return rc;
    }

    *sent_count_out = sent;
    return transport_error ? PROS_SMP_IPI_ETRANSPORT : PROS_SMP_IPI_OK;
}

int pros_smp_ipi_take_reschedule_local(struct pros_cpu_local *cpu)
{
    uint32_t pending;

    if (!cpu)
        return PROS_SMP_IPI_EINVAL;
    /*
     * Do not consume a request until this CPU is fully admitted to execution
     * and has a working local IPI/EOI path. A late delivery can be retried.
     */
    if (__atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 1u ||
        __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 1u)
        return 0;

    pending = __atomic_exchange_n(&cpu->reschedule_pending, 0u,
                                  __ATOMIC_ACQ_REL);
    if (pending > 1u)
        return PROS_SMP_IPI_EFORMAT;
    return (int)pending;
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

static int pros_smp_ipi_hardware_send_fixed(
    void *context, uint8_t destination_apic_id, uint8_t vector)
{
    const struct pros_apic_lapic_probe *probe =
        (const struct pros_apic_lapic_probe *)context;
    if (!probe || !probe->virtual_address ||
        vector != PROS_APIC_VECTOR_RESCHEDULE)
        return PROS_APIC_EUNSUPPORTED;
    return pros_apic_send_ipi(
        probe, destination_apic_id, PROS_APIC_IPI_FIXED,
        vector, 1u, 0u);
}

int pros_smp_ipi_kick_online_cpus(void)
{
    struct pros_cpu_local *current = kernel_cpu_current_local();
    struct pros_cpu_local_registry *registry = kernel_cpu_local_registry();
    const struct pros_apic_lapic_probe *probe = kernel_cpu_lapic_probe();
    struct pros_smp_ipi_send_ops ops;
    uint32_t sent_count = 0u;

    if (!current || !registry)
        return PROS_SMP_IPI_ESTATE;
    /* No peer is schedulable yet; do not require a transport for BSP-only boot. */
    {
        uint8_t has_peer = 0u;
        for (uint32_t i = 0u; i < registry->count; ++i) {
            const struct pros_cpu_local *cpu = &registry->cpus[i];
            if (cpu != current &&
                __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) == 1u &&
                __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) == 1u) {
                has_peer = 1u;
                break;
            }
        }
        if (!has_peer)
            return PROS_SMP_IPI_OK;
    }
    if (!probe || !probe->virtual_address)
        return PROS_SMP_IPI_ESTATE;
    ops.context = (void *)probe;
    ops.send_fixed_ipi = pros_smp_ipi_hardware_send_fixed;
    return pros_smp_ipi_send_reschedule_all_local(
        registry, current->logical_id, &ops, &sent_count);
}

int pros_smp_ipi_take_reschedule(void)
{
    return pros_smp_ipi_take_reschedule_local(kernel_cpu_current_local());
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
