#ifndef PROSENJIT_SCHEDULER_CPU_ADMISSION_H
#define PROSENJIT_SCHEDULER_CPU_ADMISSION_H
#include <stdint.h>
#include "cpu_local.h"
/* Global process/thread registries and scheduler state stay BSP-owned until
 * per-CPU execution state and lifetime references have been integrated. */
static inline int pros_scheduler_cpu_admitted(const struct pros_cpu_local *cpu)
{
    if (!cpu || cpu->self != (uint64_t)(uintptr_t)cpu ||
        cpu->logical_id >= 64u || cpu->topology_index != cpu->logical_id ||
        cpu->is_bsp != 1u)
        return 0;
    return __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) == 1u;
}
#endif
