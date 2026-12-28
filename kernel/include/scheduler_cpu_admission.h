#ifndef PROSENJIT_SCHEDULER_CPU_ADMISSION_H
#define PROSENJIT_SCHEDULER_CPU_ADMISSION_H
#include <stdint.h>
#include "cpu_local.h"
/*
 * The run queue/registries are shared and lock-protected. A non-BSP CPU may
 * enter only after private architecture state, IDT, bootstrap/TSS stacks and
 * local IPI/timer dispatch are ready and the BSP release-published ONLINE.
 */
/* Zero means unpinned; a set bit admits only that logical CPU. */
static inline int pros_scheduler_thread_cpu_allowed(uint64_t affinity_mask,
                                                    uint32_t logical_id)
{
    return affinity_mask == 0u ||
           (logical_id < 64u &&
            (affinity_mask & (1ULL << logical_id)) != 0u);
}

static inline int pros_scheduler_cpu_admitted(const struct pros_cpu_local *cpu)
{
    uint32_t online;
    uint32_t ipi_ready;

    if (!cpu || cpu->self != (uint64_t)(uintptr_t)cpu ||
        cpu->logical_id >= 64u || cpu->topology_index != cpu->logical_id ||
        cpu->is_bsp > 1u)
        return 0;

    online = __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE);
    if (online != 1u)
        return 0;
    if (cpu->is_bsp == 1u)
        return 1;

    ipi_ready = __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE);
    return ipi_ready == 1u &&
           cpu->arch_state != 0u &&
           cpu->idt_base != 0u &&
           cpu->idt_limit == 4095u &&
           cpu->gdt_base != 0u &&
           cpu->tss_selector != 0u &&
           cpu->kernel_stack_top != 0u &&
           cpu->bootstrap_stack_top != 0u;
}
#endif
