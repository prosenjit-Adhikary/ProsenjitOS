#ifndef PROSENJIT_KERNEL_CPU_H
#define PROSENJIT_KERNEL_CPU_H

#include <stdint.h>

struct pros_cpu_local;
struct pros_cpu_arch_state;

/*
 * BSP/xAPIC bootstrap accessors. They return NULL until LAPIC identity,
 * topology, CPU-local registry, and private architecture storage are ready.
 * They do not install GS_BASE or enable AP startup.
 */
struct pros_cpu_local *kernel_cpu_current_local(void);
struct pros_cpu_arch_state *kernel_cpu_current_arch_state(
    struct pros_cpu_local **cpu_out);

#endif
