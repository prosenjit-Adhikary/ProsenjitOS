#ifndef PROSENJIT_SCHEDULER_CPU_ADMISSION_H
#define PROSENJIT_SCHEDULER_CPU_ADMISSION_H

#include <stdint.h>
#include "cpu_local.h"

/*
 * The current scheduler still owns global run-queue/current-thread/registry
 * state. Admit that implementation only on the validated online BSP until
 * per-CPU scheduler state and cross-CPU thread/process lifetime are complete.
 *
 * This is an execution fence, not an SMP scheduler implementation.
 */
static inline int pros_scheduler_cpu_admitted(
    const struct pros_cpu_local *cpu)
{
    if (!cpu || cpu->self != (uint64_t)(uintptr_t)cpu ||
        cpu->logical_id >= 64u ||
        cpu->topology_index != cpu->logical_id ||
        cpu->is_bsp != 1u)
        return 0;

    return __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) == 1u;
}

#endif
