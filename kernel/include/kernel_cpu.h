#ifndef PROSENJIT_KERNEL_CPU_H
#define PROSENJIT_KERNEL_CPU_H

#include <stdint.h>

struct pros_cpu_local;
struct pros_process;

/* Resolve the executing CPU only after its online/GS_BASE publication. */
struct pros_cpu_local *kernel_cpu_current_local(void);
struct pros_cpu_local *kernel_cpu_current_local_candidate(void);
/* Invalidate one user VA on every CPU currently resident in active_mask.
 * A failed/ambiguous remote delivery returns nonzero; callers must quarantine
 * the address space and must not reclaim mappings or page-table storage. */
int kernel_tlb_shootdown_mask(uint64_t active_mask, uint64_t virtual_address);
int kernel_cpu_set_kernel_stack(uint64_t stack_top);
void kernel_cpu_set_current_process(struct pros_process *process);

#endif
