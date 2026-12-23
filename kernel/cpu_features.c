#include "cpu_features.h"

#define CPUID_1_EDX_MSR (1u << 5)
#define CPUID_1_EDX_PAE (1u << 6)
#define CPUID_1_EDX_APIC (1u << 9)

int pros_cpu_features_decode_leaf1_edx(
    uint32_t leaf1_edx, struct pros_cpu_features *out)
{
    struct pros_cpu_features decoded;

    if (!out)
        return -1;

    decoded.has_msr = (leaf1_edx & CPUID_1_EDX_MSR) != 0u;
    decoded.has_pae = (leaf1_edx & CPUID_1_EDX_PAE) != 0u;
    decoded.has_apic = (leaf1_edx & CPUID_1_EDX_APIC) != 0u;
    *out = decoded;
    return 0;
}
