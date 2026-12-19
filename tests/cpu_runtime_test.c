#include <stdio.h>
#include <string.h>
#include "cpu_runtime.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "cpu_runtime_test:%d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void)
{
    struct pros_cpu_topology topology;
    struct pros_cpu_topology previous_topology;
    struct pros_cpu_runtime runtime;
    uint32_t previous_states[3];
    uint32_t index = UINT32_MAX;
    memset(&topology, 0, sizeof(topology));
    memset(&runtime, 0xA5, sizeof(runtime));

    topology.count = 3u;
    topology.bsp_index = 1u;
    topology.cpus[0] = (struct pros_cpu_topology_entry){10u, 2u, 0u, 0u};
    topology.cpus[1] = (struct pros_cpu_topology_entry){11u, 7u, 0u, 1u};
    topology.cpus[2] = (struct pros_cpu_topology_entry){12u, 9u, 1u, 0u};

    CHECK(pros_cpu_runtime_init(&runtime, &topology) == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_online_count(&runtime) == 1u);
    CHECK(pros_cpu_runtime_state(&runtime, 1u) == PROS_CPU_ONLINE);
    CHECK(pros_cpu_runtime_state(&runtime, 0u) == PROS_CPU_DISCOVERED);
    CHECK(pros_cpu_runtime_find_apic_id(&runtime, 9u, &index) == PROS_CPU_RUNTIME_OK);
    CHECK(index == 2u);
    CHECK(pros_cpu_runtime_find_apic_id(&runtime, 0xFFFFu, &index) == PROS_CPU_RUNTIME_EAPICID);

    /* Lookup must fail closed on post-init topology corruption and preserve output. */
    {
        uint32_t saved_apic = runtime.topology.cpus[2].apic_id;
        index = UINT32_MAX;
        runtime.topology.cpus[2].apic_id = runtime.topology.cpus[0].apic_id;
        CHECK(pros_cpu_runtime_find_apic_id(&runtime, 2u, &index) ==
              PROS_CPU_RUNTIME_EINVAL);
        CHECK(index == UINT32_MAX);
        runtime.topology.cpus[2].apic_id = saved_apic;

        uint32_t saved_xapic_id = runtime.topology.cpus[0].apic_id;
        runtime.topology.cpus[0].apic_id = 0x100u;
        index = UINT32_MAX;
        CHECK(pros_cpu_runtime_find_apic_id(&runtime, 0x100u, &index) ==
              PROS_CPU_RUNTIME_EINVAL);
        CHECK(index == UINT32_MAX);
        runtime.topology.cpus[0].apic_id = saved_xapic_id;

        uint8_t saved_bsp = runtime.topology.cpus[1].is_bsp;
        runtime.topology.cpus[1].is_bsp = 0u;
        CHECK(pros_cpu_runtime_find_apic_id(&runtime, 2u, &index) ==
              PROS_CPU_RUNTIME_EINVAL);
        CHECK(index == UINT32_MAX);
        runtime.topology.cpus[1].is_bsp = saved_bsp;

        uint8_t saved_x2apic = runtime.topology.cpus[2].x2apic;
        runtime.topology.cpus[2].x2apic = 2u;
        CHECK(pros_cpu_runtime_find_apic_id(&runtime, 9u, &index) ==
              PROS_CPU_RUNTIME_EINVAL);
        CHECK(index == UINT32_MAX);
        runtime.topology.cpus[2].x2apic = saved_x2apic;

        uint32_t saved_uid = runtime.topology.cpus[2].processor_uid;
        runtime.topology.cpus[2].processor_uid =
            runtime.topology.cpus[0].processor_uid;
        CHECK(pros_cpu_runtime_find_apic_id(&runtime, 2u, &index) ==
              PROS_CPU_RUNTIME_EINVAL);
        CHECK(index == UINT32_MAX);
        runtime.topology.cpus[2].processor_uid = saved_uid;

        uint32_t saved_count = runtime.topology.count;
        runtime.topology.count = PROS_CPU_TOPOLOGY_MAX_CPUS + 1u;
        CHECK(pros_cpu_runtime_find_apic_id(&runtime, 2u, &index) ==
              PROS_CPU_RUNTIME_EINVAL);
        CHECK(index == UINT32_MAX);
        runtime.topology.count = saved_count;

        /* All lifecycle/query entry points must reject an oversized count
         * before indexing the fixed-size state array. */
        runtime.topology.count = PROS_CPU_TOPOLOGY_MAX_CPUS + 1u;
        CHECK(pros_cpu_runtime_state(&runtime, 0u) == UINT32_MAX);
        CHECK(pros_cpu_runtime_online_count(&runtime) == 0u);
        CHECK(pros_cpu_runtime_begin_start(&runtime, 0u) == PROS_CPU_RUNTIME_EINVAL);
        CHECK(pros_cpu_runtime_mark_online(&runtime, 0u, 2u) == PROS_CPU_RUNTIME_EINVAL);
        CHECK(pros_cpu_runtime_mark_failed(&runtime, 0u) == PROS_CPU_RUNTIME_EINVAL);
        CHECK(pros_cpu_runtime_begin_stop(&runtime, 0u) == PROS_CPU_RUNTIME_EINVAL);
        CHECK(pros_cpu_runtime_mark_offline(&runtime, 0u) == PROS_CPU_RUNTIME_EINVAL);
        runtime.topology.count = saved_count;

        uint32_t saved_bsp_index = runtime.topology.bsp_index;
        runtime.topology.bsp_index = runtime.topology.count;
        CHECK(pros_cpu_runtime_find_apic_id(&runtime, 2u, &index) ==
              PROS_CPU_RUNTIME_EINVAL);
        CHECK(index == UINT32_MAX);
        CHECK(pros_cpu_runtime_state(&runtime, 0u) == UINT32_MAX);
        CHECK(pros_cpu_runtime_online_count(&runtime) == 0u);
        CHECK(pros_cpu_runtime_begin_start(&runtime, 0u) == PROS_CPU_RUNTIME_EINVAL);
        runtime.topology.bsp_index = saved_bsp_index;

        /* An in-range but incorrect BSP index must not permit stopping the
         * real BSP or expose any state from a corrupted topology. */
        runtime.topology.bsp_index = 0u;
        CHECK(pros_cpu_runtime_state(&runtime, 1u) == UINT32_MAX);
        CHECK(pros_cpu_runtime_online_count(&runtime) == 0u);
        CHECK(pros_cpu_runtime_begin_stop(&runtime, 1u) == PROS_CPU_RUNTIME_EINVAL);
        runtime.topology.bsp_index = saved_bsp_index;
    }
    CHECK(pros_cpu_runtime_state(&runtime, topology.count) == UINT32_MAX);
    {
        uint32_t saved_state = __atomic_load_n(&runtime.states[topology.bsp_index],
                                               __ATOMIC_ACQUIRE);
        __atomic_store_n(&runtime.states[topology.bsp_index], UINT32_MAX,
                         __ATOMIC_RELEASE);
        CHECK(pros_cpu_runtime_state(&runtime, topology.bsp_index) == UINT32_MAX);
        CHECK(pros_cpu_runtime_online_count(&runtime) == 0u);
        __atomic_store_n(&runtime.states[topology.bsp_index], saved_state,
                         __ATOMIC_RELEASE);
    }
    CHECK(pros_cpu_runtime_state(NULL, 0u) == UINT32_MAX);
    CHECK(pros_cpu_runtime_find_apic_id(NULL, 0u, &index) == PROS_CPU_RUNTIME_EINVAL);
    CHECK(pros_cpu_runtime_find_apic_id(&runtime, 0u, NULL) == PROS_CPU_RUNTIME_EINVAL);

    CHECK(pros_cpu_runtime_begin_start(&runtime, 0u) == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_begin_start(&runtime, 0u) == PROS_CPU_RUNTIME_ESTATE);
    CHECK(pros_cpu_runtime_mark_online(&runtime, 0u, 3u) == PROS_CPU_RUNTIME_EAPICID);
    CHECK(pros_cpu_runtime_state(&runtime, 0u) == PROS_CPU_STARTING);
    CHECK(pros_cpu_runtime_mark_online(&runtime, 0u, 2u) == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_online_count(&runtime) == 2u);
    CHECK(pros_cpu_runtime_mark_failed(&runtime, 0u) == PROS_CPU_RUNTIME_ESTATE);

    CHECK(pros_cpu_runtime_begin_start(&runtime, 1u) == PROS_CPU_RUNTIME_EBSP);
    CHECK(pros_cpu_runtime_mark_online(&runtime, 1u, 7u) == PROS_CPU_RUNTIME_EBSP);
    CHECK(pros_cpu_runtime_mark_failed(&runtime, 1u) == PROS_CPU_RUNTIME_EBSP);
    CHECK(pros_cpu_runtime_begin_stop(&runtime, 1u) == PROS_CPU_RUNTIME_EBSP);
    CHECK(pros_cpu_runtime_mark_offline(&runtime, 1u) == PROS_CPU_RUNTIME_EBSP);
    CHECK(pros_cpu_runtime_begin_stop(&runtime, 0u) == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_mark_offline(&runtime, 0u) == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_online_count(&runtime) == 1u);
    CHECK(pros_cpu_runtime_mark_offline(&runtime, 0u) == PROS_CPU_RUNTIME_ESTATE);

    CHECK(pros_cpu_runtime_begin_start(&runtime, 2u) == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_mark_failed(&runtime, 2u) == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_begin_start(&runtime, 2u) == PROS_CPU_RUNTIME_ESTATE);

    /* Failed reinitialization must not partially replace a live registry. */
    previous_topology = runtime.topology;
    for (uint32_t i = 0u; i < 3u; ++i)
        previous_states[i] = pros_cpu_runtime_state(&runtime, i);
    topology.cpus[2].apic_id = topology.cpus[0].apic_id;
    CHECK(pros_cpu_runtime_init(&runtime, &topology) == PROS_CPU_RUNTIME_EINVAL);
    CHECK(memcmp(&runtime.topology, &previous_topology,
                 sizeof(previous_topology)) == 0);
    for (uint32_t i = 0u; i < 3u; ++i)
        CHECK(pros_cpu_runtime_state(&runtime, i) == previous_states[i]);
    CHECK(pros_cpu_runtime_init(NULL, &topology) == PROS_CPU_RUNTIME_EINVAL);

    puts("cpu_runtime_test: PASS");
    return 0;
}
