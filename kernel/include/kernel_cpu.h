#ifndef PROSENJIT_KERNEL_CPU_H
#define PROSENJIT_KERNEL_CPU_H

struct pros_cpu_local;

/* BSP-only current-CPU accessors. APs remain offline in this stage. */
struct pros_cpu_local *kernel_cpu_current_local(void);
struct pros_cpu_local *kernel_cpu_current_local_candidate(void);

#endif
