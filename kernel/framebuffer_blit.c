#include "framebuffer.h"

#define PROS_FRAMEBUFFER_MAX_WIDTH 16384u
#define PROS_FRAMEBUFFER_MAX_HEIGHT 16384u

int pros_framebuffer_blit_xrgb8888(volatile void *destination,
                                   uint64_t destination_size,
                                   uint32_t width, uint32_t height,
                                   uint32_t destination_pitch,
                                   uint32_t destination_format,
                                   const void *source,
                                   uint64_t source_size)
{
    volatile uint8_t *dst = (volatile uint8_t *)destination;
    const uint8_t *src = (const uint8_t *)source;
    uint64_t row_bytes, required_source, required_destination;

    if (!dst || !src || !width || !height ||
        width > PROS_FRAMEBUFFER_MAX_WIDTH ||
        height > PROS_FRAMEBUFFER_MAX_HEIGHT ||
        (destination_format != PROSENJIT_BOOT_FRAMEBUFFER_RGBX8888 &&
         destination_format != PROSENJIT_BOOT_FRAMEBUFFER_BGRX8888))
        return -1;

    row_bytes = (uint64_t)width * 4u;
    if ((uint64_t)destination_pitch < row_bytes)
        return -1;
    required_source = row_bytes * height;
    required_destination = (uint64_t)destination_pitch * height;
    if (required_source > source_size ||
        required_destination > destination_size)
        return -1;

    for (uint32_t y = 0u; y < height; ++y) {
        uint64_t source_row = (uint64_t)y * row_bytes;
        uint64_t destination_row = (uint64_t)y * destination_pitch;
        for (uint32_t x = 0u; x < width; ++x) {
            uint64_t pixel = (uint64_t)x * 4u;
            if (destination_format == PROSENJIT_BOOT_FRAMEBUFFER_BGRX8888) {
                dst[destination_row + pixel] = src[source_row + pixel];
                dst[destination_row + pixel + 1u] = src[source_row + pixel + 1u];
                dst[destination_row + pixel + 2u] = src[source_row + pixel + 2u];
            } else {
                dst[destination_row + pixel] = src[source_row + pixel + 2u];
                dst[destination_row + pixel + 1u] = src[source_row + pixel + 1u];
                dst[destination_row + pixel + 2u] = src[source_row + pixel];
            }
            dst[destination_row + pixel + 3u] = src[source_row + pixel + 3u];
        }
    }
    return 0;
}
