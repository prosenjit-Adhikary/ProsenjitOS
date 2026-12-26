#include <stdio.h>
#include <string.h>
#include "cpu_topology.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "cpu_topology_test:%d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void)
{
    struct pros_acpi_madt_info madt;
    struct pros_cpu_topology topology, before;
    memset(&madt, 0, sizeof(madt));
    memset(&topology, 0xA5, sizeof(topology));

    madt.cpu_count = 4u;
    madt.cpus[0] = (struct pros_acpi_madt_cpu){0u, 2u, PROS_ACPI_MADT_CPU_ENABLED, 0u};
    madt.cpus[1] = (struct pros_acpi_madt_cpu){1u, 7u, PROS_ACPI_MADT_CPU_ENABLED, 0u};
    madt.cpus[2] = (struct pros_acpi_madt_cpu){2u, 9u, PROS_ACPI_MADT_CPU_ONLINE_CAPABLE, 0u};
    madt.cpus[3] = (struct pros_acpi_madt_cpu){3u, 10u, 0u, 0u};
    CHECK(pros_cpu_topology_build(&madt, 2u, 0u, &topology) == PROS_CPU_TOPOLOGY_OK);
    CHECK(topology.count == 3u && topology.bsp_index == 0u);
    CHECK(topology.cpus[0].is_bsp == 1u && topology.cpus[2].apic_id == 9u);

    before = topology;
    madt.cpus[1].apic_id = 2u;
    CHECK(pros_cpu_topology_build(&madt, 2u, 0u, &topology) == PROS_CPU_TOPOLOGY_EDUPLICATE);
    CHECK(memcmp(&topology, &before, sizeof(topology)) == 0);
    madt.cpus[1].apic_id = 7u;
    madt.cpus[1].processor_uid = 0u;
    CHECK(pros_cpu_topology_build(&madt, 2u, 0u, &topology) == PROS_CPU_TOPOLOGY_EDUPLICATE);
    madt.cpus[1].processor_uid = 1u;

    madt.cpus[2].x2apic = 1u;
    madt.cpus[2].apic_id = 0x1234u;
    CHECK(pros_cpu_topology_build(&madt, 2u, 0u, &topology) == PROS_CPU_TOPOLOGY_EUNSUPPORTED);
    CHECK(pros_cpu_topology_build(&madt, 2u, 1u, &topology) == PROS_CPU_TOPOLOGY_OK);
    madt.cpus[2].x2apic = 0u;
    CHECK(pros_cpu_topology_build(&madt, 2u, 0u, &topology) == PROS_CPU_TOPOLOGY_EFORMAT);

    madt.cpus[2].apic_id = 9u;
    CHECK(pros_cpu_topology_build(&madt, 99u, 0u, &topology) == PROS_CPU_TOPOLOGY_ENOBSP);
    madt.cpus[0].flags = PROS_ACPI_MADT_CPU_ONLINE_CAPABLE;
    CHECK(pros_cpu_topology_build(&madt, 2u, 0u, &topology) == PROS_CPU_TOPOLOGY_ENOBSP);
    madt.cpus[0].flags = PROS_ACPI_MADT_CPU_ENABLED;

    madt.cpus[3].flags = 0x80000000u;
    CHECK(pros_cpu_topology_build(&madt, 2u, 0u, &topology) == PROS_CPU_TOPOLOGY_EFORMAT);
    madt.cpus[3].flags = 0u;
    madt.cpus[3].x2apic = 2u;
    CHECK(pros_cpu_topology_build(&madt, 2u, 0u, &topology) == PROS_CPU_TOPOLOGY_EFORMAT);
    madt.cpus[3].x2apic = 0u;

    madt.cpu_count = PROS_ACPI_MADT_MAX_CPUS + 1u;
    CHECK(pros_cpu_topology_build(&madt, 2u, 0u, &topology) == PROS_CPU_TOPOLOGY_EFORMAT);
    CHECK(pros_cpu_topology_build(NULL, 2u, 0u, &topology) == PROS_CPU_TOPOLOGY_EINVAL);
    CHECK(pros_cpu_topology_build(&madt, 2u, 2u, &topology) == PROS_CPU_TOPOLOGY_EINVAL);
    puts("cpu_topology_test: PASS");
    return 0;
}
