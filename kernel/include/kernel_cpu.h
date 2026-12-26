#ifndef PROSENJIT_KERNEL_CPU_H
#define PROSENJIT_KERNEL_CPU_H

#include <stdint.h>

struct pros_cpu_local;
struct pros_process;

/*
 * Resolve the executing xAPIC identity against the immutable CPU topology.
 * The candidate accessor may return an offline AP record during its private
 * startup handshake; only the normal accessor requires online publication.
 * AP scheduler admission remains disabled until the later SMP lifetime/TLB gates.
 */
struct pros_cpu_local *kernel_cpu_current_local(void);
struct pros_cpu_local *kernel_cpu_current_local_candidate(void);
int kernel_cpu_set_kernel_stack(uint64_t stack_top);
void kernel_cpu_set_current_process(struct pros_process *process);

#endif
