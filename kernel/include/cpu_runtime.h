#ifndef PROSENJIT_CPU_RUNTIME_H
#define PROSENJIT_CPU_RUNTIME_H

#include <stdint.h>
#include "cpu_topology.h"

#define PROS_CPU_RUNTIME_OK 0
#define PROS_CPU_RUNTIME_EINVAL -1
#define PROS_CPU_RUNTIME_ESTATE -2
#define PROS_CPU_RUNTIME_EAPICID -3
#define PROS_CPU_RUNTIME_EBSP -4

enum pros_cpu_runtime_state {
    PROS_CPU_DISCOVERED = 0,
    PROS_CPU_STARTING = 1,
    PROS_CPU_ONLINE = 2,
    PROS_CPU_STOPPING = 3,
    PROS_CPU_OFFLINE = 4,
    PROS_CPU_FAILED = 5
};

/*
 * Bounded CPU lifecycle registry. This is synchronization/state policy only:
 * it does not send INIT/SIPI, install per-CPU tables, or make the scheduler SMP.
 * AP startup code must complete its local architecture setup before publishing
 * PROS_CPU_ONLINE through pros_cpu_runtime_mark_online().
 */
struct pros_cpu_runtime {
    struct pros_cpu_topology topology;
    volatile uint32_t states[PROS_CPU_TOPOLOGY_MAX_CPUS];
    volatile uint32_t online_count;
};

int pros_cpu_runtime_init(struct pros_cpu_runtime *runtime,
                          const struct pros_cpu_topology *topology);
int pros_cpu_runtime_find_apic_id(const struct pros_cpu_runtime *runtime,
                                  uint32_t apic_id, uint32_t *index);
int pros_cpu_runtime_begin_start(struct pros_cpu_runtime *runtime,
                                 uint32_t index);
int pros_cpu_runtime_mark_online(struct pros_cpu_runtime *runtime,
                                 uint32_t index, uint32_t observed_apic_id);
int pros_cpu_runtime_mark_failed(struct pros_cpu_runtime *runtime,
                                 uint32_t index);
int pros_cpu_runtime_begin_stop(struct pros_cpu_runtime *runtime,
                                uint32_t index);
int pros_cpu_runtime_mark_offline(struct pros_cpu_runtime *runtime,
                                  uint32_t index);
uint32_t pros_cpu_runtime_state(const struct pros_cpu_runtime *runtime,
                                uint32_t index);
uint32_t pros_cpu_runtime_online_count(const struct pros_cpu_runtime *runtime);

#endif
