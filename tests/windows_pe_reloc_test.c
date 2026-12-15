#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "abi/windows_pe.h"

static int fail(const char *message)
{
    fprintf(stderr, "windows_pe_reloc_test: %s\n", message);
    return 1;
}

static void put16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void put32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void put64(uint8_t *p, uint64_t value)
{
    put32(p, (uint32_t)value);
    put32(p + 4u, (uint32_t)(value >> 32));
}

static uint64_t get64(const uint8_t *p)
{
    uint64_t value = 0u;
    for (uint32_t i = 0u; i < 8u; ++i)
        value |= (uint64_t)p[i] << (i * 8u);
    return value;
}

static void fixture(uint8_t *image)
{
    memset(image, 0, 0x3000u);
    put32(image + 0x2000u, 0x1000u);
    put32(image + 0x2004u, 12u);
    put16(image + 0x2008u, (uint16_t)((10u << 12) | 0x120u));
    put16(image + 0x200Au, 0u);
    put64(image + 0x1120u, 0x0000000140001234ULL);
}

int main(void)
{
    uint8_t image[0x3000];
    fixture(image);
    if (pros_win_pe_apply_relocations(image, sizeof(image), 0x2000u,
                                      12u, 0x10000000LL) != PROS_WIN_PE_OK)
        return fail("valid DIR64 relocation rejected");
    if (get64(image + 0x1120u) != 0x0000000140001234ULL + 0x10000000ULL)
        return fail("DIR64 relocation value incorrect");

    fixture(image);
    if (pros_win_pe_apply_relocations(image, sizeof(image), 0x2000u,
                                      12u, -0x1000LL) != PROS_WIN_PE_OK ||
        get64(image + 0x1120u) != 0x0000000140000234ULL)
        return fail("negative relocation delta incorrect");

    fixture(image);
    put16(image + 0x2008u, (uint16_t)((3u << 12) | 0x120u));
    if (pros_win_pe_apply_relocations(image, sizeof(image), 0x2000u,
                                      12u, 0x1000LL) != PROS_WIN_PE_ENOTSUP)
        return fail("unsupported relocation type accepted");

    fixture(image);
    put32(image + 0x2004u, 11u);
    if (pros_win_pe_apply_relocations(image, sizeof(image), 0x2000u,
                                      12u, 0x1000LL) != PROS_WIN_PE_EFORMAT)
        return fail("odd relocation block size accepted");

    fixture(image);
    put32(image + 0x2000u, 0x3000u);
    if (pros_win_pe_apply_relocations(image, sizeof(image), 0x2000u,
                                      12u, 0x1000LL) != PROS_WIN_PE_EFORMAT)
        return fail("out-of-image relocation page accepted");

    fixture(image);
    memcpy(image + 0x1800u, image + 0x2000u, 12u);
    put32(image + 0x1800u, 0x1000u);
    put16(image + 0x1808u, (uint16_t)((10u << 12) | 0xFFCu));
    if (pros_win_pe_apply_relocations(image, 0x2000u, 0x1800u,
                                      12u, 0x1000LL) != PROS_WIN_PE_EBOUNDS)
        return fail("relocation target crossing image end accepted");

    fixture(image);
    put64(image + 0x1120u, UINT64_MAX - 4u);
    if (pros_win_pe_apply_relocations(image, sizeof(image), 0x2000u,
                                      12u, 8LL) != PROS_WIN_PE_EBOUNDS)
        return fail("positive relocation arithmetic overflow accepted");

    fixture(image);
    put32(image + 0x2004u, 14u);
    put16(image + 0x200Cu, (uint16_t)((10u << 12) | 0x128u));
    put64(image + 0x1128u, UINT64_MAX - 4u);
    if (pros_win_pe_apply_relocations(image, sizeof(image), 0x2000u,
                                      14u, 8LL) != PROS_WIN_PE_EBOUNDS ||
        get64(image + 0x1120u) != 0x0000000140001234ULL)
        return fail("relocation overflow partially modified the image");

    fixture(image);
    if (pros_win_pe_apply_relocations(image, sizeof(image), 0x2000u,
                                      12u, 0) != PROS_WIN_PE_OK)
        return fail("zero relocation delta failed");
    if (pros_win_pe_apply_relocations(image, sizeof(image), 0x2000u,
                                      0x1001u, 0) != PROS_WIN_PE_EBOUNDS)
        return fail("out-of-image relocation directory accepted");
    if (pros_win_pe_apply_relocations(image, sizeof(image), 0u, 0u, 1) !=
        PROS_WIN_PE_ENOTSUP)
        return fail("missing relocation directory accepted for nonzero delta");

    puts("Windows x64 PE relocation tests passed.");
    return 0;
}
