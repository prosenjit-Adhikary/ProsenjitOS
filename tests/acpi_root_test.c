#include "acpi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_CAP 4096u
static uint8_t table[TEST_CAP];

static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0u; i < 4u; ++i)
        p[i] = (uint8_t)(v >> (i * 8u));
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4u, (uint32_t)(v >> 32));
}

static void finish(uint32_t length)
{
    table[9] = 0u;
    uint8_t sum = 0u;
    for (uint32_t i = 0u; i < length; ++i)
        sum = (uint8_t)(sum + table[i]);
    table[9] = (uint8_t)(0u - sum);
}

static void require(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "ACPI root test failed: %s\n", message);
        exit(1);
    }
}

static uint32_t root_header(const char *signature)
{
    memset(table, 0, sizeof(table));
    memcpy(table, signature, 4u);
    return 36u;
}


static void finish_rsdp_v1(void)
{
    table[8] = 0u;
    uint8_t sum = 0u;
    for (uint32_t i = 0u; i < 20u; ++i)
        sum = (uint8_t)(sum + table[i]);
    table[8] = (uint8_t)(0u - sum);
}

static void finish_rsdp_v2(uint32_t length)
{
    finish_rsdp_v1();
    table[32] = 0u;
    uint8_t sum = 0u;
    for (uint32_t i = 0u; i < length; ++i)
        sum = (uint8_t)(sum + table[i]);
    table[32] = (uint8_t)(0u - sum);
}

static void test_rsdp(void)
{
    struct pros_acpi_rsdp out;
    memset(table, 0, sizeof(table));
    memcpy(table, "RSD PTR ", 8u);
    put32(table + 16u, 0x00123000u);
    finish_rsdp_v1();
    require(pros_acpi_parse_rsdp(table, 20u, &out) == PROS_ACPI_OK,
            "valid ACPI 1.0 RSDP rejected");
    require(out.revision == 0u && out.is_xsdt == 0u &&
            out.root_address == 0x00123000u,
            "ACPI 1.0 RSDP selection incorrect");

    memset(table, 0, sizeof(table));
    memcpy(table, "RSD PTR ", 8u);
    table[15] = 2u;
    put32(table + 16u, 0x00124000u);
    put32(table + 20u, 36u);
    put64(table + 24u, 0x00000001FEE00000ULL);
    finish_rsdp_v2(36u);
    require(pros_acpi_parse_rsdp(table, 36u, &out) == PROS_ACPI_OK,
            "valid ACPI 2.0 RSDP rejected");
    require(out.revision == 2u && out.is_xsdt == 1u &&
            out.root_address == 0x00000001FEE00000ULL,
            "XSDT selection incorrect");

    put64(table + 24u, 0u);
    finish_rsdp_v2(36u);
    require(pros_acpi_parse_rsdp(table, 36u, &out) == PROS_ACPI_OK &&
            out.is_xsdt == 0u && out.root_address == 0x00124000u,
            "zero XSDT did not fall back to RSDT");

    table[32] ^= 1u;
    require(pros_acpi_parse_rsdp(table, 36u, &out) == PROS_ACPI_ECHECKSUM,
            "bad extended RSDP checksum accepted");
    table[32] ^= 1u;
    finish_rsdp_v2(36u);

    table[8] ^= 1u;
    require(pros_acpi_parse_rsdp(table, 36u, &out) == PROS_ACPI_ECHECKSUM,
            "bad legacy RSDP checksum accepted");
    table[8] ^= 1u;
    finish_rsdp_v2(36u);

    table[0] = 'X';
    require(pros_acpi_parse_rsdp(table, 36u, &out) == PROS_ACPI_EFORMAT,
            "invalid RSDP signature accepted");
    table[0] = 'R';
    finish_rsdp_v2(36u);

    require(pros_acpi_parse_rsdp(table, 19u, &out) == PROS_ACPI_EBOUNDS,
            "truncated legacy RSDP accepted");
    require(pros_acpi_parse_rsdp(table, 35u, &out) == PROS_ACPI_EBOUNDS,
            "truncated extended RSDP accepted");

    put32(table + 20u, 35u);
    finish_rsdp_v1();
    require(pros_acpi_parse_rsdp(table, 36u, &out) == PROS_ACPI_EBOUNDS,
            "undersized extended RSDP accepted");
    put32(table + 20u, 4097u);
    finish_rsdp_v1();
    require(pros_acpi_parse_rsdp(table, 4096u, &out) == PROS_ACPI_EBOUNDS,
            "oversized extended RSDP accepted");
    put32(table + 20u, 37u);
    finish_rsdp_v2(37u);
    require(pros_acpi_parse_rsdp(table, 36u, &out) == PROS_ACPI_EBOUNDS,
            "RSDP declared length beyond available accepted");

    put32(table + 20u, 36u);
    put64(table + 24u, 0u);
    put32(table + 16u, 0u);
    finish_rsdp_v2(36u);
    require(pros_acpi_parse_rsdp(table, 36u, &out) == PROS_ACPI_EFORMAT,
            "RSDP with no root pointer accepted");
    require(out.root_address == 0u && out.is_xsdt == 0u,
            "failed RSDP parse left partial output");

    put32(table + 16u, 0x00124000u);
    table[33] = 1u;
    finish_rsdp_v2(36u);
    require(pros_acpi_parse_rsdp(table, 36u, &out) == PROS_ACPI_EFORMAT,
            "nonzero RSDP reserved byte accepted");

    require(pros_acpi_parse_rsdp(NULL, 0u, &out) == PROS_ACPI_EINVAL,
            "null RSDP accepted");
    require(pros_acpi_parse_rsdp(table, 36u, NULL) == PROS_ACPI_EINVAL,
            "null RSDP output accepted");
}

int main(void)
{
    test_rsdp();
    struct pros_acpi_root out;
    uint32_t length = root_header("RSDT");
    put32(table + length, 0x00100000u);
    length += 4u;
    put32(table + length, 0x00200000u);
    length += 4u;
    put32(table + 4u, length);
    finish(length);
    require(pros_acpi_parse_root(table, length, 0u, &out) == PROS_ACPI_OK,
            "valid RSDT rejected");
    require(out.is_xsdt == 0u && out.entry_count == 2u &&
            out.entries[0] == 0x00100000u &&
            out.entries[1] == 0x00200000u,
            "RSDT entries decoded incorrectly");

    length = root_header("XSDT");
    put64(table + length, 0x00000001FEE00000ULL);
    length += 8u;
    put64(table + length, 0x0000000200100000ULL);
    length += 8u;
    put32(table + 4u, length);
    finish(length);
    require(pros_acpi_parse_root(table, length, 1u, &out) == PROS_ACPI_OK,
            "valid XSDT rejected");
    require(out.is_xsdt == 1u && out.entry_count == 2u &&
            out.entries[0] == 0x00000001FEE00000ULL &&
            out.entries[1] == 0x0000000200100000ULL,
            "XSDT 64-bit entries decoded incorrectly");

    require(pros_acpi_parse_root(table, length, 0u, &out) == PROS_ACPI_EFORMAT,
            "wrong root signature accepted");
    require(out.entry_count == 0u,
            "failed parse left partial root output");

    length = root_header("RSDT");
    put32(table + length, 0x00100000u);
    length += 4u;
    put32(table + 4u, length);
    finish(length);
    table[12] ^= 1u;
    require(pros_acpi_parse_root(table, length, 0u, &out) ==
            PROS_ACPI_ECHECKSUM, "bad root checksum accepted");
    table[12] ^= 1u;
    finish(length);

    length = root_header("RSDT");
    put32(table + length, 0u);
    length += 4u;
    put32(table + 4u, length);
    finish(length);
    require(pros_acpi_parse_root(table, length, 0u, &out) ==
            PROS_ACPI_EFORMAT, "null table address accepted");

    length = root_header("RSDT");
    put32(table + length, 0x00100000u);
    length += 4u;
    put32(table + length, 0x00100000u);
    length += 4u;
    put32(table + 4u, length);
    finish(length);
    require(pros_acpi_parse_root(table, length, 0u, &out) ==
            PROS_ACPI_EFORMAT, "duplicate table address accepted");

    length = root_header("XSDT");
    put64(table + length, 0x00100000u);
    length += 8u;
    put32(table + 4u, length);
    finish(length);
    require(pros_acpi_parse_root(table, length - 1u, 1u, &out) ==
            PROS_ACPI_EBOUNDS, "truncated XSDT accepted");

    length = root_header("RSDT");
    put32(table + length, 0x00100000u);
    length += 4u;
    table[length++] = 0xAAu;
    put32(table + 4u, length);
    finish(length);
    require(pros_acpi_parse_root(table, length, 0u, &out) ==
            PROS_ACPI_EBOUNDS, "partial RSDT entry accepted");

    length = root_header("XSDT");
    for (uint32_t i = 0u; i <= PROS_ACPI_MAX_ROOT_ENTRIES; ++i) {
        put64(table + length, 0x100000u + (uint64_t)i * 0x1000u);
        length += 8u;
    }
    put32(table + 4u, length);
    finish(length);
    require(pros_acpi_parse_root(table, length, 1u, &out) ==
            PROS_ACPI_ENOSPC, "oversized root table accepted");

    require(pros_acpi_parse_root(NULL, 0u, 0u, &out) ==
            PROS_ACPI_EINVAL, "null root table accepted");
    require(pros_acpi_parse_root(table, sizeof(table), 2u, &out) ==
            PROS_ACPI_EINVAL, "invalid root type accepted");
    require(pros_acpi_parse_root(table, 0u, 0u, NULL) ==
            PROS_ACPI_EINVAL, "null output accepted");

    puts("ACPI RSDP/RSDT/XSDT parser tests passed.");
    return 0;
}
