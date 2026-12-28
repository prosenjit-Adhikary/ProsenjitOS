#ifndef PROSENJIT_APIC_MSR_PROBE_H
#define PROSENJIT_APIC_MSR_PROBE_H

#include <stdint.h>

/*
 * Classify the reserved IA32_APIC_BASE write probe only after both the
 * baseline and post-write RDMSR operations have succeeded. The WRMSR helper
 * returns zero on instruction success and nonzero only through its exact-site
 * #GP recovery path.
 */
enum pros_apic_msr_probe_outcome {
    PROS_APIC_MSR_PROBE_INVALID = 0,
    PROS_APIC_MSR_PROBE_UNAVAILABLE = 1,
    PROS_APIC_MSR_PROBE_FAULT_REJECTED = 2,
    PROS_APIC_MSR_PROBE_EMULATOR_IGNORED = 3
};

static inline int pros_apic_msr_probe_classify(
    int has_apic,
    int baseline_read_rc,
    int reserved_write_rc,
    int readback_rc,
    uint64_t baseline,
    uint64_t readback,
    enum pros_apic_msr_probe_outcome *outcome)
{
    if (!outcome)
        return -1;

    *outcome = PROS_APIC_MSR_PROBE_INVALID;
    if (!has_apic) {
        *outcome = PROS_APIC_MSR_PROBE_UNAVAILABLE;
        return 0;
    }

    if (baseline_read_rc != 0 || readback_rc != 0 || readback != baseline)
        return -1;

    *outcome = reserved_write_rc == 0
        ? PROS_APIC_MSR_PROBE_EMULATOR_IGNORED
        : PROS_APIC_MSR_PROBE_FAULT_REJECTED;
    return 0;
}

#endif
