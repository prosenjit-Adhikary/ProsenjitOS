#include "acpi_discovery.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PHYS_BASE 0x1000u
#define PHYS_SIZE 0x5000u
static uint8_t memory[PHYS_SIZE];
static uint32_t maps, unmaps;
static int deny_reserved;
static int fail_mapping;

static void require(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "ACPI discovery test failed: %s\n", message);
        exit(1);
    }
}

static uint8_t *at(uint64_t physical, uint32_t length)
{
    if (physical < PHYS_BASE || physical - PHYS_BASE > PHYS_SIZE ||
        length > PHYS_SIZE - (uint32_t)(physical - PHYS_BASE))
        return 0;
    return memory + (uint32_t)(physical - PHYS_BASE);
}

static int is_reserved(void *context, uint64_t physical, uint64_t length)
{
    (void)context;
    if (deny_reserved || length == 0u || !at(physical, (uint32_t)length))
        return 0;
    return 1;
}

static int map_readonly(void *context, uint64_t physical, uint64_t length,
                        const void **mapped)
{
    (void)context;
    if (fail_mapping || !mapped || !at(physical, (uint32_t)length))
        return -1;
    ++maps;
    *mapped = at(physical, (uint32_t)length);
    return 0;
}

static void unmap_readonly(void *context, const void *mapped, uint64_t length)
{
    (void)context;
    (void)mapped;
    (void)length;
    ++unmaps;
}

static void put32(uint8_t *p, uint32_t value)
{
    for (uint32_t i = 0u; i < 4u; ++i)
        p[i] = (uint8_t)(value >> (i * 8u));
}
static void put64(uint8_t *p, uint64_t value)
{
    put32(p, (uint32_t)value);
    put32(p + 4u, (uint32_t)(value >> 32));
}
static void checksum(uint8_t *p, uint32_t length, uint32_t offset)
{
    p[offset] = 0u;
    uint8_t sum = 0u;
    for (uint32_t i = 0u; i < length; ++i)
        sum = (uint8_t)(sum + p[i]);
    p[offset] = (uint8_t)(0u - sum);
}

static void fixture(uint32_t root_entries, int two_madts)
{
    uint8_t *rsdp = at(0x1000u, 36u);
    uint8_t *xsdt = at(0x2000u, 36u + root_entries * 8u);
    uint8_t *madt = at(0x3000u, 44u);
    memset(memory, 0, sizeof(memory));
    memcpy(rsdp, "RSD PTR ", 8u);
    rsdp[15] = 2u;
    put32(rsdp + 20u, 36u);
    put64(rsdp + 24u, 0x2000u);
    checksum(rsdp, 20u, 8u);
    checksum(rsdp, 36u, 32u);

    memcpy(xsdt, "XSDT", 4u);
    put32(xsdt + 4u, 36u + root_entries * 8u);
    for (uint32_t i = 0u; i < root_entries; ++i)
        put64(xsdt + 36u + i * 8u, 0x3000u + (two_madts && i ? 0x1000u : 0u));
    checksum(xsdt, 36u + root_entries * 8u, 9u);

    memcpy(madt, "APIC", 4u);
    put32(madt + 4u, 44u);
    put32(madt + 36u, 0xFEE00000u);
    put32(madt + 40u, 1u);
    checksum(madt, 44u, 9u);
    if (two_madts) {
        uint8_t *second = at(0x4000u, 44u);
        memcpy(second, madt, 44u);
    }
}

int main(void)
{
    struct pros_acpi_physical_ops ops = {
        0, is_reserved, map_readonly, unmap_readonly
    };
    struct pros_acpi_discovery out;

    fixture(1u, 0);
    maps = unmaps = 0u;
    require(pros_acpi_discover(0x1000u, 36u, &ops, &out) ==
            PROS_ACPI_DISCOVERY_OK, "valid XSDT/MADT discovery failed");
    require(out.is_xsdt && out.has_madt && out.root_entry_count == 1u &&
            out.madt_physical == 0x3000u &&
            out.madt.local_apic_address == 0xFEE00000u,
            "discovered MADT metadata incorrect");
    require(maps == unmaps, "successful discovery leaked a mapping");

    deny_reserved = 1;
    require(pros_acpi_discover(0x1000u, 36u, &ops, &out) ==
            PROS_ACPI_DISCOVERY_ERESERVED,
            "unreserved RSDP accepted");
    deny_reserved = 0;

    fail_mapping = 1;
    require(pros_acpi_discover(0x1000u, 36u, &ops, &out) ==
            PROS_ACPI_DISCOVERY_EMAP,
            "mapping failure not propagated");
    fail_mapping = 0;

    fixture(2u, 1);
    maps = unmaps = 0u;
    require(pros_acpi_discover(0x1000u, 36u, &ops, &out) ==
            PROS_ACPI_DISCOVERY_EDUPLICATE,
            "duplicate MADT accepted");
    require(maps == unmaps, "duplicate-table path leaked a mapping");

    fixture(1u, 0);
    /* Replace the root entry with an unreserved/out-of-range address. */
    put64(at(0x2000u, 44u) + 36u, 0x9000u);
    checksum(at(0x2000u, 44u), 44u, 9u);
    maps = unmaps = 0u;
    require(pros_acpi_discover(0x1000u, 36u, &ops, &out) ==
            PROS_ACPI_DISCOVERY_ERESERVED,
            "unreserved MADT header accepted");
    require(maps == unmaps, "unreserved-table path leaked a mapping");

    puts("ACPI physical discovery tests passed.");
    return 0;
}
