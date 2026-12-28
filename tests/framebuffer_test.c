#include "framebuffer.h"

#include <stdio.h>
#include <stdint.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); return 1; \
} } while (0)

int main(void)
{
    const uint8_t source[16] = {
        0x11u, 0x22u, 0x33u, 0xFFu,
        0x44u, 0x55u, 0x66u, 0xFFu,
        0x77u, 0x88u, 0x99u, 0xFFu,
        0xAAu, 0xBBu, 0xCCu, 0xFFu
    };
    uint8_t destination[24] = {0};

    /* BGRX keeps the little-endian XRGB source byte order unchanged. */
    CHECK(pros_framebuffer_blit_xrgb8888(
        destination, sizeof(destination), 2u, 2u, 12u,
        PROSENJIT_BOOT_FRAMEBUFFER_BGRX8888, source, sizeof(source)) == 0);
    CHECK(destination[0] == 0x11u && destination[1] == 0x22u &&
          destination[2] == 0x33u && destination[3] == 0xFFu);
    CHECK(destination[4] == 0x44u && destination[5] == 0x55u &&
          destination[6] == 0x66u && destination[7] == 0xFFu);
    CHECK(destination[8] == 0u && destination[9] == 0u &&
          destination[10] == 0u && destination[11] == 0u);
    CHECK(destination[12] == 0x77u && destination[13] == 0x88u &&
          destination[14] == 0x99u && destination[15] == 0xFFu);
    CHECK(destination[16] == 0xAAu && destination[17] == 0xBBu &&
          destination[18] == 0xCCu && destination[19] == 0xFFu);

    /* RGBX swaps red/blue while preserving green and the unused byte. */
    for (uint32_t i = 0u; i < sizeof(destination); ++i)
        destination[i] = 0u;
    CHECK(pros_framebuffer_blit_xrgb8888(
        destination, sizeof(destination), 2u, 2u, 12u,
        PROSENJIT_BOOT_FRAMEBUFFER_RGBX8888, source, sizeof(source)) == 0);
    CHECK(destination[0] == 0x33u && destination[1] == 0x22u &&
          destination[2] == 0x11u && destination[3] == 0xFFu);
    CHECK(destination[12] == 0x99u && destination[13] == 0x88u &&
          destination[14] == 0x77u && destination[15] == 0xFFu);

    CHECK(pros_framebuffer_blit_xrgb8888(
        destination, sizeof(destination), 2u, 2u, 7u,
        PROSENJIT_BOOT_FRAMEBUFFER_BGRX8888, source, sizeof(source)) != 0);
    CHECK(pros_framebuffer_blit_xrgb8888(
        destination, 15u, 2u, 2u, 8u,
        PROSENJIT_BOOT_FRAMEBUFFER_BGRX8888, source, sizeof(source)) != 0);
    CHECK(pros_framebuffer_blit_xrgb8888(
        destination, sizeof(destination), 2u, 2u, 8u,
        PROSENJIT_BOOT_FRAMEBUFFER_BGRX8888, source, 15u) != 0);
    CHECK(pros_framebuffer_blit_xrgb8888(
        destination, sizeof(destination), 2u, 2u, 8u, 99u,
        source, sizeof(source)) != 0);
    CHECK(pros_framebuffer_blit_xrgb8888(
        destination, sizeof(destination), 0u, 2u, 8u,
        PROSENJIT_BOOT_FRAMEBUFFER_BGRX8888, source, sizeof(source)) != 0);
    CHECK(pros_framebuffer_blit_xrgb8888(
        destination, sizeof(destination), 16385u, 1u, 65540u,
        PROSENJIT_BOOT_FRAMEBUFFER_BGRX8888, source, sizeof(source)) != 0);

    puts("ProsenjitOS framebuffer blit tests passed");
    return 0;
}
