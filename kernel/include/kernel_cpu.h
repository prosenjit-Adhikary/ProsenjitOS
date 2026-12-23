#ifndef PROSENJIT_KERNEL_CPU_H
#define PROSENJIT_KERNEL_CPU_H

#include <stdint.h>

struct pros_cpu_local;
struct pros_cpu_arch_state;
struct pros_ap_startup_mailbox;

/*
 * BSP/xAPIC bootstrap accessors. They return NULL until LAPIC identity,
 * topology, CPU-local registry, and private architecture storage are ready.
 * They do not install GS_BASE or enable AP startup.
 */
struct pros_cpu_local *kernel_cpu_current_local(void);
/* Early AP C-entry identity check before the AP is published online. */
struct pros_cpu_local *kernel_cpu_current_local_candidate(void);
struct pros_cpu_arch_state *kernel_cpu_current_arch_state(
    struct pros_cpu_local **cpu_out);
/* Install the current BSP's prepared private GDT/TSS; AP startup stays gated. */
int kernel_cpu_install_current_arch(void);
/* First-stage AP GDT/TSS/IDT activation; leaves AP offline with IF clear. */
void kernel_ap_entry(struct pros_ap_startup_mailbox *mailbox,
                     uint64_t observed_apic_id, uint64_t logical_id);
/* Scheduler-facing RSP0 accessors; preserve the caller's interrupt state. */
int kernel_cpu_set_kernel_stack(uint64_t stack_top);
uint64_t kernel_cpu_get_kernel_stack(void);

#endif
