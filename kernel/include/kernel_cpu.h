#ifndef PROSENJIT_KERNEL_CPU_H
#define PROSENJIT_KERNEL_CPU_H

#include <stdint.h>

struct pros_cpu_local;
struct pros_cpu_local_registry;
struct pros_process;
struct pros_apic_lapic_probe;

/* Validated accessors for the CPU executing the current kernel path. */
struct pros_cpu_local *kernel_cpu_current_local(void);
struct pros_cpu_local *kernel_cpu_current_local_candidate(void);
struct pros_cpu_local_registry *kernel_cpu_local_registry(void);
const struct pros_apic_lapic_probe *kernel_cpu_lapic_probe(void);
int kernel_cpu_set_kernel_stack(uint64_t stack_top);
/* Return this CPU's validated RSP0, or zero when CPU/TSS metadata is invalid. */
uint64_t kernel_cpu_current_kernel_stack_top(void);
void kernel_cpu_set_current_process(struct pros_process *process);

#endif
