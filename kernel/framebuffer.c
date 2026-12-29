#include "framebuffer.h"

#include "display.h"
#include "driver.h"
#include "paging.h"

#define PROS_FRAMEBUFFER_MAX_WIDTH 16384u
#define PROS_FRAMEBUFFER_MAX_HEIGHT 16384u
#define PROS_FRAMEBUFFER_VENDOR 0x5052u
#define PROS_FRAMEBUFFER_DEVICE 0x4642u

struct pros_framebuffer_state {
    uint64_t physical;
    uint64_t size;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t format;
    volatile uint8_t *mapped;
};

static struct pros_framebuffer_state framebuffer_state;
static struct pros_display_backend framebuffer_backend;

static int framebuffer_get_info(void *context,
                                struct pros_display_info *info)
{
    const struct pros_framebuffer_state *state =
        (const struct pros_framebuffer_state *)context;
    if (!state || !info || !state->mapped)
        return PROS_DRIVER_EINVAL;
    info->width = state->width;
    info->height = state->height;
    info->pitch = state->pitch;
    /* Present accepts tightly packed little-endian XRGB8888 source pixels. */
    info->format = state->format == PROSENJIT_BOOT_FRAMEBUFFER_RGBX8888
        ? PROS_DISPLAY_FORMAT_RGBX8888 : PROS_DISPLAY_FORMAT_BGRX8888;
    info->framebuffer = state->physical;
    info->framebuffer_size = state->size;
    return PROS_DRIVER_OK;
}

static int framebuffer_present(void *context, const void *pixels,
                               uint64_t size)
{
    struct pros_framebuffer_state *state =
        (struct pros_framebuffer_state *)context;
    if (!state || !state->mapped || !pixels)
        return PROS_DRIVER_EINVAL;
    return pros_framebuffer_blit_xrgb8888(
        (volatile void *)state->mapped, state->size,
        state->width, state->height, state->pitch, state->format,
        pixels, size) == 0 ? PROS_DRIVER_OK : PROS_DRIVER_EINVAL;
}

static int framebuffer_probe(struct pros_driver_device *device)
{
    struct pros_framebuffer_state *state;
    uint64_t mapped = 0u;
    if (!device || !device->bus_data)
        return PROS_DRIVER_EINVAL;
    state = (struct pros_framebuffer_state *)device->bus_data;
    if (!state->physical || !state->size || !state->width || !state->height ||
        state->width > PROS_FRAMEBUFFER_MAX_WIDTH ||
        state->height > PROS_FRAMEBUFFER_MAX_HEIGHT ||
        state->pitch < (uint64_t)state->width * 4u ||
        (uint64_t)state->pitch * state->height > state->size ||
        (state->format != PROSENJIT_BOOT_FRAMEBUFFER_RGBX8888 &&
         state->format != PROSENJIT_BOOT_FRAMEBUFFER_BGRX8888))
        return PROS_DRIVER_EINVAL;
    if (paging_map_mmio_region(state->physical, state->size, &mapped) != 0)
        return PROS_DRIVER_EIO;
    state->mapped = (volatile uint8_t *)(uintptr_t)mapped;

    framebuffer_backend.magic = PROS_DISPLAY_BACKEND_MAGIC;
    framebuffer_backend.abi_version = PROS_DISPLAY_ABI_VERSION;
    framebuffer_backend.get_info = framebuffer_get_info;
    framebuffer_backend.present = framebuffer_present;
    framebuffer_backend.ctx = state;
    device->driver_data = &framebuffer_backend;
    return PROS_DRIVER_OK;
}

static int framebuffer_remove(struct pros_driver_device *device)
{
    struct pros_framebuffer_state *state;
    if (!device || !device->bus_data)
        return PROS_DRIVER_EINVAL;
    state = (struct pros_framebuffer_state *)device->bus_data;
    if (state->mapped) {
        paging_unmap_mmio_region((uint64_t)(uintptr_t)state->mapped,
                                 state->size);
        state->mapped = 0;
    }
    device->driver_data = 0;
    return PROS_DRIVER_OK;
}

static const struct pros_driver_id framebuffer_ids[] = {
    { PROS_DRIVER_BUS_VIRTUAL, PROS_FRAMEBUFFER_VENDOR,
      PROS_FRAMEBUFFER_DEVICE, 0u, 0u, 0u }
};

static const struct pros_driver_ops framebuffer_ops = {
    framebuffer_probe, framebuffer_remove, 0, 0, 0
};

static const struct pros_driver framebuffer_driver = {
    "boot-framebuffer", "1.0.0", PROS_DRIVER_ABI_VERSION,
    PROS_DRIVER_FLAG_NATIVE, PROS_DRIVER_ORIGIN_NATIVE,
    framebuffer_ids, 1u, &framebuffer_ops, 0u, {0}
};

static struct pros_driver_device framebuffer_device = {
    0u, PROS_DRIVER_BUS_VIRTUAL, PROS_DEVICE_CLASS_DISPLAY,
    PROS_DEVICE_DISCOVERED,
    { PROS_DRIVER_BUS_VIRTUAL, PROS_FRAMEBUFFER_VENDOR,
      PROS_FRAMEBUFFER_DEVICE, 0u, 0u, 0u },
    "boot-framebuffer", 0, 0, &framebuffer_state
};

int pros_framebuffer_driver_init(const struct pros_boot_v1_header *handoff)
{
    int rc;
    uint64_t required_size;
    if (!handoff ||
        handoff->framebuffer_format == PROSENJIT_BOOT_FRAMEBUFFER_NONE)
        return PROS_DRIVER_ENODEV;

    if (!handoff->framebuffer_phys || !handoff->framebuffer_size ||
        !handoff->framebuffer_width || !handoff->framebuffer_height ||
        handoff->framebuffer_width > PROS_FRAMEBUFFER_MAX_WIDTH ||
        handoff->framebuffer_height > PROS_FRAMEBUFFER_MAX_HEIGHT ||
        handoff->framebuffer_pitch <
            (uint64_t)handoff->framebuffer_width * 4u ||
        (handoff->framebuffer_format != PROSENJIT_BOOT_FRAMEBUFFER_RGBX8888 &&
         handoff->framebuffer_format != PROSENJIT_BOOT_FRAMEBUFFER_BGRX8888))
        return PROS_DRIVER_EINVAL;

    required_size = (uint64_t)handoff->framebuffer_pitch *
                    handoff->framebuffer_height;
    if (required_size > handoff->framebuffer_size)
        return PROS_DRIVER_EINVAL;

    framebuffer_state.physical = handoff->framebuffer_phys;
    framebuffer_state.size = handoff->framebuffer_size;
    framebuffer_state.width = handoff->framebuffer_width;
    framebuffer_state.height = handoff->framebuffer_height;
    framebuffer_state.pitch = handoff->framebuffer_pitch;
    framebuffer_state.format = handoff->framebuffer_format;
    framebuffer_state.mapped = 0;

    rc = pros_driver_register(&framebuffer_driver);
    if (rc != PROS_DRIVER_OK)
        return rc;
    rc = pros_device_register(&framebuffer_device);
    if (rc != PROS_DRIVER_OK) {
        (void)pros_driver_unregister(&framebuffer_driver);
        return rc;
    }
    rc = pros_driver_bind(framebuffer_device.id);
    if (rc != PROS_DRIVER_OK) {
        (void)pros_device_unregister(framebuffer_device.id);
        (void)pros_driver_unregister(&framebuffer_driver);
        return rc;
    }
    rc = pros_display_bind(framebuffer_device.id);
    if (rc != PROS_DRIVER_OK) {
        (void)pros_driver_unbind(framebuffer_device.id);
        (void)pros_device_unregister(framebuffer_device.id);
        (void)pros_driver_unregister(&framebuffer_driver);
        return rc;
    }
    return PROS_DRIVER_OK;
}
