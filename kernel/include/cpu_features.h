#ifndef PROSENJIT_CPU_FEATURES_H
#define PROSENJIT_CPU_FEATURES_H
#include <stdint.h>
struct pros_cpu_features { uint8_t has_msr, has_pae, has_apic; uint8_t has_long_mode, has_nx, has_x2apic; };
struct pros_cpu_hybrid_info {
    uint32_t is_hybrid;
    uint32_t core_type_valid;
    uint32_t core_type;
    uint32_t native_model_id;
};
#define PROS_CPU_CORE_TYPE_INTEL_ATOM 0x20u
#define PROS_CPU_CORE_TYPE_INTEL_CORE 0x40u
enum pros_cpu_required_feature {
    PROS_CPU_REQUIRED_MSR = 1u << 0, PROS_CPU_REQUIRED_PAE = 1u << 1,
    PROS_CPU_REQUIRED_APIC = 1u << 2, PROS_CPU_REQUIRED_LONG_MODE = 1u << 3,
    PROS_CPU_REQUIRED_NX = 1u << 4
};
#define PROS_CPU_REQUIRED_FEATURES (PROS_CPU_REQUIRED_MSR | PROS_CPU_REQUIRED_PAE | PROS_CPU_REQUIRED_APIC | PROS_CPU_REQUIRED_LONG_MODE | PROS_CPU_REQUIRED_NX)
int pros_cpu_features_decode(uint32_t max_basic_leaf, uint32_t leaf1_ecx,
    uint32_t leaf1_edx, uint32_t max_extended_leaf,
    uint32_t extended_leaf1_edx, struct pros_cpu_features *out);
int pros_cpu_hybrid_info_decode(uint32_t max_basic_leaf,
    uint32_t vendor_ebx, uint32_t vendor_edx, uint32_t vendor_ecx,
    uint32_t leaf7_edx, uint32_t leaf1a_eax,
    struct pros_cpu_hybrid_info *out);
uint32_t pros_cpu_features_required_missing(const struct pros_cpu_features *features);
#endif
