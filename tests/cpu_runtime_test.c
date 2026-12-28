#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "cpu_runtime.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "cpu_runtime_test:%d: %s\n", __LINE__, #x); return 1; } } while (0)

struct start_race {
    struct pros_cpu_runtime *runtime;
    _Atomic uint32_t *go;
    int result;
};

static void *start_racer(void *opaque)
{
    struct start_race *race = (struct start_race *)opaque;
    while (atomic_load_explicit(race->go, memory_order_acquire) == 0u)
        sched_yield();
    race->result = pros_cpu_runtime_begin_start(race->runtime, 0u);
    return NULL;
}

int main(void)
{
    struct pros_cpu_topology topology;
    struct pros_cpu_topology previous_topology;
    struct pros_cpu_runtime runtime;
    struct pros_cpu_runtime failed_runtime;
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
    CHECK(pros_cpu_runtime_init(&failed_runtime, &topology) == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_online_count(&runtime) == 1u);
    CHECK(pros_cpu_runtime_state(&runtime, 1u) == PROS_CPU_ONLINE);
    CHECK(pros_cpu_runtime_state(&runtime, 0u) == PROS_CPU_DISCOVERED);
    CHECK(pros_cpu_runtime_find_apic_id(&runtime, 9u, &index) == PROS_CPU_RUNTIME_OK);
    CHECK(index == 2u);
    CHECK(pros_cpu_runtime_find_apic_id(&runtime, 0xFFFFu, &index) == PROS_CPU_RUNTIME_EAPICID);
    CHECK(pros_cpu_runtime_state(&runtime, topology.count) == UINT32_MAX);
    CHECK(pros_cpu_runtime_state(NULL, 0u) == UINT32_MAX);
    CHECK(pros_cpu_runtime_find_apic_id(NULL, 0u, &index) == PROS_CPU_RUNTIME_EINVAL);
    CHECK(pros_cpu_runtime_find_apic_id(&runtime, 0u, NULL) == PROS_CPU_RUNTIME_EINVAL);

    /* Exactly one concurrent caller may claim DISCOVERED -> STARTING. */
    {
        _Atomic uint32_t go;
        pthread_t threads[2];
        struct start_race races[2] = {
            {&runtime, &go, PROS_CPU_RUNTIME_EINVAL},
            {&runtime, &go, PROS_CPU_RUNTIME_EINVAL}
        };
        atomic_init(&go, 0u);
        CHECK(pthread_create(&threads[0], NULL, start_racer, &races[0]) == 0);
        CHECK(pthread_create(&threads[1], NULL, start_racer, &races[1]) == 0);
        atomic_store_explicit(&go, 1u, memory_order_release);
        CHECK(pthread_join(threads[0], NULL) == 0);
        CHECK(pthread_join(threads[1], NULL) == 0);
        CHECK((races[0].result == PROS_CPU_RUNTIME_OK &&
               races[1].result == PROS_CPU_RUNTIME_ESTATE) ||
              (races[1].result == PROS_CPU_RUNTIME_OK &&
               races[0].result == PROS_CPU_RUNTIME_ESTATE));
    }
    /* STARTING is not online: even the correct APIC ID cannot bypass READY. */
    CHECK(pros_cpu_runtime_mark_online(&runtime, 0u, 2u) == PROS_CPU_RUNTIME_ESTATE);
    CHECK(pros_cpu_runtime_online_count(&runtime) == 1u);
    CHECK(pros_cpu_runtime_mark_ready(&runtime, 0u, 3u) == PROS_CPU_RUNTIME_EAPICID);
    CHECK(pros_cpu_runtime_state(&runtime, 0u) == PROS_CPU_STARTING);
    CHECK(pros_cpu_runtime_mark_ready(&runtime, 0u, 2u) == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_state(&runtime, 0u) == PROS_CPU_READY);
    CHECK(pros_cpu_runtime_online_count(&runtime) == 1u);
    CHECK(pros_cpu_runtime_mark_ready(&runtime, 0u, 2u) == PROS_CPU_RUNTIME_ESTATE);
    CHECK(pros_cpu_runtime_mark_online(&runtime, 0u, 3u) == PROS_CPU_RUNTIME_EAPICID);
    CHECK(pros_cpu_runtime_state(&runtime, 0u) == PROS_CPU_READY);
    CHECK(pros_cpu_runtime_mark_online(&runtime, 0u, 2u) == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_state(&runtime, 0u) == PROS_CPU_ONLINE);
    CHECK(pros_cpu_runtime_online_count(&runtime) == 2u);
    CHECK(pros_cpu_runtime_mark_failed(&runtime, 0u) == PROS_CPU_RUNTIME_ESTATE);

    CHECK(pros_cpu_runtime_begin_stop(&runtime, 1u) == PROS_CPU_RUNTIME_EBSP);
    CHECK(pros_cpu_runtime_begin_stop(&runtime, 0u) == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_mark_offline(&runtime, 0u) == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_online_count(&runtime) == 1u);
    CHECK(pros_cpu_runtime_mark_offline(&runtime, 0u) == PROS_CPU_RUNTIME_ESTATE);

    /* FAILED is allowed from STARTING or READY, never from ONLINE. Keep
     * independent runtime fixtures so tests never roll a terminal state back. */
    CHECK(pros_cpu_runtime_begin_start(&failed_runtime, 2u) ==
          PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_mark_failed(&failed_runtime, 2u) ==
          PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_state(&failed_runtime, 2u) == PROS_CPU_FAILED);
    CHECK(pros_cpu_runtime_begin_start(&failed_runtime, 2u) ==
          PROS_CPU_RUNTIME_ESTATE);

    /* READY -> FAILED is a separate permitted failure boundary. */
    CHECK(pros_cpu_runtime_begin_start(&runtime, 2u) ==
          PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_mark_ready(&runtime, 2u, 9u) ==
          PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_state(&runtime, 2u) == PROS_CPU_READY);
    CHECK(pros_cpu_runtime_online_count(&runtime) == 1u);
    CHECK(pros_cpu_runtime_begin_stop(&runtime, 2u) ==
          PROS_CPU_RUNTIME_ESTATE);
    CHECK(pros_cpu_runtime_mark_failed(&runtime, 2u) ==
          PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_state(&runtime, 2u) == PROS_CPU_FAILED);

    /* Corrupt registry metadata must fail closed rather than index arbitrary state. */
    runtime.topology.count = PROS_CPU_TOPOLOGY_MAX_CPUS + 1u;
    CHECK(pros_cpu_runtime_begin_start(&runtime, 0u) == PROS_CPU_RUNTIME_EINVAL);
    runtime.topology = topology;
    for (uint32_t i = 0u; i < 3u; ++i)
        previous_states[i] = pros_cpu_runtime_state(&runtime, i);
    previous_topology = runtime.topology;
    topology.cpus[2].apic_id = topology.cpus[0].apic_id;
    CHECK(pros_cpu_runtime_init(&runtime, &topology) == PROS_CPU_RUNTIME_EINVAL);
    CHECK(memcmp(&runtime.topology, &previous_topology,
                 sizeof(previous_topology)) == 0);
    for (uint32_t i = 0u; i < 3u; ++i)
        CHECK(pros_cpu_runtime_state(&runtime, i) == previous_states[i]);
    CHECK(pros_cpu_runtime_init(NULL, &topology) == PROS_CPU_RUNTIME_EINVAL);

    puts("cpu_runtime_test: PASS (STARTING->READY->ONLINE publication, APIC identity, failure and concurrent start claim)");
    return 0;
}
