#include "framebuffer.h"
#include "display.h"
#include "driver.h"
#include "paging.h"

#include <stdio.h>
#include <stdint.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); return 1; \
} } while (0)

static uint8_t fake_framebuffer[4096];
static const struct pros_driver *registered_driver;
static struct pros_driver_device *registered_device;
static uint32_t next_device_id = 1u;
static uint32_t registered_device_references;
static uint32_t map_calls;
static uint32_t unmap_calls;

int paging_map_mmio_region(uint64_t physical, uint64_t length,
                           uint64_t *virtual_address)
{
    if (!virtual_address || physical != 0xE0000000u ||
        length > sizeof(fake_framebuffer))
        return -1;
    ++map_calls;
    *virtual_address = (uint64_t)(uintptr_t)fake_framebuffer;
    return 0;
}

void paging_unmap_mmio_region(uint64_t virtual_address, uint64_t length)
{
    if (virtual_address == (uint64_t)(uintptr_t)fake_framebuffer &&
        length <= sizeof(fake_framebuffer))
        ++unmap_calls;
}

int pros_driver_register(const struct pros_driver *driver)
{
    if (!driver || registered_driver)
        return PROS_DRIVER_EBUSY;
    registered_driver = driver;
    return PROS_DRIVER_OK;
}

int pros_driver_unregister(const struct pros_driver *driver)
{
    if (!driver || driver != registered_driver || registered_device)
        return PROS_DRIVER_EBUSY;
    registered_driver = 0;
    return PROS_DRIVER_OK;
}

int pros_device_register(struct pros_driver_device *device)
{
    if (!device || registered_device)
        return PROS_DRIVER_EBUSY;
    device->id = next_device_id++;
    device->state = PROS_DEVICE_DISCOVERED;
    device->driver = 0;
    device->driver_data = 0;
    registered_device_references = 0u;
    registered_device = device;
    return PROS_DRIVER_OK;
}

int pros_device_unregister(uint32_t id)
{
    if (!registered_device || registered_device->id != id ||
        registered_device->state == PROS_DEVICE_BOUND ||
        registered_device_references != 0u)
        return PROS_DRIVER_EBUSY;
    registered_device->state = PROS_DEVICE_REMOVED;
    registered_device = 0;
    return PROS_DRIVER_OK;
}

int pros_driver_bind(uint32_t id)
{
    int rc;
    if (!registered_driver || !registered_device ||
        registered_device->id != id || !registered_driver->ops ||
        !registered_driver->ops->probe)
        return PROS_DRIVER_ENODEV;
    registered_device->state = PROS_DEVICE_BINDING;
    rc = registered_driver->ops->probe(registered_device);
    if (rc == PROS_DRIVER_OK) {
        registered_device->driver = registered_driver;
        registered_device->state = PROS_DEVICE_BOUND;
    } else {
        registered_device->state = PROS_DEVICE_FAILED;
    }
    return rc;
}

int pros_driver_unbind(uint32_t id)
{
    int rc = PROS_DRIVER_OK;
    if (!registered_device || registered_device->id != id)
        return PROS_DRIVER_ENODEV;
    if (registered_device_references != 0u)
        return PROS_DRIVER_EBUSY;
    if (registered_device->state == PROS_DEVICE_BOUND &&
        registered_driver && registered_driver->ops &&
        registered_driver->ops->remove)
        rc = registered_driver->ops->remove(registered_device);
    registered_device->driver = 0;
    registered_device->driver_data = 0;
    registered_device->state = PROS_DEVICE_DISCOVERED;
    return rc;
}

const struct pros_driver_device *pros_device_get_ref(uint32_t id)
{
    if (!registered_device || registered_device->id != id ||
        registered_device_references == UINT32_MAX)
        return 0;
    ++registered_device_references;
    return registered_device;
}

int pros_device_put(uint32_t id, const struct pros_driver_device *device)
{
    if (!registered_device || registered_device->id != id)
        return PROS_DRIVER_ENODEV;
    if (device != registered_device || registered_device_references == 0u)
        return PROS_DRIVER_EINVAL;
    --registered_device_references;
    return PROS_DRIVER_OK;
}

const struct pros_driver_device *pros_device_get(uint32_t id)
{
    return registered_device && registered_device->id == id
        ? registered_device : 0;
}

static void reset_framebuffer(void)
{
    for (uint32_t i = 0u; i < sizeof(fake_framebuffer); ++i)
        fake_framebuffer[i] = 0u;
}

int main(void)
{
    struct pros_boot_v1_header boot = {0};
    struct pros_display_info info;
    const uint8_t source[16] = {
        0x11u, 0x22u, 0x33u, 0xFFu, 0x44u, 0x55u, 0x66u, 0xFFu,
        0x77u, 0x88u, 0x99u, 0xFFu, 0xAAu, 0xBBu, 0xCCu, 0xFFu
    };

    CHECK(pros_display_init() == PROS_DRIVER_OK);
    CHECK(pros_framebuffer_driver_init(0) == PROS_DRIVER_ENODEV);
    boot.framebuffer_phys = 0xE0000000u;
    boot.framebuffer_size = 24u;
    boot.framebuffer_width = 2u;
    boot.framebuffer_height = 2u;
    boot.framebuffer_pitch = 12u;
    boot.framebuffer_format = PROSENJIT_BOOT_FRAMEBUFFER_BGRX8888;
    CHECK(pros_framebuffer_driver_init(&boot) == PROS_DRIVER_OK);
    CHECK(map_calls == 1u);
    CHECK(pros_display_get_info(1u, &info) == PROS_DRIVER_OK);
    CHECK(info.width == 2u && info.height == 2u && info.pitch == 12u);
    CHECK(info.format == PROS_DISPLAY_FORMAT_BGRX8888);
    CHECK(pros_display_present(1u, source, sizeof(source)) == PROS_DRIVER_OK);
    CHECK(fake_framebuffer[0] == 0x11u && fake_framebuffer[1] == 0x22u &&
          fake_framebuffer[2] == 0x33u && fake_framebuffer[3] == 0xFFu);
    CHECK(fake_framebuffer[12] == 0x77u && fake_framebuffer[13] == 0x88u &&
          fake_framebuffer[14] == 0x99u && fake_framebuffer[15] == 0xFFu);
    CHECK(pros_display_present(1u, source, 4u) == PROS_DRIVER_EINVAL);
    CHECK(pros_driver_unbind(1u) == PROS_DRIVER_OK);
    CHECK(unmap_calls == 1u);
    CHECK(pros_device_unregister(1u) == PROS_DRIVER_OK);
    CHECK(pros_driver_unregister(registered_driver) == PROS_DRIVER_OK);

    reset_framebuffer();
    boot.framebuffer_format = PROSENJIT_BOOT_FRAMEBUFFER_RGBX8888;
    CHECK(pros_framebuffer_driver_init(&boot) == PROS_DRIVER_OK);
    CHECK(pros_display_get_info(2u, &info) == PROS_DRIVER_OK);
    CHECK(info.format == PROS_DISPLAY_FORMAT_RGBX8888);
    CHECK(pros_display_present(2u, source, sizeof(source)) == PROS_DRIVER_OK);
    CHECK(fake_framebuffer[0] == 0x33u && fake_framebuffer[1] == 0x22u &&
          fake_framebuffer[2] == 0x11u && fake_framebuffer[3] == 0xFFu);
    CHECK(pros_driver_unbind(2u) == PROS_DRIVER_OK);
    CHECK(unmap_calls == 2u);
    CHECK(pros_device_unregister(2u) == PROS_DRIVER_OK);
    CHECK(pros_driver_unregister(registered_driver) == PROS_DRIVER_OK);

    boot.framebuffer_format = PROSENJIT_BOOT_FRAMEBUFFER_BGRX8888;
    boot.framebuffer_pitch = 7u;
    CHECK(pros_framebuffer_driver_init(&boot) == PROS_DRIVER_EINVAL);
    boot.framebuffer_pitch = 12u;
    boot.framebuffer_size = 23u;
    CHECK(pros_framebuffer_driver_init(&boot) == PROS_DRIVER_EINVAL);
    boot.framebuffer_size = 24u;
    boot.framebuffer_format = PROSENJIT_BOOT_FRAMEBUFFER_NONE;
    CHECK(pros_framebuffer_driver_init(&boot) == PROS_DRIVER_ENODEV);

    /* A failed MMIO map must roll back the virtual device and driver. */
    boot.framebuffer_format = PROSENJIT_BOOT_FRAMEBUFFER_BGRX8888;
    boot.framebuffer_phys = 0xE0001000u;
    CHECK(pros_framebuffer_driver_init(&boot) == PROS_DRIVER_EIO);
    CHECK(registered_driver == 0 && registered_device == 0);
    CHECK(map_calls == 2u && unmap_calls == 2u);

    puts("ProsenjitOS framebuffer driver integration tests passed");
    return 0;
}
