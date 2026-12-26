#include "cpu_topology.h"

int pros_cpu_topology_build(const struct pros_acpi_madt_info *madt,
                            uint32_t bsp_apic_id, uint8_t x2apic_available,
                            struct pros_cpu_topology *out)
{
    struct pros_cpu_topology result = {0};
    uint8_t bsp_found = 0u;

    if (!madt || !out || x2apic_available > 1u)
        return PROS_CPU_TOPOLOGY_EINVAL;
    if (madt->cpu_count > PROS_ACPI_MADT_MAX_CPUS)
        return PROS_CPU_TOPOLOGY_EFORMAT;

    result.bsp_index = PROS_CPU_TOPOLOGY_MAX_CPUS;
    for (uint32_t i = 0u; i < madt->cpu_count; ++i) {
        const struct pros_acpi_madt_cpu *cpu = &madt->cpus[i];

        /* Revalidate the public snapshot; do not rely solely on its producer. */
        if (cpu->x2apic > 1u ||
            (cpu->flags & ~(PROS_ACPI_MADT_CPU_ENABLED |
                            PROS_ACPI_MADT_CPU_ONLINE_CAPABLE)) != 0u)
            return PROS_CPU_TOPOLOGY_EFORMAT;

        for (uint32_t j = 0u; j < i; ++j) {
            if (madt->cpus[j].apic_id == cpu->apic_id ||
                madt->cpus[j].processor_uid == cpu->processor_uid)
                return PROS_CPU_TOPOLOGY_EDUPLICATE;
        }

        if ((cpu->flags & (PROS_ACPI_MADT_CPU_ENABLED |
                           PROS_ACPI_MADT_CPU_ONLINE_CAPABLE)) == 0u)
            continue;

        if (cpu->x2apic && !x2apic_available)
            return PROS_CPU_TOPOLOGY_EUNSUPPORTED;
        if (!cpu->x2apic && cpu->apic_id > 0xFFu)
            return PROS_CPU_TOPOLOGY_EFORMAT;
        if (result.count >= PROS_CPU_TOPOLOGY_MAX_CPUS)
            return PROS_CPU_TOPOLOGY_EFORMAT;

        result.cpus[result.count].processor_uid = cpu->processor_uid;
        result.cpus[result.count].apic_id = cpu->apic_id;
        result.cpus[result.count].x2apic = cpu->x2apic;
        result.cpus[result.count].is_bsp =
            (uint8_t)(cpu->apic_id == bsp_apic_id);
        if (cpu->apic_id == bsp_apic_id) {
            if ((cpu->flags & PROS_ACPI_MADT_CPU_ENABLED) == 0u)
                return PROS_CPU_TOPOLOGY_ENOBSP;
            result.bsp_index = result.count;
            bsp_found = 1u;
        }
        ++result.count;
    }

    if (!bsp_found || result.count == 0u)
        return PROS_CPU_TOPOLOGY_ENOBSP;
    *out = result;
    return PROS_CPU_TOPOLOGY_OK;
}

/*
 * Construct a fail-closed BSP-only topology for boot paths without a usable
 * MADT/xAPIC identity. No AP candidate is invented or made online.
 */
int pros_cpu_topology_build_bsp(uint32_t bsp_apic_id,
                                struct pros_cpu_topology *out)
{
    struct pros_cpu_topology result = {0};
    if (!out || bsp_apic_id > 0xFFu)
        return PROS_CPU_TOPOLOGY_EINVAL;
    result.count = 1u;
    result.bsp_index = 0u;
    result.cpus[0].processor_uid = 0u;
    result.cpus[0].apic_id = bsp_apic_id;
    result.cpus[0].x2apic = 0u;
    result.cpus[0].is_bsp = 1u;
    *out = result;
    return PROS_CPU_TOPOLOGY_OK;
}
