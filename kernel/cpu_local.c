#include "cpu_local.h"
#include "cpu_arch.h"
#include "cpu_local_offsets.h"

#if defined(PROSENJIT_TEST_BOOT)
/*
 * Single-shot barrier for the real multi-vCPU boot acceptance. The target
 * blocks only after the hardware callback has completed INVLPG and LAPIC EOI;
 * the generation ACK is withheld until the BSP has observed its timeout.
 */
static volatile uint32_t pros_cpu_local_test_tlb_hold_armed;
static volatile uint32_t pros_cpu_local_test_tlb_hold_cpu = UINT32_MAX;
static volatile uint32_t pros_cpu_local_test_tlb_hold_entered;
static volatile uint32_t pros_cpu_local_test_tlb_hold_release;

int pros_cpu_local_test_hold_next_tlb_ack(uint32_t logical_cpu_id)
{
    if (logical_cpu_id >= PROS_CPU_TOPOLOGY_MAX_CPUS ||
        __atomic_load_n(&pros_cpu_local_test_tlb_hold_armed,
                        __ATOMIC_ACQUIRE) != 0u ||
        (__atomic_load_n(&pros_cpu_local_test_tlb_hold_entered,
                         __ATOMIC_ACQUIRE) != 0u &&
         __atomic_load_n(&pros_cpu_local_test_tlb_hold_release,
                         __ATOMIC_ACQUIRE) == 0u))
        return -1;

    __atomic_store_n(&pros_cpu_local_test_tlb_hold_cpu, logical_cpu_id,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&pros_cpu_local_test_tlb_hold_entered, 0u,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&pros_cpu_local_test_tlb_hold_release, 0u,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&pros_cpu_local_test_tlb_hold_armed, 1u,
                     __ATOMIC_RELEASE);
    return 0;
}

uint32_t pros_cpu_local_test_tlb_ack_hold_entered(void)
{
    return __atomic_load_n(&pros_cpu_local_test_tlb_hold_entered,
                           __ATOMIC_ACQUIRE);
}

void pros_cpu_local_test_release_tlb_ack(void)
{
    __atomic_store_n(&pros_cpu_local_test_tlb_hold_release, 1u,
                     __ATOMIC_RELEASE);
}

static void pros_cpu_local_test_tlb_ack_gate(struct pros_cpu_local *cpu)
{
    uint32_t expected = 1u;
    if (!cpu ||
        __atomic_load_n(&pros_cpu_local_test_tlb_hold_cpu,
                        __ATOMIC_ACQUIRE) != cpu->logical_id ||
        !__atomic_compare_exchange_n(&pros_cpu_local_test_tlb_hold_armed,
                                     &expected, 0u, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;

    __atomic_store_n(&pros_cpu_local_test_tlb_hold_entered, 1u,
                     __ATOMIC_RELEASE);
    while (__atomic_load_n(&pros_cpu_local_test_tlb_hold_release,
                           __ATOMIC_ACQUIRE) == 0u)
        __asm__ volatile ("pause" ::: "memory");
}
#endif

_Static_assert(__builtin_offsetof(struct pros_cpu_local, usercopy_fault_active) ==
                   PROS_CPU_LOCAL_USERCOPY_FAULT_ACTIVE_OFFSET,
               "usercopy active GS offset must match CPU-local ABI");
_Static_assert(__builtin_offsetof(struct pros_cpu_local, usercopy_fault_rip) ==
                   PROS_CPU_LOCAL_USERCOPY_FAULT_RIP_OFFSET,
               "usercopy RIP GS offset must match CPU-local ABI");

_Static_assert(sizeof(struct pros_cpu_local) % 64u == 0u,
               "CPU-local record must occupy whole cache lines");
_Static_assert(__alignof__(struct pros_cpu_local) >= 64u,
               "CPU-local record alignment must be cache-line sized");

static int pros_cpu_local_stack_address_valid(uint64_t address) {
    uint64_t upper = address >> 48;
    uint64_t sign = (address >> 47) & 1u;
    if (address == 0u || (address & 0xFULL) != 0u ||
        upper != (sign ? 0xFFFFu : 0u))
        return 0;
    return sign || (address >= 0x00100000ULL &&
                    address < 0x40000000ULL);
}

static int pros_cpu_local_topology_valid(
    const struct pros_cpu_topology *topology)
{
    uint32_t bsp_count = 0u;

    if (!topology || topology->count == 0u ||
        topology->count > PROS_CPU_TOPOLOGY_MAX_CPUS ||
        topology->bsp_index >= topology->count)
        return 0;

    for (uint32_t i = 0u; i < topology->count; ++i) {
        const struct pros_cpu_topology_entry *cpu = &topology->cpus[i];
        if (cpu->is_bsp > 1u || cpu->x2apic > 1u ||
            (!cpu->x2apic && cpu->apic_id > 0xFFu) ||
            (i == topology->bsp_index) != (cpu->is_bsp != 0u))
            return 0;
        if (cpu->is_bsp)
            ++bsp_count;
        for (uint32_t j = 0u; j < i; ++j) {
            if (topology->cpus[j].apic_id == cpu->apic_id ||
                topology->cpus[j].processor_uid == cpu->processor_uid)
                return 0;
        }
    }
    return bsp_count == 1u;
}

int pros_cpu_local_init(struct pros_cpu_local_registry *registry,
                        const struct pros_cpu_topology *topology)
{
    if (!registry || ((uintptr_t)registry & 63u) != 0u ||
        !pros_cpu_local_topology_valid(topology))
        return PROS_CPU_LOCAL_EINVAL;

    /* Clear the entire bounded registry only after input validation. */
    for (uint32_t i = 0u; i < PROS_CPU_TOPOLOGY_MAX_CPUS; ++i) {
        struct pros_cpu_local *cpu = &registry->cpus[i];
        cpu->logical_id = 0u;
        cpu->apic_id = 0u;
        cpu->processor_uid = 0u;
        cpu->topology_index = 0u;
        cpu->is_bsp = 0u;
        __atomic_store_n(&cpu->online, 0u, __ATOMIC_RELAXED);
        cpu->reserved0 = 0u;
        cpu->self = 0u;
        cpu->kernel_stack_top = 0u;
        cpu->bootstrap_stack_top = 0u;
        cpu->ist1_stack_top = 0u;
        cpu->ist2_stack_top = 0u;
        cpu->ist3_stack_top = 0u;
        cpu->gdt_base = 0u;
        cpu->gdt_limit = 0u;
        cpu->tss_selector = 0u;
        cpu->reserved1 = 0u;
        cpu->idt_base = 0u;
        cpu->idt_limit = 0u;
        cpu->reserved2 = 0u;
        cpu->reserved3 = 0u;
        cpu->current_thread = 0u;
        cpu->current_process = 0u;
        cpu->pending_thread_release = 0u;
        __atomic_store_n(&cpu->pending_thread_acquire, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->timer_stats_sequence, 0u, __ATOMIC_RELAXED);
        cpu->hybrid_part = 0u;
        cpu->core_type_valid = 0u;
        cpu->core_type = 0u;
        cpu->native_model_id = 0u;
        cpu->arch_state = 0u;
        __atomic_store_n(&cpu->usercopy_fault_active, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->usercopy_fault_rip, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->nmi_entry_count, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->smp_ipi_entry_count, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->smp_ipi_eoi_count, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->timer_local_tick_count, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->timer_last_preempt_tick, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->lapic_timer_eoi_count, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->ap_timer_test_state, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->ipi_ready, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->reschedule_pending, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->tlb_ipi_busy, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->tlb_ipi_request_generation, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->tlb_ipi_ack_generation, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->tlb_ipi_abandoned_generation, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->tlb_ipi_virtual_address, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->tlb_ipi_invalidation_count, 0u, __ATOMIC_RELAXED);
    }

    registry->count = topology->count;
    registry->bsp_index = topology->bsp_index;
    for (uint32_t i = 0u; i < topology->count; ++i) {
        struct pros_cpu_local *cpu = &registry->cpus[i];
        cpu->logical_id = i;
        cpu->apic_id = topology->cpus[i].apic_id;
        cpu->processor_uid = topology->cpus[i].processor_uid;
        cpu->topology_index = i;
        cpu->is_bsp = topology->cpus[i].is_bsp;
        cpu->self = (uint64_t)(uintptr_t)cpu;
        __atomic_store_n(&cpu->online,
            i == topology->bsp_index ? 1u : 0u, __ATOMIC_RELEASE);
    }

    return pros_cpu_local_validate(registry) == PROS_CPU_LOCAL_OK
        ? PROS_CPU_LOCAL_OK : PROS_CPU_LOCAL_EFORMAT;
}

int pros_cpu_local_timer_stats_snapshot_retry(
    const struct pros_cpu_local *cpu,
    struct pros_cpu_local_timer_stats *out,
    uint32_t max_attempts)
{
    if (!cpu || !out || max_attempts == 0u)
        return PROS_CPU_LOCAL_EINVAL;

    /*
     * The local LAPIC timer ISR is the sole writer. A remote reader may
     * observe an odd sequence while the AP is in its timer ISR or while its
     * vCPU is temporarily descheduled by the emulator. Keep the same strict
     * seqlock validation, but let lifecycle callers select a bounded wait
     * long enough for the remote writer to resume. No counters are accepted
     * until both sequence reads match and are even.
     */
    for (uint32_t attempt = 0u; attempt < max_attempts; ++attempt) {
        struct pros_cpu_local_timer_stats snapshot;
        uint32_t before = __atomic_load_n(
            &cpu->timer_stats_sequence, __ATOMIC_ACQUIRE);
        uint32_t after;

        if ((before & 1u) != 0u) {
            __asm__ volatile ("pause" ::: "memory");
            continue;
        }

        snapshot.ticks = __atomic_load_n(
            &cpu->timer_local_tick_count, __ATOMIC_RELAXED);
        snapshot.last_preempt_tick = __atomic_load_n(
            &cpu->timer_last_preempt_tick, __ATOMIC_RELAXED);
        snapshot.eoi_count = __atomic_load_n(
            &cpu->lapic_timer_eoi_count, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        after = __atomic_load_n(
            &cpu->timer_stats_sequence, __ATOMIC_ACQUIRE);

        if (before == after) {
            *out = snapshot;
            return PROS_CPU_LOCAL_OK;
        }
        __asm__ volatile ("pause" ::: "memory");
    }

    return PROS_CPU_LOCAL_EBUSY;
}

int pros_cpu_local_timer_stats_snapshot(
    const struct pros_cpu_local *cpu,
    struct pros_cpu_local_timer_stats *out)
{
    return pros_cpu_local_timer_stats_snapshot_retry(cpu, out, 128u);
}

/*
 * Validate only the CPU-local identity tuple. These fields are initialized
 * once before AP startup and never change afterwards. Deliberately do not
 * sample online/ipi/timer/descriptor state here: an AP timer ISR may be
 * publishing its seqlock counters while the BSP prepares a sibling AP.
 */
int pros_cpu_local_validate_identity(
    const struct pros_cpu_local_registry *registry)
{
    if (!registry || ((uintptr_t)registry & 63u) != 0u ||
        registry->count == 0u ||
        registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS ||
        registry->bsp_index >= registry->count)
        return PROS_CPU_LOCAL_EINVAL;

    for (uint32_t i = 0u; i < registry->count; ++i) {
        const struct pros_cpu_local *cpu = &registry->cpus[i];
        if (cpu->logical_id != i || cpu->topology_index != i ||
            cpu->apic_id > 0xFFu || cpu->is_bsp > 1u ||
            cpu->self != (uint64_t)(uintptr_t)cpu ||
            cpu->reserved0 != 0u || cpu->reserved1 != 0u ||
            cpu->reserved2 != 0u || cpu->reserved3 != 0u ||
            ((i == registry->bsp_index) != (cpu->is_bsp != 0u)))
            return PROS_CPU_LOCAL_EFORMAT;

        for (uint32_t j = 0u; j < i; ++j) {
            if (registry->cpus[j].apic_id == cpu->apic_id ||
                registry->cpus[j].processor_uid == cpu->processor_uid)
                return PROS_CPU_LOCAL_EDUPLICATE;
        }
    }
    return PROS_CPU_LOCAL_OK;
}

struct pros_cpu_local *pros_cpu_local_candidate_by_id(
    struct pros_cpu_local_registry *registry, uint32_t logical_id)
{
    if (!registry || logical_id >= PROS_CPU_TOPOLOGY_MAX_CPUS ||
        pros_cpu_local_validate_identity(registry) != PROS_CPU_LOCAL_OK ||
        logical_id >= registry->count)
        return 0;
    return &registry->cpus[logical_id];
}

static int pros_cpu_local_validate_record(
    const struct pros_cpu_local_registry *registry, uint32_t i,
    uint32_t timer_stats_max_attempts)
{
    const struct pros_cpu_local *cpu;
    uint32_t online;
    uint32_t ipi_ready;
    uint64_t pending_thread_acquire;
    uint32_t reschedule_pending;
    uint32_t tlb_busy;
    uint64_t tlb_request;
    uint64_t tlb_ack;
    uint64_t tlb_abandoned;
    uint64_t tlb_address;
    struct pros_cpu_local_timer_stats timer_stats;
    int timer_stats_rc;

    if (!registry || i >= registry->count)
        return PROS_CPU_LOCAL_EINVAL;

    cpu = &registry->cpus[i];
    timer_stats_rc = pros_cpu_local_timer_stats_snapshot_retry(
        cpu, &timer_stats, timer_stats_max_attempts);
    if (timer_stats_rc != PROS_CPU_LOCAL_OK)
        return timer_stats_rc;
    online = __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE);
    ipi_ready = __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE);
    pending_thread_acquire = __atomic_load_n(
        &cpu->pending_thread_acquire, __ATOMIC_ACQUIRE);
    reschedule_pending = __atomic_load_n(
        &cpu->reschedule_pending, __ATOMIC_ACQUIRE);
    tlb_busy = __atomic_load_n(&cpu->tlb_ipi_busy, __ATOMIC_ACQUIRE);
    tlb_request = __atomic_load_n(
        &cpu->tlb_ipi_request_generation, __ATOMIC_ACQUIRE);
    tlb_ack = __atomic_load_n(
        &cpu->tlb_ipi_ack_generation, __ATOMIC_ACQUIRE);
    tlb_abandoned = __atomic_load_n(
        &cpu->tlb_ipi_abandoned_generation, __ATOMIC_ACQUIRE);
    tlb_address = __atomic_load_n(
        &cpu->tlb_ipi_virtual_address, __ATOMIC_ACQUIRE);

    if (cpu->hybrid_part > 1u || cpu->core_type_valid > 1u ||
        (!cpu->hybrid_part && cpu->core_type_valid) ||
        (!cpu->core_type_valid &&
         (cpu->core_type != 0u || cpu->native_model_id != 0u)) ||
        cpu->logical_id != i || cpu->topology_index != i ||
        cpu->is_bsp > 1u || online > 1u || ipi_ready > 1u ||
        (online == 0u && pending_thread_acquire != 0u) ||
        reschedule_pending > 1u ||
        tlb_busy > 3u ||
        (tlb_busy != 0u && ipi_ready == 0u) ||
        (ipi_ready != 0u &&
         (cpu->arch_state == 0u || cpu->idt_base == 0u ||
          cpu->idt_limit != 4095u)) ||
        (tlb_busy == 0u &&
         (tlb_request != tlb_ack || tlb_abandoned != 0u)) ||
        ((tlb_busy == 1u || tlb_busy == 3u) &&
         tlb_abandoned != 0u && tlb_abandoned != tlb_request) ||
        (tlb_busy == 2u &&
         (tlb_abandoned != tlb_request || tlb_ack != tlb_request)) ||
        (tlb_busy == 3u &&
         (tlb_request == 0u || tlb_ack == UINT64_MAX ||
          (tlb_request != tlb_ack && tlb_request != tlb_ack + 1u))) ||
        (tlb_request != 0u &&
         (tlb_address == 0u || (tlb_address & 0xFFFu) != 0u)) ||
        timer_stats.last_preempt_tick > timer_stats.ticks ||
        timer_stats.eoi_count != timer_stats.ticks ||
        __atomic_load_n(&cpu->ap_timer_test_state,
                        __ATOMIC_ACQUIRE) > 2u ||
        cpu->self != (uint64_t)(uintptr_t)cpu ||
        cpu->reserved0 != 0u || cpu->reserved1 != 0u ||
        cpu->reserved2 != 0u || cpu->reserved3 != 0u ||
        (cpu->arch_state != 0u &&
         (((cpu->arch_state & 63u) != 0u) ||
          ((uintptr_t)cpu->arch_state <= (uintptr_t)cpu
           ? (uintptr_t)cpu - (uintptr_t)cpu->arch_state <
                 sizeof(struct pros_cpu_arch_state)
           : (uintptr_t)cpu->arch_state - (uintptr_t)cpu <
                 sizeof(*cpu)))) ||
        (cpu->arch_state == 0u &&
         (cpu->kernel_stack_top != 0u || cpu->bootstrap_stack_top != 0u ||
          cpu->ist1_stack_top != 0u || cpu->ist2_stack_top != 0u ||
          cpu->ist3_stack_top != 0u || cpu->gdt_base != 0u ||
          cpu->gdt_limit != 0u || cpu->tss_selector != 0u)) ||
        (cpu->arch_state != 0u &&
         (cpu->kernel_stack_top == 0u ||
          !pros_cpu_local_stack_address_valid(cpu->bootstrap_stack_top) ||
          cpu->bootstrap_stack_top == cpu->ist1_stack_top ||
          cpu->bootstrap_stack_top == cpu->ist2_stack_top ||
          cpu->bootstrap_stack_top == cpu->ist3_stack_top ||
          cpu->ist1_stack_top == 0u || cpu->ist2_stack_top == 0u ||
          cpu->ist3_stack_top == 0u || cpu->gdt_base == 0u ||
          cpu->gdt_limit != sizeof(uint64_t) *
                                PROS_CPU_ARCH_GDT_ENTRIES - 1u ||
          cpu->tss_selector != PROS_CPU_ARCH_TSS_SELECTOR)) ||
        ((cpu->idt_base == 0u) != (cpu->idt_limit == 0u)) ||
        (cpu->idt_base != 0u &&
         ((cpu->idt_base & 0xFFFu) != 0u || cpu->idt_limit != 4095u)) ||
        /*
         * An AP must not be published online until its private GDT/TSS,
         * IDT image, and local-IPI admission state have been prepared.
         */
        (online != 0u && cpu->is_bsp == 0u &&
         (cpu->arch_state == 0u || cpu->idt_base == 0u ||
          cpu->idt_limit != 4095u || ipi_ready == 0u)) ||
        ((i == registry->bsp_index) != (cpu->is_bsp != 0u)))
        return PROS_CPU_LOCAL_EFORMAT;

    if (cpu->is_bsp != 0u && online != 1u)
        return PROS_CPU_LOCAL_EFORMAT;

    return PROS_CPU_LOCAL_OK;
}

int pros_cpu_local_validate_retry(
    const struct pros_cpu_local_registry *registry,
    uint32_t timer_stats_max_attempts)
{
    uint32_t online_count = 0u;
    uint32_t bsp_count = 0u;
    int identity_rc;

    if (!registry || ((uintptr_t)registry & 63u) != 0u ||
        registry->count == 0u ||
        registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS ||
        registry->bsp_index >= registry->count ||
        timer_stats_max_attempts == 0u)
        return PROS_CPU_LOCAL_EINVAL;

    /*
     * Immutable logical/APIC identity must remain valid independently of the
     * timer seqlock. This preserves the BSP's ability to reject a malformed
     * registry even while an AP timer interrupt is publishing its counters.
     */
    identity_rc = pros_cpu_local_validate_identity(registry);
    if (identity_rc != PROS_CPU_LOCAL_OK)
        return identity_rc;

    for (uint32_t i = 0u; i < registry->count; ++i) {
        const struct pros_cpu_local *cpu = &registry->cpus[i];
        const uint32_t online =
            __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE);
        const int record_rc = pros_cpu_local_validate_record(
            registry, i, timer_stats_max_attempts);

        if (record_rc != PROS_CPU_LOCAL_OK)
            return record_rc;

        if (cpu->is_bsp != 0u)
            ++bsp_count;
        if (online != 0u)
            ++online_count;

        for (uint32_t j = 0u; j < i; ++j) {
            if (registry->cpus[j].apic_id == cpu->apic_id ||
                registry->cpus[j].processor_uid == cpu->processor_uid)
                return PROS_CPU_LOCAL_EDUPLICATE;
        }
    }

    if (bsp_count != 1u || online_count == 0u)
        return PROS_CPU_LOCAL_EFORMAT;
    return PROS_CPU_LOCAL_OK;
}

int pros_cpu_local_validate(const struct pros_cpu_local_registry *registry)
{
    /* Keep ordinary lookups bounded and fail-fast; boot admission opts into
     * the longer AP timer-seqlock retry budget. */
    return pros_cpu_local_validate_retry(registry, 128u);
}

int pros_cpu_local_find_apic_id(
    const struct pros_cpu_local_registry *registry,
    uint32_t apic_id, uint32_t *logical_id)
{
    if (!registry || ((uintptr_t)registry & 63u) != 0u ||
        !logical_id || registry->count == 0u ||
        registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS)
        return PROS_CPU_LOCAL_EINVAL;

    /*
     * Do not return a logical ID from a corrupted registry. In particular,
     * validate the self pointers, logical/index relationship, BSP/online
     * invariants, reserved fields, and duplicate APIC IDs/UIDs before lookup.
     * Keep the caller's output untouched on every validation or lookup error.
     */
    int validation = pros_cpu_local_validate(registry);
    if (validation != PROS_CPU_LOCAL_OK)
        return validation;

    for (uint32_t i = 0u; i < registry->count; ++i) {
        if (registry->cpus[i].apic_id == apic_id) {
            *logical_id = registry->cpus[i].logical_id;
            return PROS_CPU_LOCAL_OK;
        }
    }
    return PROS_CPU_LOCAL_EFORMAT;
}

struct pros_cpu_local *pros_cpu_local_by_id(
    struct pros_cpu_local_registry *registry, uint32_t logical_id)
{
    if (!registry || ((uintptr_t)registry & 63u) != 0u ||
        registry->count == 0u ||
        registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS ||
        logical_id >= registry->count ||
        pros_cpu_local_validate(registry) != PROS_CPU_LOCAL_OK)
        return 0;
    return &registry->cpus[logical_id];
}

const struct pros_cpu_local *pros_cpu_local_by_id_const(
    const struct pros_cpu_local_registry *registry, uint32_t logical_id)
{
    if (!registry || ((uintptr_t)registry & 63u) != 0u ||
        registry->count == 0u ||
        registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS ||
        logical_id >= registry->count ||
        pros_cpu_local_validate(registry) != PROS_CPU_LOCAL_OK)
        return 0;
    return &registry->cpus[logical_id];
}


int pros_cpu_local_find_candidate_xapic(
    struct pros_cpu_local_registry *registry,
    uint32_t id_register, struct pros_cpu_local **cpu_out)
{
    uint32_t apic_id;
    uint32_t found = UINT32_MAX;

    if (!registry || !cpu_out ||
        ((uintptr_t)registry & 63u) != 0u ||
        registry->count == 0u ||
        registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS ||
        registry->bsp_index >= registry->count)
        return PROS_CPU_LOCAL_EINVAL;

    /* xAPIC ID[31:24] is the only defined field in this snapshot. */
    if ((id_register & 0x00FFFFFFu) != 0u)
        return PROS_CPU_LOCAL_EFORMAT;
    apic_id = id_register >> 24;

    /*
     * AP startup may inspect the registry while another CPU is privately
     * constructing its descriptors and interrupt state. Validate only the
     * immutable identity tuple here; do not inspect mutable per-CPU fields.
     * Full-record validation remains a separate admission/diagnostic gate.
     */
    for (uint32_t i = 0u; i < registry->count; ++i) {
        const struct pros_cpu_local *cpu = &registry->cpus[i];
        const uint32_t online =
            __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE);

        if (cpu->logical_id != i || cpu->topology_index != i ||
            cpu->apic_id > 0xFFu || cpu->is_bsp > 1u || online > 1u ||
            cpu->self != (uint64_t)(uintptr_t)cpu ||
            cpu->reserved0 != 0u || cpu->reserved1 != 0u ||
            cpu->reserved2 != 0u || cpu->reserved3 != 0u ||
            ((i == registry->bsp_index) != (cpu->is_bsp != 0u)) ||
            (i == registry->bsp_index && online != 1u))
            return PROS_CPU_LOCAL_EFORMAT;

        for (uint32_t j = 0u; j < i; ++j) {
            if (registry->cpus[j].apic_id == cpu->apic_id ||
                registry->cpus[j].processor_uid == cpu->processor_uid)
                return PROS_CPU_LOCAL_EDUPLICATE;
        }

        if (cpu->apic_id == apic_id)
            found = i;
    }

    if (found == UINT32_MAX)
        return PROS_CPU_LOCAL_EFORMAT;

    *cpu_out = &registry->cpus[found];
    return PROS_CPU_LOCAL_OK;
}
int pros_cpu_local_current_xapic(
    struct pros_cpu_local_registry *registry,
    uint32_t id_register, struct pros_cpu_local **cpu_out)
{
    struct pros_cpu_local *cpu = 0;
    int rc;

    if (!registry || !cpu_out)
        return PROS_CPU_LOCAL_EINVAL;
    rc = pros_cpu_local_find_candidate_xapic(registry, id_register, &cpu);
    if (rc != PROS_CPU_LOCAL_OK)
        return rc;

    /* Acquire online publication before validating the selected record. */
    if (__atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 1u)
        return PROS_CPU_LOCAL_EFORMAT;

    /*
     * Validate the selected current CPU completely without scanning mutable
     * startup fields belonging to other offline APs. This preserves fail-closed
     * admission while allowing sibling APs to initialize private state.
     */
    rc = pros_cpu_local_validate_record(registry, cpu->logical_id, 128u);
    if (rc != PROS_CPU_LOCAL_OK)
        return rc;

    *cpu_out = cpu;
    return PROS_CPU_LOCAL_OK;
}

int pros_cpu_local_tlb_request_begin(struct pros_cpu_local *cpu,
                                     uint64_t virtual_address,
                                     uint64_t *generation_out)
{
    uint32_t state;
    uint64_t request;
    uint64_t ack;
    uint64_t abandoned;
    uint32_t expected;

    if (!cpu || !generation_out || virtual_address == 0u ||
        (virtual_address & 0xFFFu) != 0u)
        return PROS_CPU_LOCAL_EINVAL;
    if (cpu->self != (uint64_t)(uintptr_t)cpu ||
        __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 1u ||
        __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 1u)
        return PROS_CPU_LOCAL_ESTATE;

    /*
     * A timed-out request can be retired only after its matching ACK is
     * visible. In particular, never reuse an address/generation while an
     * earlier INVLPG may still arrive on the target CPU.
     */
    for (uint32_t attempt = 0u; attempt < 3u; ++attempt) {
        state = __atomic_load_n(&cpu->tlb_ipi_busy, __ATOMIC_ACQUIRE);
        request = __atomic_load_n(&cpu->tlb_ipi_request_generation,
                                  __ATOMIC_ACQUIRE);
        ack = __atomic_load_n(&cpu->tlb_ipi_ack_generation,
                              __ATOMIC_ACQUIRE);
        abandoned = __atomic_load_n(&cpu->tlb_ipi_abandoned_generation,
                                    __ATOMIC_ACQUIRE);

        /*
         * A completed late ACK still belongs to its original ticket.
         * Do not let an unrelated address-space sender retire and
         * overwrite that generation: the original pending-unmap owner must
         * observe the ACK and call request_finish() before the slot is reused.
         */
        if (state != 0u || request != ack || abandoned != 0u)
            return PROS_CPU_LOCAL_EBUSY;

        expected = 0u;
        if (!__atomic_compare_exchange_n(&cpu->tlb_ipi_busy, &expected,
                                         1u, 0, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE))
            continue;

        /* The busy claim serializes senders. The caller sends the IPI only
         * after this function returns, so request/address publication is
         * complete before the target can enter its handler. */
        request = __atomic_load_n(&cpu->tlb_ipi_request_generation,
                                  __ATOMIC_RELAXED);
        ack = __atomic_load_n(&cpu->tlb_ipi_ack_generation,
                              __ATOMIC_ACQUIRE);
        abandoned = __atomic_load_n(&cpu->tlb_ipi_abandoned_generation,
                                    __ATOMIC_ACQUIRE);
        if (request != ack || abandoned != 0u) {
            __atomic_store_n(&cpu->tlb_ipi_busy, 0u, __ATOMIC_RELEASE);
            return PROS_CPU_LOCAL_ESTATE;
        }
        if (request == UINT64_MAX) {
            __atomic_store_n(&cpu->tlb_ipi_busy, 0u, __ATOMIC_RELEASE);
            return PROS_CPU_LOCAL_EOVERFLOW;
        }

        __atomic_store_n(&cpu->tlb_ipi_virtual_address, virtual_address,
                         __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->tlb_ipi_request_generation, request + 1u,
                         __ATOMIC_RELEASE);
        *generation_out = request + 1u;
        return PROS_CPU_LOCAL_OK;
    }

    return PROS_CPU_LOCAL_EBUSY;
}

int pros_cpu_local_tlb_request_finish(struct pros_cpu_local *cpu,
                                      uint64_t generation,
                                      uint8_t timed_out)
{
    uint32_t state;
    uint32_t expected;
    uint64_t request;
    uint64_t ack;
    uint64_t abandoned;

    if (!cpu || generation == 0u || timed_out > 1u)
        return PROS_CPU_LOCAL_EINVAL;

    state = __atomic_load_n(&cpu->tlb_ipi_busy, __ATOMIC_ACQUIRE);
    request = __atomic_load_n(&cpu->tlb_ipi_request_generation,
                              __ATOMIC_ACQUIRE);
    ack = __atomic_load_n(&cpu->tlb_ipi_ack_generation, __ATOMIC_ACQUIRE);
    abandoned = __atomic_load_n(&cpu->tlb_ipi_abandoned_generation,
                                __ATOMIC_ACQUIRE);

    /*
     * Retiring a generation is idempotent. A transport callback may report
     * ambiguity after the target has already ACKed and another waiter has
     * released busy=0; a later waiter must still be able to retire its ticket
     * bit without mistaking the completed generation for a state error.
     */
    if (state == 0u && request == generation && ack == generation &&
        abandoned == 0u)
        return PROS_CPU_LOCAL_OK;

    if ((state != 1u && state != 2u && state != 3u) ||
        request != generation || ack == UINT64_MAX ||
        (ack != generation && request != ack + 1u))
        return PROS_CPU_LOCAL_ESTATE;

    /* State 3 means the target owns the in-flight INVLPG. A sender timeout
     * records abandonment but must not release the generation until ACK. */
    if (timed_out && (state == 1u || state == 3u))
        __atomic_store_n(&cpu->tlb_ipi_abandoned_generation, generation,
                         __ATOMIC_RELEASE);

    ack = __atomic_load_n(&cpu->tlb_ipi_ack_generation, __ATOMIC_ACQUIRE);
    if (ack != generation)
        return PROS_CPU_LOCAL_EBUSY;

    /* The target publishes busy=2 before ACK when it observes abandonment.
     * If it read abandonment just before the sender timed out, it leaves
     * busy=1; the ACK recheck above makes either ordering safely reclaimable. */
    state = __atomic_load_n(&cpu->tlb_ipi_busy, __ATOMIC_ACQUIRE);
    /*
     * State 3 remains owned by the target through ACK publication. A waiter
     * must retry after the handler releases that state; it must not recycle
     * the generation while a duplicate IPI can still observe handler ownership.
     */
    if (state == 3u)
        return PROS_CPU_LOCAL_EBUSY;
    if (state != 1u && state != 2u)
        return PROS_CPU_LOCAL_ESTATE;
    expected = state;
    if (!__atomic_compare_exchange_n(&cpu->tlb_ipi_busy, &expected, 0u, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return PROS_CPU_LOCAL_EBUSY;
    __atomic_store_n(&cpu->tlb_ipi_abandoned_generation, 0u,
                     __ATOMIC_RELEASE);
    return PROS_CPU_LOCAL_OK;
}

int pros_cpu_local_tlb_request_handle(
    struct pros_cpu_local *cpu,
    pros_cpu_local_tlb_invalidate_fn invalidate,
    void *context)
{
    uint32_t busy;
    uint64_t request;
    uint64_t ack;
    uint64_t abandoned;
    uint64_t virtual_address;

    if (!cpu || !invalidate)
        return PROS_CPU_LOCAL_EINVAL;
    if (cpu->self != (uint64_t)(uintptr_t)cpu ||
        __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 1u ||
        __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 1u)
        return PROS_CPU_LOCAL_ESTATE;

    busy = __atomic_load_n(&cpu->tlb_ipi_busy, __ATOMIC_ACQUIRE);
    request = __atomic_load_n(&cpu->tlb_ipi_request_generation,
                              __ATOMIC_ACQUIRE);
    ack = __atomic_load_n(&cpu->tlb_ipi_ack_generation, __ATOMIC_ACQUIRE);
    virtual_address = __atomic_load_n(&cpu->tlb_ipi_virtual_address,
                                      __ATOMIC_ACQUIRE);
    abandoned = __atomic_load_n(&cpu->tlb_ipi_abandoned_generation,
                                __ATOMIC_ACQUIRE);
    if (busy == 3u)
        return PROS_CPU_LOCAL_EBUSY;
    if (busy != 1u || request == 0u || ack == UINT64_MAX ||
        request != ack + 1u ||
        (abandoned != 0u && abandoned != request) ||
        virtual_address == 0u || (virtual_address & 0xFFFu) != 0u)
        return PROS_CPU_LOCAL_ESTATE;

    /*
     * Duplicate fixed IPIs can arrive concurrently when a sender retries
     * before the first ACK is visible. Claim this generation exactly once;
     * every competing handler EOIs without repeating INVLPG.
     */
    {
        uint32_t expected = 1u;
        if (!__atomic_compare_exchange_n(&cpu->tlb_ipi_busy, &expected, 3u,
                                         0, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE))
            return PROS_CPU_LOCAL_EBUSY;
    }

    invalidate(context, virtual_address);
#if defined(PROSENJIT_TEST_BOOT)
    /*
     * The real SMP regression barrier is after the dispatch callback
     * (including INVLPG and EOI), but before ACK publication. Production
     * builds have no barrier and keep the normal interrupt-handler path.
     */
    pros_cpu_local_test_tlb_ack_gate(cpu);
#endif
    __asm__ volatile ("" ::: "memory");

    /*
     * Keep busy=3 until ACK is visible. This closes the second duplicate window:
     * a concurrent retry sees handler ownership before ACK, or sees the exact
     * completed generation after ACK; it can never claim a second INVLPG.
     */
    __atomic_fetch_add(&cpu->tlb_ipi_invalidation_count, 1u,
                       __ATOMIC_RELAXED);
    abandoned = __atomic_load_n(&cpu->tlb_ipi_abandoned_generation,
                                __ATOMIC_ACQUIRE);
    __atomic_store_n(&cpu->tlb_ipi_ack_generation, request, __ATOMIC_RELEASE);
    __atomic_store_n(&cpu->tlb_ipi_busy,
                     abandoned == request ? 2u : 1u, __ATOMIC_RELEASE);
    return PROS_CPU_LOCAL_OK;
}
