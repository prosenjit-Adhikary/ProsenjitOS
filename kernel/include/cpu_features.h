#ifndef PROSENJIT_CPU_FEATURES_H
#define PROSENJIT_CPU_FEATURES_H
#include <stdint.h>
struct pros_cpu_features { uint8_t has_msr, has_pae, has_apic; uint8_t has_long_mode, has_nx, has_x2apic; };
enum pros_cpu_required_feature {
    PROS_CPU_REQUIRED_MSR = 1u << 0, PROS_CPU_REQUIRED_PAE = 1u << 1,
    PROS_CPU_REQUIRED_APIC = 1u << 2, PROS_CPU_REQUIRED_LONG_MODE = 1u << 3,
    PROS_CPU_REQUIRED_NX = 1u << 4
};
#define PROS_CPU_REQUIRED_FEATURES (PROS_CPU_REQUIRED_MSR | PROS_CPU_REQUIRED_PAE | PROS_CPU_REQUIRED_APIC | PROS_CPU_REQUIRED_LONG_MODE | PROS_CPU_REQUIRED_NX)
/* Pure decoder for bounded CPUID snapshots. Missing leaves decode as absent. */
int pros_cpu_features_decode(uint32_t max_basic_leaf, uint32_t leaf1_ecx,
    uint32_t leaf1_edx, uint32_t max_extended_leaf,
    uint32_t extended_leaf1_edx, struct pros_cpu_features *out);
/* x2APIC is optional; the current AP startup backend is xAPIC-only. */
uint32_t pros_cpu_features_required_missing(const struct pros_cpu_features *features);
#endif
