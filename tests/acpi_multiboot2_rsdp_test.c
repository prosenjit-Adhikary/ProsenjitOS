#include "acpi.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void checksum(uint8_t *p, size_t n, size_t at)
{
    uint8_t sum = 0u;
    p[at] = 0u;
    for (size_t i = 0u; i < n; ++i)
        sum = (uint8_t)(sum + p[i]);
    p[at] = (uint8_t)(0u - sum);
}

static void make_v2(uint8_t rsdp[36])
{
    memset(rsdp, 0, 36u);
    memcpy(rsdp, "RSD PTR ", 8u);
    rsdp[15] = 2u;
    put32(rsdp + 16u, 0x1000u);
    put32(rsdp + 20u, 36u);
    rsdp[24] = 0x00u;
    rsdp[25] = 0x20u;
    checksum(rsdp, 20u, 8u);
    checksum(rsdp, 36u, 32u);
}

static void make_v0(uint8_t rsdp[20])
{
    memset(rsdp, 0, 20u);
    memcpy(rsdp, "RSD PTR ", 8u);
    rsdp[15] = 0u;
    put32(rsdp + 16u, 0x1000u);
    checksum(rsdp, 20u, 8u);
}

static void tag(uint8_t *p, uint32_t type, uint32_t size)
{
    put32(p, type);
    put32(p + 4u, size);
}

int main(void)
{
    uint8_t info[128] = {0};
    uint8_t rsdp[36], out[64];
    size_t out_size = 0u;

    /* GRUB may emit type 14 first as a 20-byte prefix of a revision-2 RSDP.
     * The parser must skip that incomplete prefix and use the type-15 tag. */
    make_v2(rsdp);
    put32(info, 96u);
    tag(info + 8u, 14u, 28u);
    memcpy(info + 16u, rsdp, 20u);
    tag(info + 40u, 15u, 44u);
    memcpy(info + 48u, rsdp, 36u);
    tag(info + 88u, 0u, 8u);
    memset(out, 0xa5, sizeof(out));
    CHECK(pros_acpi_extract_rsdp_from_multiboot2(
        info, 96u, out, sizeof(out), &out_size) == 0);
    CHECK(out_size == 36u && memcmp(out, rsdp, 36u) == 0);

    /* A corrupt optional type-14 legacy copy must not hide a valid type-15. */
    memset(info, 0, sizeof(info));
    make_v2(rsdp);
    put32(info, 96u);
    tag(info + 8u, 14u, 28u);
    memcpy(info + 16u, rsdp, 20u);
    info[24u] ^= 0x80u; /* Corrupt only the legacy 20-byte checksum. */
    tag(info + 40u, 15u, 44u);
    memcpy(info + 48u, rsdp, 36u);
    tag(info + 88u, 0u, 8u);
    out_size = 0u;
    CHECK(pros_acpi_extract_rsdp_from_multiboot2(
        info, 96u, out, sizeof(out), &out_size) == 0);
    CHECK(out_size == 36u && memcmp(out, rsdp, 36u) == 0);

    /* A genuine legacy revision-0 type-14 tag remains a valid fallback. */
    memset(info, 0, sizeof(info));
    make_v0(rsdp);
    put32(info, 48u);
    tag(info + 8u, 14u, 28u);
    memcpy(info + 16u, rsdp, 20u);
    tag(info + 40u, 0u, 8u);
    out_size = 0u;
    CHECK(pros_acpi_extract_rsdp_from_multiboot2(
        info, 48u, out, sizeof(out), &out_size) == 0);
    CHECK(out_size == 20u && memcmp(out, rsdp, 20u) == 0);

    /* Missing tags and malformed new-format payloads fail closed. */
    memset(info, 0, sizeof(info));
    put32(info, 16u);
    tag(info + 8u, 0u, 8u);
    CHECK(pros_acpi_extract_rsdp_from_multiboot2(
        info, 16u, out, sizeof(out), &out_size) == -5);

    memset(info, 0, sizeof(info));
    put32(info, 56u);
    tag(info + 8u, 15u, 44u);
    memcpy(info + 16u, rsdp, 20u);
    put32(info + 36u, 36u);
    tag(info + 48u, 0u, 8u);
    CHECK(pros_acpi_extract_rsdp_from_multiboot2(
        info, 56u, out, sizeof(out), &out_size) == -45);

    puts("Multiboot2 ACPI RSDP extraction regression tests passed");
    return 0;
}
