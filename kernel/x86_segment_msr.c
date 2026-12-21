#include "x86_segment_msr.h"

extern int pros_x86_rdmsr_safe(uint32_t index, uint64_t *value);
extern int pros_x86_wrmsr_safe(uint32_t index, uint64_t value);

static int segment_msr_index_valid(uint32_t index)
{
    return index == PROS_X86_MSR_FS_BASE ||
           index == PROS_X86_MSR_GS_BASE ||
           index == PROS_X86_MSR_KERNEL_GS_BASE;
}

static int segment_msr_value_canonical(uint64_t value)
{
    const uint64_t upper = value >> 48;
    const uint64_t sign = (value >> 47) & 1u;
    return upper == (sign ? 0xFFFFu : 0u);
}

int pros_x86_segment_msr_read(uint8_t has_msr, uint32_t index,
                              uint64_t *value)
{
    uint64_t result;

    if (!value || !segment_msr_index_valid(index))
        return PROS_X86_SEGMENT_MSR_EINVAL;
    if (has_msr != 1u)
        return PROS_X86_SEGMENT_MSR_EUNSUPPORTED;
    if (pros_x86_rdmsr_safe(index, &result) != 0)
        return PROS_X86_SEGMENT_MSR_EFAULT;

    *value = result;
    return PROS_X86_SEGMENT_MSR_OK;
}

int pros_x86_segment_msr_write(uint8_t has_msr, uint32_t index,
                               uint64_t value)
{
    if (!segment_msr_index_valid(index) ||
        !segment_msr_value_canonical(value))
        return PROS_X86_SEGMENT_MSR_EINVAL;
    if (has_msr != 1u)
        return PROS_X86_SEGMENT_MSR_EUNSUPPORTED;
    return pros_x86_wrmsr_safe(index, value) == 0
        ? PROS_X86_SEGMENT_MSR_OK : PROS_X86_SEGMENT_MSR_EFAULT;
}
