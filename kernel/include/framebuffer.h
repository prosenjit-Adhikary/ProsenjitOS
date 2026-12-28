#ifndef PROSENJIT_FRAMEBUFFER_H
#define PROSENJIT_FRAMEBUFFER_H

#include <stdint.h>
#include "abi/boot.h"

/* Copy a tightly packed XRGB8888 source into a validated 32-bit RGB/BGR
 * framebuffer. Destination pitch is measured in bytes and may include
 * per-row padding. Returns zero on success, negative on invalid input. */
int pros_framebuffer_blit_xrgb8888(volatile void *destination,
                                   uint64_t destination_size,
                                   uint32_t width, uint32_t height,
                                   uint32_t destination_pitch,
                                   uint32_t destination_format,
                                   const void *source,
                                   uint64_t source_size);

/* Register and bind the boot-provided framebuffer as a native display device.
 * Returns PROS_DRIVER_ENODEV when the boot handoff contains no framebuffer. */
struct pros_boot_v1_header;
int pros_framebuffer_driver_init(const struct pros_boot_v1_header *handoff);

#endif
