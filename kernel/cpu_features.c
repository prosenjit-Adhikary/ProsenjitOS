#include "cpu_features.h"
#define CPUID_1_ECX_X2APIC (1u << 21)
#define CPUID_1_EDX_MSR (1u << 5)
#define CPUID_1_EDX_PAE (1u << 6)
#define CPUID_1_EDX_APIC (1u << 9)
#define CPUID_EXT1_EDX_NX (1u << 20)
#define CPUID_EXT1_EDX_LM (1u << 29)
int pros_cpu_features_decode(uint32_t max_basic_leaf, uint32_t leaf1_ecx,
    uint32_t leaf1_edx, uint32_t max_extended_leaf,
    uint32_t extended_leaf1_edx, struct pros_cpu_features *out)
{
    struct pros_cpu_features decoded = {0u, 0u, 0u, 0u, 0u, 0u};
    if (!out) return -1;
    if (max_basic_leaf >= 1u) {
        decoded.has_msr = (leaf1_edx & CPUID_1_EDX_MSR) != 0u;
        decoded.has_pae = (leaf1_edx & CPUID_1_EDX_PAE) != 0u;
        decoded.has_apic = (leaf1_edx & CPUID_1_EDX_APIC) != 0u;
        decoded.has_x2apic = (leaf1_ecx & CPUID_1_ECX_X2APIC) != 0u;
    }
    if (max_extended_leaf >= 0x80000001u) {
        decoded.has_nx = (extended_leaf1_edx & CPUID_EXT1_EDX_NX) != 0u;
        decoded.has_long_mode = (extended_leaf1_edx & CPUID_EXT1_EDX_LM) != 0u;
    }
    *out = decoded;
    return 0;
}
int pros_cpu_hybrid_info_decode(uint32_t max_basic_leaf,
    uint32_t vendor_ebx, uint32_t vendor_edx, uint32_t vendor_ecx,
    uint32_t leaf7_edx, uint32_t leaf1a_eax,
    struct pros_cpu_hybrid_info *out)
{
    struct pros_cpu_hybrid_info decoded = {0u, 0u, 0u, 0u};
    const uint32_t genuine_intel_ebx = 0x756e6547u; /* Genu */
    const uint32_t genuine_intel_edx = 0x49656e69u; /* ineI */
    const uint32_t genuine_intel_ecx = 0x6c65746eu; /* ntel */
    int is_intel;
    if (!out) return -1;
    is_intel = vendor_ebx == genuine_intel_ebx &&
               vendor_edx == genuine_intel_edx &&
               vendor_ecx == genuine_intel_ecx;
    if (is_intel && max_basic_leaf >= 7u)
        decoded.is_hybrid = (leaf7_edx & (1u << 15)) != 0u;
    if (decoded.is_hybrid && max_basic_leaf >= 0x1Au && leaf1a_eax != 0u) {
        decoded.core_type_valid = 1u;
        decoded.core_type = (leaf1a_eax >> 24) & 0xFFu;
        decoded.native_model_id = leaf1a_eax & 0x00FFFFFFu;
    }
    *out = decoded;
    return 0;
}
uint32_t pros_cpu_features_required_missing(const struct pros_cpu_features *features)
{
    uint32_t missing = 0u;
    if (!features) return PROS_CPU_REQUIRED_FEATURES;
    if (!features->has_msr) missing |= PROS_CPU_REQUIRED_MSR;
    if (!features->has_pae) missing |= PROS_CPU_REQUIRED_PAE;
    if (!features->has_apic) missing |= PROS_CPU_REQUIRED_APIC;
    if (!features->has_long_mode) missing |= PROS_CPU_REQUIRED_LONG_MODE;
    if (!features->has_nx) missing |= PROS_CPU_REQUIRED_NX;
    return missing;
}
