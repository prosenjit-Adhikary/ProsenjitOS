#include "cpu_runtime.h"

static int pros_cpu_runtime_topology_valid(
    const struct pros_cpu_topology *topology)
{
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
        for (uint32_t j = 0u; j < i; ++j) {
            if (topology->cpus[j].apic_id == cpu->apic_id ||
                topology->cpus[j].processor_uid == cpu->processor_uid)
                return 0;
        }
    }
    return 1;
}

static int pros_cpu_runtime_valid(
    const struct pros_cpu_runtime *runtime)
{
    /* Validate the complete bounded topology before every indexed state
     * access, including the BSP identity used by stop transitions. */
    return runtime && pros_cpu_runtime_topology_valid(&runtime->topology);
}

int pros_cpu_runtime_init(struct pros_cpu_runtime *runtime,
                          const struct pros_cpu_topology *topology)
{
    if (!runtime || !pros_cpu_runtime_topology_valid(topology))
        return PROS_CPU_RUNTIME_EINVAL;

    /* Validate the complete input before publishing any runtime state. */
    runtime->topology = *topology;
    for (uint32_t i = 0u; i < topology->count; ++i)
        __atomic_store_n(&runtime->states[i],
            i == topology->bsp_index ? PROS_CPU_ONLINE : PROS_CPU_DISCOVERED,
            __ATOMIC_RELAXED);
    return PROS_CPU_RUNTIME_OK;
}

int pros_cpu_runtime_find_apic_id(const struct pros_cpu_runtime *runtime,
                                  uint32_t apic_id, uint32_t *index)
{
    if (!runtime || !index)
        return PROS_CPU_RUNTIME_EINVAL;
    /*
     * The topology is immutable after initialization. Revalidate the complete
     * bounded record before returning an index so post-init corruption,
     * duplicate APIC IDs/UIDs, and malformed BSP metadata fail closed.
     * Do not modify the caller's output unless a unique match is found.
     */
    if (!pros_cpu_runtime_topology_valid(&runtime->topology))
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
    if (!pros_cpu_runtime_valid(runtime) ||
        index >= runtime->topology.count)
        return PROS_CPU_RUNTIME_EINVAL;
    if (index == runtime->topology.bsp_index)
        return PROS_CPU_RUNTIME_EBSP;
    if (index == runtime->topology.bsp_index)
        return PROS_CPU_RUNTIME_EBSP;
    if (index == runtime->topology.bsp_index)
        return PROS_CPU_RUNTIME_EBSP;
    return __atomic_compare_exchange_n(&runtime->states[index], &expected,
        PROS_CPU_STARTING, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
        ? PROS_CPU_RUNTIME_OK : PROS_CPU_RUNTIME_ESTATE;
}

int pros_cpu_runtime_mark_online(struct pros_cpu_runtime *runtime,
                                 uint32_t index, uint32_t observed_apic_id)
{
    uint32_t expected = PROS_CPU_STARTING;
    if (!pros_cpu_runtime_valid(runtime) ||
        index >= runtime->topology.count)
        return PROS_CPU_RUNTIME_EINVAL;
    if (runtime->topology.cpus[index].apic_id != observed_apic_id)
        return PROS_CPU_RUNTIME_EAPICID;
    if (!__atomic_compare_exchange_n(&runtime->states[index], &expected,
            PROS_CPU_ONLINE, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return PROS_CPU_RUNTIME_ESTATE;
    return PROS_CPU_RUNTIME_OK;
}

int pros_cpu_runtime_mark_failed(struct pros_cpu_runtime *runtime,
                                 uint32_t index)
{
    uint32_t expected = PROS_CPU_STARTING;
    if (!pros_cpu_runtime_valid(runtime) ||
        index >= runtime->topology.count)
        return PROS_CPU_RUNTIME_EINVAL;
    return __atomic_compare_exchange_n(&runtime->states[index], &expected,
        PROS_CPU_FAILED, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
        ? PROS_CPU_RUNTIME_OK : PROS_CPU_RUNTIME_ESTATE;
}

int pros_cpu_runtime_begin_stop(struct pros_cpu_runtime *runtime,
                                uint32_t index)
{
    uint32_t expected = PROS_CPU_ONLINE;
    if (!pros_cpu_runtime_valid(runtime) ||
        index >= runtime->topology.count)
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
    if (!pros_cpu_runtime_valid(runtime) ||
        index >= runtime->topology.count)
        return PROS_CPU_RUNTIME_EINVAL;
    if (index == runtime->topology.bsp_index)
        return PROS_CPU_RUNTIME_EBSP;
    if (!__atomic_compare_exchange_n(&runtime->states[index], &expected,
            PROS_CPU_OFFLINE, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return PROS_CPU_RUNTIME_ESTATE;
    return PROS_CPU_RUNTIME_OK;
}

uint32_t pros_cpu_runtime_state(const struct pros_cpu_runtime *runtime,
                                uint32_t index)
{
    if (!pros_cpu_runtime_valid(runtime) ||
        index >= runtime->topology.count)
        return UINT32_MAX;
    uint32_t state = __atomic_load_n(&runtime->states[index], __ATOMIC_ACQUIRE);
    if (state > PROS_CPU_FAILED ||
        (index == runtime->topology.bsp_index && state != PROS_CPU_ONLINE))
        return UINT32_MAX;
    return state;
}

uint32_t pros_cpu_runtime_online_count(const struct pros_cpu_runtime *runtime)
{
    uint32_t count = 0u;
    if (!pros_cpu_runtime_valid(runtime))
        return 0u;
    for (uint32_t i = 0u; i < runtime->topology.count; ++i) {
        uint32_t state = __atomic_load_n(&runtime->states[i], __ATOMIC_ACQUIRE);
        if (state > PROS_CPU_FAILED ||
            (i == runtime->topology.bsp_index && state != PROS_CPU_ONLINE))
            return 0u;
        if (state == PROS_CPU_ONLINE)
            ++count;
    }
    return count;
}
