#include "apic_msr_probe.h"

#include <stdio.h>

static int expect(int condition, const char *message)
{
    if (condition)
        return 0;
    fprintf(stderr, "apic_msr_probe_test: %s\n", message);
    return 1;
}

int main(void)
{
    const uint64_t original = 0x00000000FEE00900ULL;
    enum pros_apic_msr_probe_outcome outcome = PROS_APIC_MSR_PROBE_INVALID;
    int failures = 0;

    failures += expect(
        pros_apic_msr_probe_classify(1, 0, -1, 0, original, original,
                                     &outcome) == 0 &&
        outcome == PROS_APIC_MSR_PROBE_FAULT_REJECTED,
        "exact-site #GP with unchanged IA32_APIC_BASE was not accepted");

    failures += expect(
        pros_apic_msr_probe_classify(1, 0, 0, 0, original, original,
                                     &outcome) == 0 &&
        outcome == PROS_APIC_MSR_PROBE_EMULATOR_IGNORED,
        "emulator-ignored reserved write with unchanged read-back was not accepted");

    failures += expect(
        pros_apic_msr_probe_classify(1, 0, -1, 0, original,
                                     original ^ (1ULL << 63), &outcome) != 0,
        "changed IA32_APIC_BASE value was incorrectly accepted");

    failures += expect(
        pros_apic_msr_probe_classify(1, -1, -1, 0, original, original,
                                     &outcome) != 0,
        "failed baseline RDMSR was incorrectly accepted");

    failures += expect(
        pros_apic_msr_probe_classify(1, 0, -1, -1, original, original,
                                     &outcome) != 0,
        "failed post-write RDMSR was incorrectly accepted");

    failures += expect(
        pros_apic_msr_probe_classify(0, -1, -1, -1, 0u, 0u,
                                     &outcome) == 0 &&
        outcome == PROS_APIC_MSR_PROBE_UNAVAILABLE,
        "CPUID.APIC=0 was not classified as unavailable");

    failures += expect(
        pros_apic_msr_probe_classify(1, 0, -1, 0, original, original,
                                     0) != 0,
        "null outcome pointer was incorrectly accepted");

    if (failures != 0)
        return 1;
    puts("APIC IA32_APIC_BASE reserved-write/read-back classification tests passed.");
    return 0;
}
