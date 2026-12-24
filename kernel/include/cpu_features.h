#ifndef PROSENJIT_CPU_FEATURES_H
#define PROSENJIT_CPU_FEATURES_H

#include <stdint.h>

struct pros_cpu_features {
    uint8_t has_msr;
    uint8_t has_pae;
    uint8_t has_apic;
};

/* Decode only CPUID.01H:EDX captured by the existing boot entry path.
 * This helper executes no privileged instruction and changes no CPU state. */
int pros_cpu_features_decode_leaf1_edx(
    uint32_t leaf1_edx, struct pros_cpu_features *out);

#endif
