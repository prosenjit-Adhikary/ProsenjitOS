#include "cpu_runtime.h"

static int topology_valid(const struct pros_cpu_topology *topology)
{
    uint32_t bsp_count = 0u;

    if (!topology || topology->count == 0u ||
        topology->count > PROS_CPU_TOPOLOGY_MAX_CPUS ||
        topology->bsp_index >= topology->count)
        return 0;

    for (uint32_t i = 0u; i < topology->count; ++i) {
        const struct pros_cpu_topology_entry *cpu = &topology->cpus[i];
        if (cpu->is_bsp > 1u || cpu->x2apic > 1u ||
            (i == topology->bsp_index) != (cpu->is_bsp != 0u))
            return 0;
        if (cpu->is_bsp)
            ++bsp_count;
        if (!cpu->x2apic && cpu->apic_id > 0xFFu)
            return 0;
        for (uint32_t j = 0u; j < i; ++j) {
            if (topology->cpus[j].apic_id == cpu->apic_id ||
                topology->cpus[j].processor_uid == cpu->processor_uid)
                return 0;
        }
    }
    return bsp_count == 1u;
}

static int runtime_valid(const struct pros_cpu_runtime *runtime)
{
    if (!runtime || !topology_valid(&runtime->topology))
        return 0;
    for (uint32_t i = 0u; i < runtime->topology.count; ++i) {
        uint32_t state = __atomic_load_n(&runtime->states[i], __ATOMIC_ACQUIRE);
        if (state > PROS_CPU_FAILED)
            return 0;
        /* BSP is the permanent bootstrap authority in this lifecycle slice. */
        if (i == runtime->topology.bsp_index && state != PROS_CPU_ONLINE)
            return 0;
    }
    return 1;
}

int pros_cpu_runtime_init(struct pros_cpu_runtime *runtime,
                          const struct pros_cpu_topology *topology)
{
    if (!runtime || !topology_valid(topology))
        return PROS_CPU_RUNTIME_EINVAL;

    /* Validate the complete immutable topology before mutating live state. */
    runtime->topology = *topology;
    for (uint32_t i = 0u; i < topology->count; ++i)
        __atomic_store_n(&runtime->states[i],
            i == topology->bsp_index ? PROS_CPU_ONLINE : PROS_CPU_DISCOVERED,
            __ATOMIC_RELEASE);
    return PROS_CPU_RUNTIME_OK;
}

int pros_cpu_runtime_find_apic_id(const struct pros_cpu_runtime *runtime,
                                  uint32_t apic_id, uint32_t *index)
{
    if (!index || !runtime_valid(runtime))
        return PROS_CPU_RUNTIME_EINVAL;
    for (uint32_t i = 0u; i < runtime->topology.count; ++i) {
        if (runtime->topology.cpus[i].apic_id == apic_id) {
            *index = i;
            return PROS_CPU_RUNTIME_OK;
        }
    }
    return PROS_CPU_RUNTIME_EAPICID;
}

int pros_cpu_runtime_begin_start(struct pros_cpu_runtime *runtime,
                                 uint32_t index)
{
    uint32_t expected = PROS_CPU_DISCOVERED;
    if (!runtime_valid(runtime) || index >= runtime->topology.count)
        return PROS_CPU_RUNTIME_EINVAL;
    return __atomic_compare_exchange_n(&runtime->states[index], &expected,
        PROS_CPU_STARTING, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
        ? PROS_CPU_RUNTIME_OK : PROS_CPU_RUNTIME_ESTATE;
}

int pros_cpu_runtime_mark_ready(struct pros_cpu_runtime *runtime,
                                uint32_t index, uint32_t observed_apic_id)
{
    uint32_t expected = PROS_CPU_STARTING;
    if (!runtime_valid(runtime) || index >= runtime->topology.count)
        return PROS_CPU_RUNTIME_EINVAL;
    if (index == runtime->topology.bsp_index)
        return PROS_CPU_RUNTIME_EBSP;
    if (runtime->topology.cpus[index].apic_id != observed_apic_id)
        return PROS_CPU_RUNTIME_EAPICID;

    /* READY proves AP-local C-entry setup completed. It grants no scheduling
     * rights and does not contribute to the online CPU count. */
    return __atomic_compare_exchange_n(&runtime->states[index], &expected,
        PROS_CPU_READY, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
        ? PROS_CPU_RUNTIME_OK : PROS_CPU_RUNTIME_ESTATE;
}

int pros_cpu_runtime_mark_online(struct pros_cpu_runtime *runtime,
                                 uint32_t index, uint32_t observed_apic_id)
{
    uint32_t expected = PROS_CPU_READY;
    if (!runtime_valid(runtime) || index >= runtime->topology.count)
        return PROS_CPU_RUNTIME_EINVAL;
    if (index == runtime->topology.bsp_index)
        return PROS_CPU_RUNTIME_EBSP;
    if (runtime->topology.cpus[index].apic_id != observed_apic_id)
        return PROS_CPU_RUNTIME_EAPICID;

    /* This is the final lifecycle publication point, not AP C-entry. */
    return __atomic_compare_exchange_n(&runtime->states[index], &expected,
        PROS_CPU_ONLINE, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
        ? PROS_CPU_RUNTIME_OK : PROS_CPU_RUNTIME_ESTATE;
}

int pros_cpu_runtime_mark_failed(struct pros_cpu_runtime *runtime,
                                 uint32_t index)
{
    uint32_t expected;
    if (!runtime_valid(runtime) || index >= runtime->topology.count)
        return PROS_CPU_RUNTIME_EINVAL;
    if (index == runtime->topology.bsp_index)
        return PROS_CPU_RUNTIME_EBSP;

    /* A timeout/fault can race with READY publication or the BSP's online
     * admission. CAS permits failure only while STARTING or READY; once ONLINE
     * has won, the ordinary stop/offline protocol must be used instead. */
    expected = __atomic_load_n(&runtime->states[index], __ATOMIC_ACQUIRE);
    for (;;) {
        if (expected != PROS_CPU_STARTING && expected != PROS_CPU_READY)
            return PROS_CPU_RUNTIME_ESTATE;
        if (__atomic_compare_exchange_n(&runtime->states[index], &expected,
                PROS_CPU_FAILED, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return PROS_CPU_RUNTIME_OK;
    }
}

int pros_cpu_runtime_begin_stop(struct pros_cpu_runtime *runtime,
                                uint32_t index)
{
    uint32_t expected = PROS_CPU_ONLINE;
    if (!runtime_valid(runtime) || index >= runtime->topology.count)
        return PROS_CPU_RUNTIME_EINVAL;
    if (index == runtime->topology.bsp_index)
        return PROS_CPU_RUNTIME_EBSP;
    return __atomic_compare_exchange_n(&runtime->states[index], &expected,
        PROS_CPU_STOPPING, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
        ? PROS_CPU_RUNTIME_OK : PROS_CPU_RUNTIME_ESTATE;
}

int pros_cpu_runtime_mark_offline(struct pros_cpu_runtime *runtime,
                                  uint32_t index)
{
    uint32_t expected = PROS_CPU_STOPPING;
    if (!runtime_valid(runtime) || index >= runtime->topology.count)
        return PROS_CPU_RUNTIME_EINVAL;
    if (!__atomic_compare_exchange_n(&runtime->states[index], &expected,
            PROS_CPU_OFFLINE, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return PROS_CPU_RUNTIME_ESTATE;
    return PROS_CPU_RUNTIME_OK;
}

uint32_t pros_cpu_runtime_state(const struct pros_cpu_runtime *runtime,
                                uint32_t index)
{
    if (!runtime_valid(runtime) || index >= runtime->topology.count)
        return UINT32_MAX;
    return __atomic_load_n(&runtime->states[index], __ATOMIC_ACQUIRE);
}

uint32_t pros_cpu_runtime_online_count(const struct pros_cpu_runtime *runtime)
{
    uint32_t count = 0u;
    if (!runtime_valid(runtime))
        return 0u;
    for (uint32_t i = 0u; i < runtime->topology.count; ++i)
        if (__atomic_load_n(&runtime->states[i], __ATOMIC_ACQUIRE) ==
            PROS_CPU_ONLINE)
            ++count;
    return count;
}
