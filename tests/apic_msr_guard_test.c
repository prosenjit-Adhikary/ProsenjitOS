#include "apic.h"

#include <stdio.h>

static unsigned rdmsr_calls;
static unsigned wrmsr_calls;

int pros_apic_rdmsr_safe(uint32_t msr, uint64_t *value)
{
    (void)msr;
    (void)value;
    ++rdmsr_calls;
    return -1;
}

int pros_apic_wrmsr_safe(uint32_t msr, uint64_t value)
{
    (void)msr;
    (void)value;
    ++wrmsr_calls;
    return -1;
}

int main(void)
{
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0" : "=r"(flags));
    if ((flags & (1ULL << 9)) == 0u) {
        fputs("apic_msr_guard_test: host IF flag unexpectedly clear\n", stderr);
        return 1;
    }

    if (pros_apic_write_base_msr(PROS_APIC_BASE_ENABLE) != PROS_APIC_EBUSY) {
        fputs("apic_msr_guard_test: write was not rejected with IF=1\n", stderr);
        return 1;
    }
    if (rdmsr_calls != 0u || wrmsr_calls != 0u) {
        fputs("apic_msr_guard_test: privileged MSR helper was reached\n", stderr);
        return 1;
    }

    puts("APIC IA32_APIC_BASE write IF=0 guard runtime test passed.");
    return 0;
}
