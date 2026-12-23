#include "acpi_madt.h"

#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; \
} } while (0)

static uint8_t table[9000];

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v); put32(p + 4u, (uint32_t)(v >> 32));
}
static void finish_table(size_t length)
{
    uint8_t sum = 0u;
    put32(table + 4u, (uint32_t)length);
    table[9] = 0u;
    for (size_t i = 0u; i < length; ++i) sum = (uint8_t)(sum + table[i]);
    table[9] = (uint8_t)(0u - sum);
}
static size_t make_valid(void)
{
    memset(table, 0, sizeof(table));
    memcpy(table, "APIC", 4u);
    put32(table + 36u, 0xFEE00000u);
    put32(table + 40u, 1u);
    /* Enabled legacy local APIC processor. */
    table[44] = 0u; table[45] = 8u; table[46] = 2u; table[47] = 7u;
    put32(table + 48u, PROS_ACPI_MADT_CPU_ENABLED);
    /* I/O APIC. */
    table[52] = 1u; table[53] = 12u; table[54] = 3u;
    put32(table + 56u, 0xFEC00000u); put32(table + 60u, 0u);
    /* IRQ0 -> GSI2, active-high/edge conforming. */
    table[64] = 2u; table[65] = 10u; table[66] = 0u; table[67] = 0u;
    put32(table + 68u, 2u); put16(table + 72u, 0u);
    finish_table(74u);
    return 74u;
}

int main(void)
{
    struct pros_acpi_madt_info info;
    size_t length = make_valid();
    memset(&info, 0xA5, sizeof(info));
    CHECK(pros_acpi_madt_parse(table, length, &info) == PROS_ACPI_MADT_OK);
    CHECK(info.local_apic_address == 0xFEE00000u);
    CHECK(info.flags == PROS_ACPI_MADT_FLAG_PCAT_COMPAT);
    CHECK(info.cpu_count == 1u && info.cpus[0].apic_id == 7u);
    CHECK(info.cpus[0].processor_uid == 2u && !info.cpus[0].x2apic);
    CHECK(info.ioapic_count == 1u && info.ioapics[0].address == 0xFEC00000u);
    CHECK(info.ioapics[0].gsi_base == 0u && info.ioapics[0].id == 3u);
    CHECK(info.iso_count == 1u && info.isos[0].source == 0u);
    CHECK(info.isos[0].gsi == 2u);

    /* Local APIC NMI records are retained and resolved by UID/LINT. */
    table[74] = 4u; table[75] = 6u; table[76] = 2u;
    put16(table + 77u, 0u); table[79] = 1u;
    finish_table(80u);
    CHECK(pros_acpi_madt_parse(table, 80u, &info) == PROS_ACPI_MADT_OK);
    CHECK(info.nmi_count == 1u);
    uint16_t nmi_flags = 0xFFFFu;
    CHECK(pros_acpi_madt_find_lint_nmi(&info, 2u, 1u, &nmi_flags) == 1);
    CHECK(nmi_flags == 0u);
    CHECK(pros_acpi_madt_has_lint_nmi(&info, 2u, 1u) != 0);
    CHECK(pros_acpi_madt_find_lint_nmi(&info, 3u, 1u, &nmi_flags) == 0);
    CHECK(nmi_flags == 0u);
    length = make_valid();

    /* Output is unchanged on every rejected table. */
    struct pros_acpi_madt_info sentinel;
    memset(&sentinel, 0x5A, sizeof(sentinel));
    memcpy(&info, &sentinel, sizeof(info));
    CHECK(pros_acpi_madt_parse(table, length - 1u, &info) == PROS_ACPI_MADT_EBOUNDS);
    CHECK(memcmp(&info, &sentinel, sizeof(info)) == 0);
    table[10] ^= 1u;
    CHECK(pros_acpi_madt_parse(table, length, &info) == PROS_ACPI_MADT_ECHECKSUM);
    CHECK(memcmp(&info, &sentinel, sizeof(info)) == 0);

    length = make_valid();
    table[45] = 1u;
    finish_table(length);
    CHECK(pros_acpi_madt_parse(table, length, &info) == PROS_ACPI_MADT_EFORMAT);

    length = make_valid();
    table[65] = 1u;
    finish_table(length);
    CHECK(pros_acpi_madt_parse(table, length, &info) == PROS_ACPI_MADT_EFORMAT);

    length = make_valid();
    table[72] = 2u;
    finish_table(length);
    CHECK(pros_acpi_madt_parse(table, length, &info) == PROS_ACPI_MADT_EFORMAT);

    length = make_valid();
    table[74] = 0u; table[75] = 8u;
    table[76] = 3u; table[77] = 7u;
    put32(table + 78u, PROS_ACPI_MADT_CPU_ENABLED);
    finish_table(82u);
    CHECK(pros_acpi_madt_parse(table, 82u, &info) == PROS_ACPI_MADT_EDUPLICATE);

    /* A Local-APIC-only MADT is valid; IOAPIC is not mandatory. */
    memset(table, 0, sizeof(table));
    memcpy(table, "APIC", 4u);
    put32(table + 36u, 0xFEE00000u);
    table[44] = 0u; table[45] = 8u; table[46] = 0u; table[47] = 1u;
    put32(table + 48u, PROS_ACPI_MADT_CPU_ENABLED);
    finish_table(52u);
    CHECK(pros_acpi_madt_parse(table, 52u, &info) == PROS_ACPI_MADT_OK);
    CHECK(info.cpu_count == 1u && info.ioapic_count == 0u);

    /* x2APIC CPU records are decoded without truncating 32-bit APIC IDs. */
    memset(table, 0, sizeof(table));
    memcpy(table, "APIC", 4u);
    put32(table + 36u, 0xFEE00000u);
    table[44] = 9u; table[45] = 16u;
    put32(table + 48u, 0x12345678u);
    put32(table + 52u, PROS_ACPI_MADT_CPU_ONLINE_CAPABLE);
    put32(table + 56u, 42u);
    table[60] = 1u; table[61] = 12u; table[62] = 1u;
    put32(table + 64u, 0xFEC01000u); put32(table + 68u, 0u);
    table[72] = 10u; table[73] = 12u;
    put16(table + 74u, 0u); put32(table + 76u, 42u);
    table[80] = 0u;
    finish_table(84u);
    CHECK(pros_acpi_madt_parse(table, 84u, &info) == PROS_ACPI_MADT_OK);
    CHECK(info.cpu_count == 1u && info.cpus[0].x2apic);
    CHECK(info.cpus[0].apic_id == 0x12345678u);
    CHECK(info.cpus[0].processor_uid == 42u);
    CHECK(info.nmi_count == 1u);
    CHECK(pros_acpi_madt_find_lint_nmi(&info, 42u, 0u, &nmi_flags) == 1);

    /* Duplicate local NMI routes for the same processor/LINT fail closed. */
    memset(table, 0, sizeof(table));
    memcpy(table, "APIC", 4u);
    put32(table + 36u, 0xFEE00000u);
    table[44] = 0u; table[45] = 8u; table[46] = 0u; table[47] = 1u;
    put32(table + 48u, PROS_ACPI_MADT_CPU_ENABLED);
    table[52] = 4u; table[53] = 6u; table[54] = 0u;
    put16(table + 55u, 0u); table[57] = 1u;
    table[58] = 4u; table[59] = 6u; table[60] = 0u;
    put16(table + 61u, 0u); table[63] = 1u;
    finish_table(64u);
    CHECK(pros_acpi_madt_parse(table, 64u, &info) == PROS_ACPI_MADT_EDUPLICATE);

    /* A 64-bit Local APIC address override is accepted exactly once. */
    memset(table, 0, sizeof(table));
    memcpy(table, "APIC", 4u);
    put32(table + 36u, 0xFEE00000u);
    table[44] = 0u; table[45] = 8u; table[46] = 0u; table[47] = 1u;
    put32(table + 48u, PROS_ACPI_MADT_CPU_ENABLED);
    table[52] = 1u; table[53] = 12u; table[54] = 0u;
    put32(table + 56u, 0xFEC00000u);
    table[64] = 5u; table[65] = 12u;
    put64(table + 68u, 0x00000001FEE00000ULL);
    finish_table(76u);
    CHECK(pros_acpi_madt_parse(table, 76u, &info) == PROS_ACPI_MADT_OK);
    CHECK(info.local_apic_address == 0x00000001FEE00000ULL);
    table[76] = 5u; table[77] = 12u;
    put64(table + 80u, 0x00000002FEE00000ULL);
    finish_table(92u);
    CHECK(pros_acpi_madt_parse(table, 92u, &info) == PROS_ACPI_MADT_EFORMAT);

    /* Unknown well-formed entries are skipped, malformed lengths are not. */
    table[76] = 0x7Fu; table[77] = 2u;
    finish_table(78u);
    CHECK(pros_acpi_madt_parse(table, 78u, &info) == PROS_ACPI_MADT_OK);
    table[77] = 0u;
    finish_table(78u);
    CHECK(pros_acpi_madt_parse(table, 82u, &info) == PROS_ACPI_MADT_EFORMAT);

    CHECK(pros_acpi_madt_parse(0, 72u, &info) == PROS_ACPI_MADT_EINVAL);
    CHECK(pros_acpi_madt_parse(table, 72u, 0) == PROS_ACPI_MADT_EINVAL);

    /* Unknown entries are forward-compatible, but parsing work is capped. */
    memset(table, 0, sizeof(table));
    memcpy(table, "APIC", 4u);
    put32(table + 36u, 0xFEE00000u);
    table[44] = 0u; table[45] = 8u; table[46] = 0u; table[47] = 1u;
    put32(table + 48u, PROS_ACPI_MADT_CPU_ENABLED);
    table[52] = 1u; table[53] = 12u; table[54] = 0u;
    put32(table + 56u, 0xFEC00000u);
    for (uint32_t i = 0u; i < PROS_ACPI_MADT_MAX_ENTRIES + 1u; ++i) {
        table[64u + i * 2u] = 0x7Fu;
        table[65u + i * 2u] = 2u;
    }
    size_t large_length = 64u + (PROS_ACPI_MADT_MAX_ENTRIES + 1u) * 2u;
    finish_table(large_length);
    CHECK(pros_acpi_madt_parse(table, large_length, &info) == PROS_ACPI_MADT_ENOSPC);

    puts("ProsenjitOS: ACPI MADT bounded parser tests passed");
    return 0;
}
