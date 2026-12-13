#include "apic.h"

/* Implemented in the x86-64 IDT assembly module. It returns nonzero only
 * when the exact RDMSR instruction raised a recoverable #GP. */
extern int pros_apic_rdmsr_safe(uint64_t *value);

int pros_apic_read_base_msr(uint8_t has_msr, uint8_t has_apic,
                            uint64_t *value)
{
    uint64_t raw = 0u;

    if (!value)
        return PROS_APIC_EINVAL;
    if (!has_msr || !has_apic)
        return PROS_APIC_EUNSUPPORTED;
    if (pros_apic_rdmsr_safe(&raw) != 0)
        return PROS_APIC_EUNSUPPORTED;

    *value = raw;
    return PROS_APIC_OK;
}
