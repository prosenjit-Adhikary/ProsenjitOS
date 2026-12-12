#include "apic.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "apic_base_test:%d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void)
{
    struct pros_apic_base_info info;
    struct pros_acpi_madt_info madt;
    memset(&info, 0xA5, sizeof(info));
    CHECK(pros_apic_decode_base_msr(0xFEE00900ULL, 1u, 1u, 36u, &info) == PROS_APIC_OK);
    CHECK(info.physical_base == 0xFEE00000ULL);
    CHECK(info.globally_enabled == 1u && info.x2apic_enabled == 0u && info.is_bsp == 1u);
    CHECK(pros_apic_decode_base_msr(0xFEE00D00ULL, 1u, 1u, 36u, &info) == PROS_APIC_OK);
    CHECK(info.x2apic_enabled == 1u);
    CHECK(pros_apic_decode_base_msr(0xFEE00800ULL, 0u, 1u, 36u, &info) == PROS_APIC_EUNSUPPORTED);
    CHECK(pros_apic_decode_base_msr(0xFEE00800ULL, 1u, 0u, 36u, &info) == PROS_APIC_EUNSUPPORTED);
    CHECK(pros_apic_decode_base_msr(0xFEE00800ULL, 1u, 1u, 31u, &info) == PROS_APIC_EFORMAT);
    CHECK(pros_apic_decode_base_msr(0xFEE00001ULL, 1u, 1u, 36u, &info) == PROS_APIC_OK);
    CHECK(pros_apic_decode_base_msr(0x1000000000ULL, 1u, 1u, 36u, &info) == PROS_APIC_ERANGE);
    CHECK(pros_apic_decode_base_msr(0xFEE00800ULL, 1u, 1u, 36u, 0) == PROS_APIC_EINVAL);

    memset(&madt, 0, sizeof(madt));
    madt.local_apic_address = 0xFEE00000ULL;
    madt.ioapic_count = 2u;
    madt.ioapics[0].address = 0xFEC00000u;
    madt.ioapics[1].address = 0xFEC01000u;
    madt.iso_count = 1u;
    madt.isos[0].bus = 0u;
    madt.isos[0].source = 1u;
    CHECK(pros_apic_validate_madt_topology(&madt, 36u) == PROS_APIC_OK);
    madt.ioapics[1].address = 0xFEC00000u;
    CHECK(pros_apic_validate_madt_topology(&madt, 36u) == PROS_APIC_EOVERLAP);
    madt.ioapics[1].address = 0xFEC01000u;
    madt.local_apic_address = 0xFEC00000u;
    CHECK(pros_apic_validate_madt_topology(&madt, 36u) == PROS_APIC_EOVERLAP);
    madt.local_apic_address = 0xFEE00000ULL;
    madt.isos[0].bus = 1u;
    CHECK(pros_apic_validate_madt_topology(&madt, 36u) == PROS_APIC_EFORMAT);
    puts("APIC base/topology validation tests passed.");
    return 0;
}
