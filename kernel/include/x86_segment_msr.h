#ifndef PROSENJIT_X86_SEGMENT_MSR_H
#define PROSENJIT_X86_SEGMENT_MSR_H

#include <stdint.h>

#define PROS_X86_SEGMENT_MSR_OK 0
#define PROS_X86_SEGMENT_MSR_EINVAL -1
#define PROS_X86_SEGMENT_MSR_EUNSUPPORTED -2
#define PROS_X86_SEGMENT_MSR_EFAULT -3

#define PROS_X86_MSR_FS_BASE         0xC0000100u
#define PROS_X86_MSR_GS_BASE         0xC0000101u
#define PROS_X86_MSR_KERNEL_GS_BASE  0xC0000102u

/*
 * Fault-contained accessors for the three x86-64 segment-base MSRs only.
 * has_msr must come from the executing CPU's validated CPUID feature record.
 * These routines do not enable CR4.FSGSBASE, execute SWAPGS, or decide whether
 * a canonical value is appropriate for a particular transition state.
 * Callers must serialize access and enforce per-thread/per-CPU ownership.
 */
int pros_x86_segment_msr_read(uint8_t has_msr, uint32_t index,
                              uint64_t *value);
int pros_x86_segment_msr_write(uint8_t has_msr, uint32_t index,
                               uint64_t value);

#endif
