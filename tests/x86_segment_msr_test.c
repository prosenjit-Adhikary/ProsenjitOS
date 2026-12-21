#include <assert.h>
#include <stdint.h>
#include "x86_segment_msr.h"

static uint32_t last_index;
static uint64_t fake_value = 0x0000123456789000ULL;
static uint64_t write_value;
static unsigned read_calls;
static unsigned write_calls;
static int read_result;
static int write_result;

int pros_x86_rdmsr_safe(uint32_t index, uint64_t *value)
{
    ++read_calls;
    last_index = index;
    if (read_result != 0)
        return read_result;
    *value = fake_value;
    return 0;
}

int pros_x86_wrmsr_safe(uint32_t index, uint64_t value)
{
    ++write_calls;
    last_index = index;
    write_value = value;
    return write_result;
}

int main(void)
{
    uint64_t value = 0xA5A5A5A5A5A5A5A5ULL;

    assert(pros_x86_segment_msr_read(0, PROS_X86_MSR_FS_BASE, &value) ==
           PROS_X86_SEGMENT_MSR_EUNSUPPORTED);
    assert(read_calls == 0u);
    assert(pros_x86_segment_msr_read(2, PROS_X86_MSR_FS_BASE, &value) ==
           PROS_X86_SEGMENT_MSR_EUNSUPPORTED);
    assert(read_calls == 0u);
    assert(pros_x86_segment_msr_read(1, 0x10u, &value) ==
           PROS_X86_SEGMENT_MSR_EINVAL);
    assert(pros_x86_segment_msr_read(1, PROS_X86_MSR_FS_BASE, 0) ==
           PROS_X86_SEGMENT_MSR_EINVAL);
    assert(read_calls == 0u);

    assert(pros_x86_segment_msr_read(1, PROS_X86_MSR_FS_BASE, &value) ==
           PROS_X86_SEGMENT_MSR_OK);
    assert(read_calls == 1u && last_index == PROS_X86_MSR_FS_BASE);
    assert(value == fake_value);

    value = 0xA5A5A5A5A5A5A5A5ULL;
    read_result = -1;
    assert(pros_x86_segment_msr_read(1, PROS_X86_MSR_GS_BASE, &value) ==
           PROS_X86_SEGMENT_MSR_EFAULT);
    assert(value == 0xA5A5A5A5A5A5A5A5ULL);

    assert(pros_x86_segment_msr_write(0, PROS_X86_MSR_GS_BASE, 0) ==
           PROS_X86_SEGMENT_MSR_EUNSUPPORTED);
    assert(write_calls == 0u);
    assert(pros_x86_segment_msr_write(2, PROS_X86_MSR_GS_BASE, 0) ==
           PROS_X86_SEGMENT_MSR_EUNSUPPORTED);
    assert(write_calls == 0u);
    assert(pros_x86_segment_msr_write(1, 0x10u, 0) ==
           PROS_X86_SEGMENT_MSR_EINVAL);
    assert(pros_x86_segment_msr_write(1, PROS_X86_MSR_GS_BASE,
                                      0x0000800000000000ULL) ==
           PROS_X86_SEGMENT_MSR_EINVAL);
    assert(write_calls == 0u);

    assert(pros_x86_segment_msr_write(1, PROS_X86_MSR_KERNEL_GS_BASE,
                                      0xFFFF900000123000ULL) ==
           PROS_X86_SEGMENT_MSR_OK);
    assert(write_calls == 1u);
    assert(last_index == PROS_X86_MSR_KERNEL_GS_BASE);
    assert(write_value == 0xFFFF900000123000ULL);

    write_result = -1;
    assert(pros_x86_segment_msr_write(1, PROS_X86_MSR_FS_BASE, 0) ==
           PROS_X86_SEGMENT_MSR_EFAULT);
    assert(write_calls == 2u);
    return 0;
}
