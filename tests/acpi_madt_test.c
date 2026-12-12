#include "acpi.h"
#include <stdio.h>
#include <string.h>

static uint8_t b[72];
#define C(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

static void w32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void seal(size_t length) {
    uint8_t sum = 0;
    b[9] = 0;
    for (size_t i = 0; i < length; ++i) sum = (uint8_t)(sum + b[i]);
    b[9] = (uint8_t)(0u - sum);
}

static void make(void) {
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

int main(void) {
    struct pros_acpi_madt o, old;

    make();
    memset(&o, 0xa5, sizeof(o));
    C(pros_acpi_parse_madt(b, 64, &o) == 0);
    C(o.lapic_address == 0xfee00000);
    C(o.cpu_count == 1 && o.cpu_apic_ids[0] == 2);
    C(o.ioapic_count == 1);
    C(o.ioapics[0].address == 0xfec00000 && o.ioapics[0].gsi_base == 0);

    old = o;
    C(pros_acpi_parse_madt(b, 63, &o) != 0);
    C(!memcmp(&o, &old, sizeof(o)));
    b[20] ^= 1;
    C(pros_acpi_parse_madt(b, 64, &o) != 0);
    b[20] ^= 1;

    make();
    b[45] = 1;
    seal(64);
    C(pros_acpi_parse_madt(b, 64, &o) != 0);

    make();
    b[53] = 0;
    seal(64);
    C(pros_acpi_parse_madt(b, 64, &o) != 0);

    /* A second enabled processor record with the same APIC ID must fail. */
    make();
    w32(b + 4, 72);
    b[64] = 0;
    b[65] = 8;
    b[66] = 0;
    b[67] = 2;
    w32(b + 68, 1);
    seal(72);
    C(pros_acpi_parse_madt(b, 72, &o) != 0);
    C(!memcmp(&o, &old, sizeof(o)));

    C(pros_acpi_parse_madt(0, 64, &o) != 0);
    C(pros_acpi_parse_madt(b, 72, 0) != 0);
    puts("ACPI MADT parser tests passed");
    return 0;
}
