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
    PROS_CPU_READY = 2,
    PROS_CPU_ONLINE = 3,
    PROS_CPU_STOPPING = 4,
    PROS_CPU_OFFLINE = 5,
    PROS_CPU_FAILED = 6
};

/*
 * Bounded CPU lifecycle state registry. This records policy/state only: it
 * sends no INIT/SIPI, installs no per-CPU tables, and does not enable SMP
 * scheduling. AP startup must first finish its private descriptor/IDT/GS and
 * local-controller setup, then publish READY; only a separate BSP admission
 * step may transition READY -> ONLINE. READY is not scheduler admission.
 * The topology is immutable after initialization.
 */
struct pros_cpu_runtime {
    struct pros_cpu_topology topology;
    volatile uint32_t states[PROS_CPU_TOPOLOGY_MAX_CPUS];
};

int pros_cpu_runtime_init(struct pros_cpu_runtime *runtime,
                          const struct pros_cpu_topology *topology);
int pros_cpu_runtime_find_apic_id(const struct pros_cpu_runtime *runtime,
                                  uint32_t apic_id, uint32_t *index);
int pros_cpu_runtime_begin_start(struct pros_cpu_runtime *runtime,
                                 uint32_t index);
/* AP-owned C-entry publishes READY only after its local architecture setup. */
int pros_cpu_runtime_mark_ready(struct pros_cpu_runtime *runtime,
                                uint32_t index, uint32_t observed_apic_id);
/* BSP admission publishes ONLINE only from a validated READY state. */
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
