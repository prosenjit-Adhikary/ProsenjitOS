#include "tlb_shootdown.h"

static int tlb_shootdown_address_valid(uint64_t address)
{
    uint64_t upper = address >> 48;
    uint8_t sign = (uint8_t)((address >> 47) & 1u);

    if (address == 0u || (address & 0xFFFu) != 0u)
        return 0;
    return sign ? upper == 0xFFFFu : upper == 0u;
}

static uint64_t tlb_shootdown_valid_mask(uint32_t count)
{
    return count == 64u ? UINT64_MAX : ((1ULL << count) - 1u);
}

static int tlb_shootdown_cpu_valid(
    const struct pros_cpu_local_registry *registry, uint32_t logical_id,
    uint8_t require_ipi_ready, const struct pros_cpu_local **cpu_out)
{
    const struct pros_cpu_local *cpu;

    if (!registry || logical_id >= registry->count ||
        logical_id >= PROS_CPU_TOPOLOGY_MAX_CPUS)
        return PROS_TLB_SHOOTDOWN_EINVAL;

    cpu = &registry->cpus[logical_id];
    if (cpu->logical_id != logical_id ||
        cpu->topology_index != logical_id ||
        cpu->self != (uint64_t)(uintptr_t)cpu ||
        __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 1u)
        return PROS_TLB_SHOOTDOWN_ESTATE;

    if (require_ipi_ready &&
        __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 1u)
        return PROS_TLB_SHOOTDOWN_ESTATE;

    /* 0xFF is the xAPIC broadcast destination, never a unicast target. */
    if (cpu->apic_id >= 0xFFu)
        return PROS_TLB_SHOOTDOWN_EUNSUPPORTED;

    *cpu_out = cpu;
    return PROS_TLB_SHOOTDOWN_OK;
}

int pros_tlb_shootdown_start(
    const struct pros_cpu_local_registry *registry,
    uint64_t active_cpu_mask, uint32_t initiator_cpu_id,
    uint64_t virtual_address,
    struct pros_tlb_shootdown_ticket *ticket)
{
    const struct pros_cpu_local *initiator;
    uint64_t valid_mask;
    uint64_t initiator_bit;
    uint64_t targets;

    if (!registry || !ticket || !tlb_shootdown_address_valid(virtual_address) ||
        registry->count == 0u ||
        registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS ||
        initiator_cpu_id >= registry->count)
        return PROS_TLB_SHOOTDOWN_EINVAL;

    valid_mask = tlb_shootdown_valid_mask(registry->count);
    initiator_bit = 1ULL << initiator_cpu_id;
    if ((active_cpu_mask & ~valid_mask) != 0u ||
        (active_cpu_mask & initiator_bit) == 0u)
        return PROS_TLB_SHOOTDOWN_EINVAL;

    if (tlb_shootdown_cpu_valid(registry, initiator_cpu_id, 0u,
                                &initiator) != PROS_TLB_SHOOTDOWN_OK)
        return PROS_TLB_SHOOTDOWN_ESTATE;

    targets = active_cpu_mask & ~initiator_bit;
    if (ticket->magic == 0u) {
        ticket->magic = PROS_TLB_SHOOTDOWN_TICKET_MAGIC;
        ticket->initiator_cpu_id = initiator_cpu_id;
        ticket->virtual_address = virtual_address;
        ticket->target_mask = targets;
        ticket->started_mask = 0u;
        ticket->pending_mask = 0u;
        for (uint32_t i = 0u; i < PROS_CPU_TOPOLOGY_MAX_CPUS; ++i)
            ticket->generation[i] = 0u;
    } else if (ticket->magic != PROS_TLB_SHOOTDOWN_TICKET_MAGIC ||
               ticket->initiator_cpu_id != initiator_cpu_id ||
               ticket->virtual_address != virtual_address ||
               ticket->target_mask != targets ||
               (ticket->started_mask & ~ticket->target_mask) != 0u ||
               (ticket->pending_mask & ~ticket->started_mask) != 0u) {
        return PROS_TLB_SHOOTDOWN_EINVAL;
    }

    for (uint32_t i = 0u; i < registry->count; ++i) {
        const struct pros_cpu_local *cpu;
        uint64_t bit = 1ULL << i;
        uint64_t generation = 0u;
        int rc;

        if (!(targets & bit) || (ticket->started_mask & bit))
            continue;

        rc = tlb_shootdown_cpu_valid(registry, i, 1u, &cpu);
        if (rc != PROS_TLB_SHOOTDOWN_OK)
            return rc;

        rc = pros_cpu_local_tlb_request_begin(
            (struct pros_cpu_local *)(uintptr_t)cpu,
            virtual_address, &generation);
        if (rc == PROS_CPU_LOCAL_EBUSY)
            return PROS_TLB_SHOOTDOWN_EBUSY;
        if (rc == PROS_CPU_LOCAL_EOVERFLOW)
            return PROS_TLB_SHOOTDOWN_ESTATE;
        if (rc != PROS_CPU_LOCAL_OK)
            return PROS_TLB_SHOOTDOWN_ESTATE;

        ticket->generation[i] = generation;
        ticket->started_mask |= bit;
        ticket->pending_mask |= bit;
    }

    return ticket->started_mask == ticket->target_mask
        ? PROS_TLB_SHOOTDOWN_OK : PROS_TLB_SHOOTDOWN_EBUSY;
}

int pros_tlb_shootdown_wait(
    const struct pros_cpu_local_registry *registry,
    struct pros_tlb_shootdown_ticket *ticket,
    const struct pros_tlb_shootdown_ops *ops,
    uint32_t poll_limit)
{
    int transport_error = 0;

    if (!registry || !ticket || !ops || !ops->send_fixed_ipi ||
        !ops->pause || poll_limit == 0u ||
        ticket->magic != PROS_TLB_SHOOTDOWN_TICKET_MAGIC ||
        registry->count == 0u ||
        registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS ||
        ticket->initiator_cpu_id >= registry->count ||
        (ticket->started_mask & ~ticket->target_mask) != 0u ||
        (ticket->pending_mask & ~ticket->started_mask) != 0u)
        return PROS_TLB_SHOOTDOWN_EINVAL;

    if (ticket->pending_mask == 0u)
        return ticket->started_mask == ticket->target_mask
            ? PROS_TLB_SHOOTDOWN_OK : PROS_TLB_SHOOTDOWN_EBUSY;

    /*
     * Resend exactly the outstanding generation. A duplicate delivery is
     * harmless: the receiver suppresses an already-ACKed generation and EOI
     * still retires the vector. Never create a new generation on retry.
     */
    for (uint32_t i = 0u; i < registry->count; ++i) {
        const struct pros_cpu_local *cpu;
        uint64_t bit = 1ULL << i;
        uint64_t generation;
        uint64_t acknowledged;
        int rc;

        if (!(ticket->pending_mask & bit))
            continue;

        rc = tlb_shootdown_cpu_valid(registry, i, 1u, &cpu);
        if (rc != PROS_TLB_SHOOTDOWN_OK)
            return rc;

        generation = ticket->generation[i];
        if (generation == 0u)
            return PROS_TLB_SHOOTDOWN_ESTATE;

        acknowledged = __atomic_load_n(
            &cpu->tlb_ipi_ack_generation, __ATOMIC_ACQUIRE);
        if (acknowledged == generation)
            continue;

        if (__atomic_load_n(&cpu->tlb_ipi_request_generation,
                            __ATOMIC_ACQUIRE) != generation)
            return PROS_TLB_SHOOTDOWN_ESTATE;

        if (ops->send_fixed_ipi(
                ops->context, (uint8_t)cpu->apic_id,
                PROS_APIC_VECTOR_TLB_SHOOTDOWN) != 0) {
            transport_error = 1;
            (void)pros_cpu_local_tlb_request_finish(
                (struct pros_cpu_local *)(uintptr_t)cpu, generation, 1u);
        }
    }

    for (uint32_t attempt = 0u; attempt < poll_limit; ++attempt) {
        for (uint32_t i = 0u; i < registry->count; ++i) {
            const struct pros_cpu_local *cpu;
            uint64_t bit = 1ULL << i;
            uint64_t generation;
            uint64_t acknowledged;

            if (!(ticket->pending_mask & bit))
                continue;

            if (tlb_shootdown_cpu_valid(registry, i, 1u, &cpu) !=
                PROS_TLB_SHOOTDOWN_OK)
                continue;

            generation = ticket->generation[i];
            acknowledged = __atomic_load_n(
                &cpu->tlb_ipi_ack_generation, __ATOMIC_ACQUIRE);
            if (acknowledged != generation)
                continue;

            if (pros_cpu_local_tlb_request_finish(
                    (struct pros_cpu_local *)(uintptr_t)cpu,
                    generation, 0u) == PROS_CPU_LOCAL_OK)
                ticket->pending_mask &= ~bit;
        }

        if (ticket->pending_mask == 0u)
            return ticket->started_mask == ticket->target_mask
                ? PROS_TLB_SHOOTDOWN_OK : PROS_TLB_SHOOTDOWN_EBUSY;

        ops->pause(ops->context);
    }

    /*
     * Timeout does not cancel a remote invalidate. Mark each remaining
     * generation abandoned and retain its pending bit/resource ownership.
     * A later wait() resends that same generation and can retire it only
     * after the matching ACK is observed.
     */
    for (uint32_t i = 0u; i < registry->count; ++i) {
        const struct pros_cpu_local *cpu;
        uint64_t bit = 1ULL << i;
        uint64_t generation;

        if (!(ticket->pending_mask & bit))
            continue;
        if (tlb_shootdown_cpu_valid(registry, i, 0u, &cpu) !=
            PROS_TLB_SHOOTDOWN_OK)
            continue;

        generation = ticket->generation[i];
        (void)pros_cpu_local_tlb_request_finish(
            (struct pros_cpu_local *)(uintptr_t)cpu, generation, 1u);

        if (__atomic_load_n(&cpu->tlb_ipi_ack_generation,
                            __ATOMIC_ACQUIRE) == generation &&
            pros_cpu_local_tlb_request_finish(
                (struct pros_cpu_local *)(uintptr_t)cpu,
                generation, 0u) == PROS_CPU_LOCAL_OK)
            ticket->pending_mask &= ~bit;
    }

    if (ticket->pending_mask == 0u)
        return ticket->started_mask == ticket->target_mask
            ? PROS_TLB_SHOOTDOWN_OK : PROS_TLB_SHOOTDOWN_EBUSY;
    return transport_error ? PROS_TLB_SHOOTDOWN_ETRANSPORT
                           : PROS_TLB_SHOOTDOWN_ETIMEOUT;
}
