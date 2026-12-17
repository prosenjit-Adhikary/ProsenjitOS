#include "acpi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_CAP 512u
static uint8_t table[TEST_CAP];

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}
static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4u; ++i) p[i] = (uint8_t)(v >> (i * 8u));
}
static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32));
}
static void finish(uint32_t length)
{
    table[9] = 0u;
    uint8_t sum = 0u;
    for (uint32_t i = 0; i < length; ++i) sum = (uint8_t)(sum + table[i]);
    table[9] = (uint8_t)(0u - sum);
}
static uint32_t base_table(void)
{
    memset(table, 0, sizeof(table));
    memcpy(table, "APIC", 4u);
    put32(table + 4, 44u);
    put32(table + 36, 0xFEE00000u);
    put32(table + 40, 1u);
    finish(44u);
    return 44u;
}
static uint32_t add(uint32_t at, const uint8_t *entry, uint32_t size)
{
    memcpy(table + at, entry, size);
    return at + size;
}
static void require(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "ACPI MADT test failed: %s\n", message);
        exit(1);
    }
}
int main(void)
{
    struct pros_acpi_madt out;
    uint32_t length = base_table();

    /* Valid LAPIC processor, IOAPIC, ISO, and unknown forward-compatible record. */
    const uint8_t cpu[] = {0u,8u,2u,1u,0u,0u,0u,0u};
    const uint8_t io[] = {1u,12u,3u,0u,0x00u,0x00u,0xC0u,0xFEu,
                          0x00u,0x00u,0x00u,0u};
    const uint8_t iso[] = {2u,10u,0u,9u,0u,0u,0u,0u,0x0Fu,0u};
    const uint8_t unknown[] = {0x7Fu,4u,0xAAu,0x55u};
    length = add(length, cpu, sizeof(cpu));
    length = add(length, io, sizeof(io));
    length = add(length, iso, sizeof(iso));
    length = add(length, unknown, sizeof(unknown));
    put32(table + 4, length); finish(length);
    require(pros_acpi_parse_madt(table, length, &out) == PROS_ACPI_OK,
            "valid MADT rejected");
    require(out.local_apic_address == 0xFEE00000u &&
            out.processor_count == 1u && out.processors[0].uid == 2u &&
            out.processors[0].apic_id == 1u && out.ioapic_count == 1u &&
            out.ioapics[0].id == 3u &&
            out.ioapics[0].address == 0xFEC00000u &&
            out.ioapics[0].gsi_base == 0u &&
            out.override_count == 1u && out.overrides[0].source == 9u &&
            out.overrides[0].gsi == 0u,
            "valid MADT fields decoded incorrectly");

    /* x2APIC records and 64-bit LAPIC address overrides are decoded. */
    length = base_table();
    uint8_t x2cpu[16] = {9u,16u,0u,0u};
    put16(x2cpu + 2, 0u);
    put32(x2cpu + 4, 0x12345678u);
    put32(x2cpu + 8, 1u);
    put32(x2cpu + 12, 77u);
    const uint8_t lapic_override_prefix[] = {5u,12u,0u,0u};
    length = add(length, x2cpu, sizeof(x2cpu));
    length = add(length, lapic_override_prefix,
                 sizeof(lapic_override_prefix));
    put64(table + length, 0x00000001FEE00000ULL);
    length += 8u;
    put32(table + 4, length); finish(length);
    require(pros_acpi_parse_madt(table, length, &out) == PROS_ACPI_OK &&
            out.processor_count == 1u &&
            out.processors[0].uid == 77u &&
            out.processors[0].apic_id == 0x12345678u &&
            out.local_apic_address == 0x00000001FEE00000ULL,
            "x2APIC or 64-bit LAPIC address override decoded incorrectly");

    /* Truncation and checksum failures must leave output fully cleared. */
    memset(&out, 0xA5, sizeof(out));
    require(pros_acpi_parse_madt(table, length - 1u, &out) == PROS_ACPI_EBOUNDS,
            "truncated MADT accepted");
    require(out.processor_count == 0u && out.ioapic_count == 0u,
            "truncated parse leaked partial output");
    put32(table + 4, length); table[20] ^= 1u;
    require(pros_acpi_parse_madt(table, length, &out) == PROS_ACPI_ECHECKSUM,
            "bad checksum accepted");
    table[20] ^= 1u; finish(length);

    /* Duplicate APIC identity and malformed record sizes are rejected. */
    length = base_table();
    length = add(length, cpu, sizeof(cpu));
    length = add(length, cpu, sizeof(cpu));
    put32(table + 4, length); finish(length);
    require(pros_acpi_parse_madt(table, length, &out) == PROS_ACPI_EFORMAT,
            "duplicate processor accepted");

    length = base_table();
    uint8_t bad_io[] = {1u,11u,3u,0u,0x00u,0x00u,0xC0u,0xFEu,0u,0u,0u};
    length = add(length, bad_io, sizeof(bad_io));
    put32(table + 4, length); finish(length);
    require(pros_acpi_parse_madt(table, length, &out) == PROS_ACPI_EFORMAT,
            "malformed IOAPIC record accepted");

    length = base_table();
    uint8_t bad_iso_bus[] = {2u,10u,1u,5u,0u,9u,0u,0u,0u,0u};
    length = add(length, bad_iso_bus, sizeof(bad_iso_bus));
    put32(table + 4, length); finish(length);
    require(pros_acpi_parse_madt(table, length, &out) == PROS_ACPI_EFORMAT,
            "non-ISA interrupt source override accepted");

    length = base_table();
    uint8_t bad_iso_source[] = {2u,10u,0u,16u,0u,9u,0u,0u,0u,0u};
    length = add(length, bad_iso_source, sizeof(bad_iso_source));
    put32(table + 4, length); finish(length);
    require(pros_acpi_parse_madt(table, length, &out) == PROS_ACPI_EFORMAT,
            "out-of-range ISA IRQ override source accepted");

    length = base_table();
    uint8_t bad_iso[] = {2u,10u,0u,5u,0u,9u,0u,0u,0x08u,0u};
    length = add(length, bad_iso, sizeof(bad_iso));
    put32(table + 4, length); finish(length);
    require(pros_acpi_parse_madt(table, length, &out) == PROS_ACPI_EFORMAT,
            "reserved ISO trigger encoding accepted");

    length = base_table();
    uint8_t bad_unknown[] = {0x7Fu,1u};
    length = add(length, bad_unknown, sizeof(bad_unknown));
    put32(table + 4, length); finish(length);
    require(pros_acpi_parse_madt(table, length, &out) == PROS_ACPI_EBOUNDS,
            "undersized unknown record accepted");

    require(pros_acpi_parse_madt(NULL, 0u, &out) == PROS_ACPI_EINVAL,
            "null table accepted");
    require(pros_acpi_parse_madt(table, sizeof(table), NULL) == PROS_ACPI_EINVAL,
            "null output accepted");
    puts("ACPI MADT parser tests passed.");
    return 0;
}
