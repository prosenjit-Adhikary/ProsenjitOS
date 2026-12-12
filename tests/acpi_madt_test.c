#include "acpi.h"
#include <stdio.h>
#include <string.h>

static uint8_t b[128];
#define C(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

static void w32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void w64(uint8_t *p, uint64_t v)
{
    w32(p, (uint32_t)v);
    w32(p + 4, (uint32_t)(v >> 32));
}

static void seal(size_t length)
{
    uint8_t sum = 0u;
    b[9] = 0u;
    for (size_t i = 0u; i < length; ++i)
        sum = (uint8_t)(sum + b[i]);
    b[9] = (uint8_t)(0u - sum);
}

static void set_length(size_t length)
{
    w32(b + 4, (uint32_t)length);
    seal(length);
}

static void make(void)
{
    memset(b, 0, sizeof(b));
    memcpy(b, "APIC", 4);
    w32(b + 4, 64);
    b[8] = 5;
    w32(b + 36, 0xfee00000);
    w32(b + 40, 1);
    b[44] = 0;
    b[45] = 8;
    b[46] = 0;
    b[47] = 2;
    w32(b + 48, 1);
    b[52] = 1;
    b[53] = 12;
    b[54] = 3;
    w32(b + 56, 0xfec00000);
    w32(b + 60, 0);
    seal(64);
}

int main(void)
{
    struct pros_acpi_madt out, previous;

    make();
    memset(&out, 0xa5, sizeof(out));
    C(pros_acpi_parse_madt(b, 64, &out) == 0);
    C(out.lapic_address == 0xfee00000);
    C(out.cpu_count == 1 && out.cpu_apic_ids[0] == 2);
    C(out.ioapic_count == 1);
    C(out.ioapics[0].address == 0xfec00000 &&
      out.ioapics[0].gsi_base == 0);
    previous = out;

    C(pros_acpi_parse_madt(b, 63, &out) != 0);
    C(!memcmp(&out, &previous, sizeof(out)));
    b[20] ^= 1u;
    C(pros_acpi_parse_madt(b, 64, &out) != 0);
    b[20] ^= 1u;

    make();
    b[45] = 1u;
    seal(64);
    C(pros_acpi_parse_madt(b, 64, &out) != 0);

    make();
    b[53] = 0u;
    seal(64);
    C(pros_acpi_parse_madt(b, 64, &out) != 0);

    /* A duplicate enabled processor APIC ID must fail without changing out. */
    make();
    b[64] = 0u;
    b[65] = 8u;
    b[66] = 0u;
    b[67] = 2u;
    w32(b + 68, 1u);
    set_length(72);
    C(pros_acpi_parse_madt(b, 72, &out) != 0);
    C(!memcmp(&out, &previous, sizeof(out)));

    /* A valid single 64-bit LAPIC address override is accepted. */
    make();
    b[64] = 5u;
    b[65] = 12u;
    w64(b + 68, 0xfee01000u);
    set_length(76);
    C(pros_acpi_parse_madt(b, 76, &out) == 0);
    C(out.lapic_address == 0xfee01000u);

    /* Multiple overrides, reserved override bytes and unaligned addresses fail. */
    make();
    b[64] = 5u; b[65] = 12u;
    w64(b + 68, 0xfee01000u);
    b[76] = 5u; b[77] = 12u;
    w64(b + 80, 0xfee02000u);
    set_length(88);
    C(pros_acpi_parse_madt(b, 88, &out) != 0);

    make();
    b[64] = 5u; b[65] = 12u; b[66] = 1u;
    w64(b + 68, 0xfee01000u);
    set_length(76);
    C(pros_acpi_parse_madt(b, 76, &out) != 0);

    make();
    b[64] = 5u; b[65] = 12u;
    w64(b + 68, 0xfee01001u);
    set_length(76);
    C(pros_acpi_parse_madt(b, 76, &out) != 0);

    /* IOAPIC IDs, physical addresses and GSI bases must be unique. */
    make();
    b[64] = 1u; b[65] = 12u; b[66] = 4u;
    w32(b + 68, 0xfec01000u); w32(b + 72, 0u);
    set_length(76);
    C(pros_acpi_parse_madt(b, 76, &out) != 0);

    make();
    b[64] = 1u; b[65] = 12u; b[66] = 4u;
    w32(b + 68, 0xfec00000u); w32(b + 72, 24u);
    set_length(76);
    C(pros_acpi_parse_madt(b, 76, &out) != 0);

    make();
    b[64] = 1u; b[65] = 12u; b[66] = 4u; b[67] = 1u;
    w32(b + 68, 0xfec01000u); w32(b + 72, 24u);
    set_length(76);
    C(pros_acpi_parse_madt(b, 76, &out) != 0);

    /* Reserved MADT, LAPIC and x2APIC flag bits are rejected. */
    make(); w32(b + 40, 3u); seal(64);
    C(pros_acpi_parse_madt(b, 64, &out) != 0);

    make(); w32(b + 48, 5u); seal(64);
    C(pros_acpi_parse_madt(b, 64, &out) != 0);

    make();
    b[64] = 9u; b[65] = 16u; b[66] = 1u;
    w32(b + 68, 0x100u); w32(b + 72, 1u); w32(b + 76, 9u);
    set_length(80);
    C(pros_acpi_parse_madt(b, 80, &out) != 0);

    make();
    b[64] = 9u; b[65] = 16u;
    w32(b + 68, 0x100u); w32(b + 72, 5u); w32(b + 76, 9u);
    set_length(80);
    C(pros_acpi_parse_madt(b, 80, &out) != 0);

    C(pros_acpi_parse_madt(0, 64, &out) != 0);
    C(pros_acpi_parse_madt(b, 80, 0) != 0);
    puts("ACPI MADT parser adversarial tests passed");
    return 0;
}
