#include "acpi_mcfg.h"

#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; \
} } while (0)

#define FIXTURE_SIZE (PROS_ACPI_MCFG_HEADER_SIZE + \
                      2u * PROS_ACPI_MCFG_ALLOCATION_SIZE)

static uint8_t fixture[FIXTURE_SIZE];

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4u, (uint32_t)(v >> 32));
}

static void checksum(uint8_t *p, size_t n)
{
    uint8_t sum = 0u;
    p[9] = 0u;
    for (size_t i = 0u; i < n; ++i)
        sum = (uint8_t)(sum + p[i]);
    p[9] = (uint8_t)(0u - sum);
}

static void set_entry(uint8_t *p, uint64_t base, uint16_t segment,
                      uint8_t first, uint8_t last)
{
    memset(p, 0, PROS_ACPI_MCFG_ALLOCATION_SIZE);
    put64(p, base);
    put16(p + 8u, segment);
    p[10] = first;
    p[11] = last;
}

static void init_fixture(void)
{
    memset(fixture, 0, sizeof(fixture));
    memcpy(fixture, "MCFG", 4u);
    put32(fixture + 4u, sizeof(fixture));
    fixture[8] = 1u;
    set_entry(fixture + 44u, 0xE0000000u, 0u, 0u, 63u);
    set_entry(fixture + 60u, 0xF0000000u, 1u, 0u, 31u);
    checksum(fixture, sizeof(fixture));
}

int main(void)
{
    struct pros_acpi_mcfg_allocation out[2];
    struct pros_acpi_mcfg_allocation sentinel[2];
    size_t count = 99u;

    init_fixture();
    CHECK(pros_acpi_mcfg_parse(fixture, sizeof(fixture), out, 2u, &count) ==
          PROS_ACPI_MCFG_OK);
    CHECK(count == 2u);
    CHECK(out[0].base_address == 0xE0000000u &&
          out[0].segment_group == 0u && out[0].start_bus == 0u &&
          out[0].end_bus == 63u);
    CHECK(out[1].base_address == 0xF0000000u &&
          out[1].segment_group == 1u && out[1].end_bus == 31u);

    memcpy(sentinel, out, sizeof(out));
    count = 77u;
    CHECK(pros_acpi_mcfg_parse(fixture, sizeof(fixture) - 1u, out, 2u,
                               &count) == PROS_ACPI_MCFG_EBOUNDS);
    CHECK(count == 77u && memcmp(out, sentinel, sizeof(out)) == 0);

    fixture[9] ^= 1u;
    CHECK(pros_acpi_mcfg_parse(fixture, sizeof(fixture), out, 2u, &count) ==
          PROS_ACPI_MCFG_ECHECKSUM);
    fixture[9] ^= 1u;

    fixture[8] = 2u;
    checksum(fixture, sizeof(fixture));
    CHECK(pros_acpi_mcfg_parse(fixture, sizeof(fixture), out, 2u, &count) ==
          PROS_ACPI_MCFG_EFORMAT);
    fixture[8] = 1u;
    checksum(fixture, sizeof(fixture));

    fixture[36] = 1u;
    checksum(fixture, sizeof(fixture));
    CHECK(pros_acpi_mcfg_parse(fixture, sizeof(fixture), out, 2u, &count) ==
          PROS_ACPI_MCFG_EFORMAT);
    fixture[36] = 0u;

    fixture[44u + 12u] = 1u;
    checksum(fixture, sizeof(fixture));
    CHECK(pros_acpi_mcfg_parse(fixture, sizeof(fixture), out, 2u, &count) ==
          PROS_ACPI_MCFG_EFORMAT);
    fixture[44u + 12u] = 0u;

    /* A non-1MiB-aligned ECAM base cannot be mapped as a bus window. */
    put64(fixture + 44u, 0xE0001000u);
    checksum(fixture, sizeof(fixture));
    CHECK(pros_acpi_mcfg_parse(fixture, sizeof(fixture), out, 2u, &count) ==
          PROS_ACPI_MCFG_EFORMAT);
    put64(fixture + 44u, 0xE0000000u);

    /* Same-segment overlapping bus ranges are ambiguous. */
    set_entry(fixture + 60u, 0xF0000000u, 0u, 32u, 70u);
    checksum(fixture, sizeof(fixture));
    CHECK(pros_acpi_mcfg_parse(fixture, sizeof(fixture), out, 2u, &count) ==
          PROS_ACPI_MCFG_EDUPLICATE);

    /* Distinct segment entries may not alias the same physical ECAM window. */
    set_entry(fixture + 60u, 0xE0100000u, 1u, 0u, 0u);
    checksum(fixture, sizeof(fixture));
    CHECK(pros_acpi_mcfg_parse(fixture, sizeof(fixture), out, 2u, &count) ==
          PROS_ACPI_MCFG_EDUPLICATE);

    set_entry(fixture + 60u, 0xF0000000u, 1u, 0u, 31u);
    put64(fixture + 44u, UINT64_MAX - 0xFFFFFu);
    checksum(fixture, sizeof(fixture));
    CHECK(pros_acpi_mcfg_parse(fixture, sizeof(fixture), out, 2u, &count) ==
          PROS_ACPI_MCFG_EOVERFLOW);

    init_fixture();
    CHECK(pros_acpi_mcfg_parse(fixture, sizeof(fixture), out, 1u, &count) ==
          PROS_ACPI_MCFG_ENOSPC);
    CHECK(pros_acpi_mcfg_parse(fixture, sizeof(fixture), out, 2u, 0) ==
          PROS_ACPI_MCFG_EINVAL);
    CHECK(pros_acpi_mcfg_parse(0, sizeof(fixture), out, 2u, &count) ==
          PROS_ACPI_MCFG_EINVAL);

    puts("ProsenjitOS: ACPI MCFG parser tests passed");
    return 0;
}
