#ifndef PROSENJIT_AP_CPU_PREPARE_H
#define PROSENJIT_AP_CPU_PREPARE_H

#include <stdint.h>
#include "cpu_arch.h"
#include "cpu_runtime.h"

#define PROS_AP_CPU_PREPARE_OK 0
#define PROS_AP_CPU_PREPARE_EINVAL -1
#define PROS_AP_CPU_PREPARE_ESTATE -2
#define PROS_AP_CPU_PREPARE_EBSP -3
#define PROS_AP_CPU_PREPARE_EUNSUPPORTED -4
#define PROS_AP_CPU_PREPARE_ERANGE -5
#define PROS_AP_CPU_PREPARE_EFORMAT -6
#define PROS_AP_CPU_PREPARE_EOVERLAP -7
#define PROS_AP_CPU_PREPARE_EARCH -8

#define PROS_AP_CPU_IDT_BYTES 4096u
#define PROS_AP_CPU_BOOTSTRAP_STACK_BYTES 16384u
#define PROS_AP_CPU_IST_STACK_BYTES 8192u
#define PROS_AP_CPU_PREPARE_LOW_LIMIT 0x40000000ULL
#define PROS_AP_CPU_PREPARE_LOW_BASE 0x00100000ULL
/*
 * BSP/AP idle bootstrap stacks are low-memory identity-mapped resources.
 * Keep the scheduler's later park path on exactly the same address contract
 * as initial AP stack handoff and private TSS preparation.
 */
static inline int pros_ap_cpu_bootstrap_stack_top_valid(uint64_t top)
{
    return (top & 0xFULL) == 0u &&
           top >= PROS_AP_CPU_PREPARE_LOW_BASE +
                      PROS_AP_CPU_BOOTSTRAP_STACK_BYTES &&
           top < PROS_AP_CPU_PREPARE_LOW_LIMIT;
}

struct pros_ap_cpu_arch_resources {
    const void *idt_source;
    uint32_t idt_source_bytes;
    void *idt_image;
    uint32_t idt_image_bytes;
    void *bootstrap_stack;
    void *ist1_stack;
    void *ist2_stack;
    void *ist3_stack;
};

/*
 * Prepare memory-resident per-AP resources only: a private 4-KiB IDT image,
 * independent bootstrap/IST stacks, and validated private GDT/TSS state.
 *
 * This function sends no INIT/SIPI, executes no LGDT/LTR/LIDT/WRMSR,
 * changes no runtime state and never publishes online or ipi_ready.
 */
int pros_ap_cpu_prepare_arch(
    const struct pros_cpu_runtime *runtime,
    struct pros_cpu_local_registry *local_registry,
    struct pros_cpu_arch_state *arch_storage,
    uint32_t logical_id,
    const struct pros_ap_cpu_arch_resources *resources);

#endif
