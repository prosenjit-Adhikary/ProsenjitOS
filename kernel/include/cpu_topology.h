#ifndef PROSENJIT_CPU_TOPOLOGY_H
#define PROSENJIT_CPU_TOPOLOGY_H

#include <stdint.h>
#include "acpi_madt.h"

#define PROS_CPU_TOPOLOGY_OK 0
#define PROS_CPU_TOPOLOGY_EINVAL -1
#define PROS_CPU_TOPOLOGY_EFORMAT -2
#define PROS_CPU_TOPOLOGY_EDUPLICATE -3
#define PROS_CPU_TOPOLOGY_ENOBSP -4
#define PROS_CPU_TOPOLOGY_EUNSUPPORTED -5

#define PROS_CPU_TOPOLOGY_MAX_CPUS PROS_ACPI_MADT_MAX_CPUS

struct pros_cpu_topology_entry {
    uint32_t processor_uid;
    uint32_t apic_id;
    uint8_t x2apic;
    uint8_t is_bsp;
};

struct pros_cpu_topology {
    uint32_t count;
    uint32_t bsp_index;
    struct pros_cpu_topology_entry cpus[PROS_CPU_TOPOLOGY_MAX_CPUS];
};

/*
 * Build a bounded startup-candidate list from a validated MADT snapshot.
 * Disabled processors are omitted; the BSP must be present and enabled.
 * x2APIC candidates are accepted only when the caller explicitly confirms
 * that the platform path supports them. This function starts no APs.
 * Output is unchanged on every error.
 */
int pros_cpu_topology_build(const struct pros_acpi_madt_info *madt,
                            uint32_t bsp_apic_id, uint8_t x2apic_available,
                            struct pros_cpu_topology *out);

/* One-CPU fallback when firmware topology is unavailable or unsupported. */
int pros_cpu_topology_build_bsp(uint32_t bsp_apic_id,
                                struct pros_cpu_topology *out);

#endif
