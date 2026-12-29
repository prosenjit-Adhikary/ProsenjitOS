#include "input.h"
#ifndef PROSENJIT_HOST_TEST
#include "pic.h"
#include "timer.h"
#include "driver.h"
#endif

_Static_assert(sizeof(struct pros_input_event) == 32u,
               "input event ABI size must remain stable");

static struct pros_input_event event_queue[PROS_INPUT_QUEUE_CAPACITY];
static volatile uint32_t event_head;
static volatile uint32_t event_tail;
static volatile uint64_t event_dropped;
static uint8_t ps2_extended_prefix;
static uint8_t ps2_pause_remaining;

void pros_input_init(void)
{
    __atomic_store_n(&event_head, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&event_tail, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&event_dropped, 0u, __ATOMIC_RELEASE);
    ps2_extended_prefix = 0u;
    ps2_pause_remaining = 0u;
}

int pros_input_submit_key(uint16_t keycode, uint8_t pressed,
                          uint64_t timestamp)
{
    uint32_t head;
    uint32_t tail;
    struct pros_input_event event;

    if (keycode == 0u || keycode > 0x1FFu || pressed > 1u)
        return PROS_INPUT_EINVAL;

    head = __atomic_load_n(&event_head, __ATOMIC_RELAXED);
    tail = __atomic_load_n(&event_tail, __ATOMIC_ACQUIRE);
    if ((uint32_t)(head - tail) >= PROS_INPUT_QUEUE_CAPACITY) {
        (void)__atomic_add_fetch(&event_dropped, 1u, __ATOMIC_RELAXED);
        return PROS_INPUT_ENOSPC;
    }

    event.version = PROSENJIT_INPUT_ABI_VERSION;
    event.type = PROS_INPUT_KEY;
    event.timestamp = timestamp;
    event.value0 = (int32_t)keycode;
    event.value1 = 0;
    event.flags = pressed ? PROS_INPUT_FLAG_PRESS : PROS_INPUT_FLAG_RELEASE;
    event_queue[head & (PROS_INPUT_QUEUE_CAPACITY - 1u)] = event;
    __atomic_store_n(&event_head, head + 1u, __ATOMIC_RELEASE);
    return PROS_INPUT_OK;
}

int pros_input_ps2_scancode(uint8_t scancode, uint64_t timestamp)
{
    uint8_t extended;
    uint8_t released;
    uint8_t code;
    uint16_t keycode;

    if (ps2_pause_remaining != 0u) {
        --ps2_pause_remaining;
        return PROS_INPUT_OK;
    }
    if (scancode == 0xE1u) {
        ps2_pause_remaining = 5u;
        ps2_extended_prefix = 0u;
        return PROS_INPUT_OK;
    }
    if (scancode == 0xE0u) {
        ps2_extended_prefix = 1u;
        return PROS_INPUT_OK;
    }

    extended = ps2_extended_prefix;
    ps2_extended_prefix = 0u;
    /* PrintScreen's fake shift bytes are not independent key events. */
    if (extended && (scancode == 0x2Au || scancode == 0xAAu))
        return PROS_INPUT_OK;

    released = (uint8_t)((scancode & 0x80u) != 0u);
    code = (uint8_t)(scancode & 0x7Fu);
    if (code == 0u)
        return PROS_INPUT_EINVAL;
    keycode = (uint16_t)code | (extended ? 0x100u : 0u);
    return pros_input_submit_key(keycode, (uint8_t)!released, timestamp);
}

int pros_input_read_events(struct pros_input_event *events,
                           uint32_t capacity, uint32_t *count_out)
{
    uint32_t tail;
    uint32_t head;
    uint32_t count = 0u;

    if (count_out)
        *count_out = 0u;
    if (!events || !count_out || capacity == 0u ||
        capacity > PROS_INPUT_QUEUE_CAPACITY)
        return PROS_INPUT_EINVAL;

    tail = __atomic_load_n(&event_tail, __ATOMIC_RELAXED);
    head = __atomic_load_n(&event_head, __ATOMIC_ACQUIRE);
    while (tail != head && count < capacity) {
        events[count++] =
            event_queue[tail & (PROS_INPUT_QUEUE_CAPACITY - 1u)];
        ++tail;
    }
    if (count != 0u)
        __atomic_store_n(&event_tail, tail, __ATOMIC_RELEASE);
    *count_out = count;
    return count == 0u ? PROS_INPUT_ENOENT : PROS_INPUT_OK;
}

uint64_t pros_input_dropped_count(void)
{
    return __atomic_load_n(&event_dropped, __ATOMIC_ACQUIRE);
}

int pros_input_selftest(void)
{
    struct pros_input_event events[PROS_INPUT_QUEUE_CAPACITY];
    uint32_t count = 0u;

    pros_input_init();
    if (pros_input_ps2_scancode(0x1Eu, 100u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0x9Eu, 101u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0xE0u, 102u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0x48u, 102u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0xE0u, 103u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0xC8u, 103u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0xE1u, 104u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0x1Du, 104u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0x45u, 104u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0xE1u, 104u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0x9Du, 104u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0xC5u, 104u) != PROS_INPUT_OK ||
        /* PrintScreen make/break fake-shift bytes must not leak as keys. */
        pros_input_ps2_scancode(0xE0u, 105u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0x2Au, 105u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0xE0u, 105u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0x37u, 105u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0xE0u, 106u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0xB7u, 106u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0xE0u, 106u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0xAAu, 106u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0x30u, 107u) != PROS_INPUT_OK ||
        pros_input_read_events(events, PROS_INPUT_QUEUE_CAPACITY,
                               &count) != PROS_INPUT_OK ||
        count != 7u)
        return PROS_INPUT_EIO;

    if (events[0].type != PROS_INPUT_KEY || events[0].value0 != 0x1E ||
        events[0].flags != PROS_INPUT_FLAG_PRESS ||
        events[0].timestamp != 100u ||
        events[1].value0 != 0x1E ||
        events[1].flags != PROS_INPUT_FLAG_RELEASE ||
        events[2].value0 != 0x148 ||
        events[2].flags != PROS_INPUT_FLAG_PRESS ||
        events[3].value0 != 0x148 ||
        events[3].flags != PROS_INPUT_FLAG_RELEASE ||
        events[4].value0 != 0x137 ||
        events[4].flags != PROS_INPUT_FLAG_PRESS ||
        events[5].value0 != 0x137 ||
        events[5].flags != PROS_INPUT_FLAG_RELEASE ||
        events[6].value0 != 0x30 ||
        events[6].flags != PROS_INPUT_FLAG_PRESS)
        return PROS_INPUT_EIO;

    pros_input_init();
    for (uint32_t i = 0u; i < PROS_INPUT_QUEUE_CAPACITY; ++i)
        if (pros_input_submit_key((uint16_t)(i + 1u), 1u, i) !=
            PROS_INPUT_OK)
            return PROS_INPUT_EIO;
    if (pros_input_submit_key(0x40u, 1u, 99u) != PROS_INPUT_ENOSPC ||
        pros_input_dropped_count() != 1u ||
        pros_input_read_events(events, PROS_INPUT_QUEUE_CAPACITY,
                               &count) != PROS_INPUT_OK ||
        count != PROS_INPUT_QUEUE_CAPACITY ||
        pros_input_read_events(events, PROS_INPUT_QUEUE_CAPACITY,
                               &count) != PROS_INPUT_ENOENT ||
        count != 0u ||
        pros_input_submit_key(0u, 1u, 0u) != PROS_INPUT_EINVAL ||
        pros_input_submit_key(1u, 2u, 0u) != PROS_INPUT_EINVAL)
        return PROS_INPUT_EIO;

    pros_input_init();
    return PROS_INPUT_OK;
}

#ifndef PROSENJIT_HOST_TEST
static inline void ps2_out8(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint8_t ps2_in8(uint16_t port)
{
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static int ps2_wait_input_empty(void)
{
    for (uint32_t i = 0u; i < 100000u; ++i)
        if ((ps2_in8(0x64u) & 0x02u) == 0u)
            return PROS_INPUT_OK;
    return PROS_INPUT_EIO;
}

static int ps2_wait_output_full(void)
{
    for (uint32_t i = 0u; i < 100000u; ++i)
        if ((ps2_in8(0x64u) & 0x01u) != 0u)
            return PROS_INPUT_OK;
    return PROS_INPUT_EIO;
}

static int ps2_command(uint8_t command)
{
    if (ps2_wait_input_empty() != PROS_INPUT_OK)
        return PROS_INPUT_EIO;
    ps2_out8(0x64u, command);
    return PROS_INPUT_OK;
}

static int ps2_data_write(uint8_t value)
{
    if (ps2_wait_input_empty() != PROS_INPUT_OK)
        return PROS_INPUT_EIO;
    ps2_out8(0x60u, value);
    return PROS_INPUT_OK;
}

static int ps2_data_read(uint8_t *value)
{
    if (!value || ps2_wait_output_full() != PROS_INPUT_OK)
        return PROS_INPUT_EIO;
    *value = ps2_in8(0x60u);
    return PROS_INPUT_OK;
}

static uint8_t ps2_keyboard_active;
static uint8_t ps2_controller_config_saved;
static uint8_t ps2_saved_controller_config;
static uint8_t ps2_first_port_enabled;
static uint8_t ps2_keyboard_scanning_enabled;

static int ps2_keyboard_restore_controller(void)
{
    int result = PROS_INPUT_OK;
    uint8_t response;

    /* Stop key generation before masking the port and restoring its config. */
    if (ps2_keyboard_scanning_enabled) {
        if (ps2_data_write(0xF5u) != PROS_INPUT_OK ||
            ps2_data_read(&response) != PROS_INPUT_OK || response != 0xFAu) {
            result = PROS_INPUT_EIO;
        } else {
            ps2_keyboard_scanning_enabled = 0u;
        }
    }

    if (ps2_first_port_enabled) {
        if (ps2_command(0xADu) != PROS_INPUT_OK) {
            result = PROS_INPUT_EIO;
        } else {
            ps2_first_port_enabled = 0u;
            for (uint32_t i = 0u; i < 32u &&
                 (ps2_in8(0x64u) & 0x01u) != 0u; ++i)
                (void)ps2_in8(0x60u);
        }
    }

    if (ps2_controller_config_saved) {
        if (ps2_command(0x60u) != PROS_INPUT_OK ||
            ps2_data_write(ps2_saved_controller_config) != PROS_INPUT_OK) {
            result = PROS_INPUT_EIO;
        } else {
            ps2_controller_config_saved = 0u;
        }
    }

    return result;
}

int pros_ps2_keyboard_init(void)
{
    uint8_t config;
    uint8_t response;

    if (ps2_keyboard_active)
        return PROS_INPUT_OK;
    if (ps2_controller_config_saved || ps2_first_port_enabled ||
        ps2_keyboard_scanning_enabled)
        return PROS_INPUT_EIO;

    /* Keep IRQ1 masked until the device and controller are fully configured. */
    if (pic_disable_irq(1u) != 0)
        return PROS_INPUT_EIO;

    /* Drain stale keystrokes before asking the controller for its config. */
    for (uint32_t i = 0u; i < 32u &&
         (ps2_in8(0x64u) & 0x01u) != 0u; ++i)
        (void)ps2_in8(0x60u);

    if (ps2_command(0x20u) != PROS_INPUT_OK ||
        ps2_data_read(&config) != PROS_INPUT_OK)
        return PROS_INPUT_ENOTSUP;

    ps2_saved_controller_config = config;
    ps2_controller_config_saved = 1u;

    if (ps2_command(0xADu) != PROS_INPUT_OK) {
        (void)ps2_keyboard_restore_controller();
        return PROS_INPUT_EIO;
    }
    for (uint32_t i = 0u; i < 32u &&
         (ps2_in8(0x64u) & 0x01u) != 0u; ++i)
        (void)ps2_in8(0x60u);

    config = (uint8_t)((config | 0x41u) & (uint8_t)~0x10u);
    if (ps2_command(0x60u) != PROS_INPUT_OK ||
        ps2_data_write(config) != PROS_INPUT_OK ||
        ps2_command(0xAEu) != PROS_INPUT_OK) {
        (void)ps2_keyboard_restore_controller();
        return PROS_INPUT_EIO;
    }
    ps2_first_port_enabled = 1u;

    /* Enable scanning and require the keyboard's explicit ACK response. */
    if (ps2_data_write(0xF4u) != PROS_INPUT_OK) {
        (void)ps2_keyboard_restore_controller();
        return PROS_INPUT_EIO;
    }
    ps2_keyboard_scanning_enabled = 1u;
    if (ps2_data_read(&response) != PROS_INPUT_OK || response != 0xFAu) {
        (void)ps2_keyboard_restore_controller();
        return PROS_INPUT_EIO;
    }

    ps2_keyboard_active = 1u;
    if (pic_enable_irq(1u) != 0) {
        ps2_keyboard_active = 0u;
        (void)ps2_keyboard_restore_controller();
        return PROS_INPUT_EIO;
    }
    return PROS_INPUT_OK;
}

int pros_ps2_keyboard_shutdown(void)
{
    int rc;
    ps2_keyboard_active = 0u;
    if (pic_disable_irq(1u) != 0)
        return PROS_INPUT_EIO;
    rc = ps2_keyboard_restore_controller();
    return rc;
}

static struct pros_driver_device ps2_keyboard_device = {
    .id = 0u,
    .bus = PROS_DRIVER_BUS_PLATFORM,
    .class_id = PROS_DEVICE_CLASS_INPUT,
    .state = PROS_DEVICE_DISCOVERED,
    .hwid = {
        PROS_DRIVER_BUS_PLATFORM, 0x8042u, 0x0001u, 0x09u, 0x00u, 0x00u
    },
    .name = "i8042-ps2-keyboard",
    .driver = 0,
    .driver_data = 0,
    .bus_data = 0
};

static int ps2_keyboard_probe(struct pros_driver_device *device)
{
    if (!device || device != &ps2_keyboard_device ||
        device->class_id != PROS_DEVICE_CLASS_INPUT)
        return PROS_DRIVER_EINVAL;
    if (pros_ps2_keyboard_init() != PROS_INPUT_OK)
        return PROS_DRIVER_ENOTSUP;
    device->driver_data = &ps2_keyboard_active;
    return PROS_DRIVER_OK;
}

static int ps2_keyboard_remove(struct pros_driver_device *device)
{
    if (!device || device != &ps2_keyboard_device)
        return PROS_DRIVER_EINVAL;
    if (pros_ps2_keyboard_shutdown() != PROS_INPUT_OK)
        return PROS_DRIVER_EIO;
    device->driver_data = 0;
    return PROS_DRIVER_OK;
}

static const struct pros_driver_id ps2_keyboard_ids[] = {
    { PROS_DRIVER_BUS_PLATFORM, 0x8042u, 0x0001u, 0x09u, 0x00u, 0x00u }
};
static const struct pros_driver_ops ps2_keyboard_ops = {
    .probe = ps2_keyboard_probe,
    .remove = ps2_keyboard_remove,
    .suspend = 0,
    .resume = 0
};
static const struct pros_driver ps2_keyboard_driver = {
    .name = "prosenjit-i8042-ps2-keyboard",
    .version = "1.0.0",
    .abi_version = PROS_DRIVER_ABI_VERSION,
    .flags = PROS_DRIVER_FLAG_NATIVE,
    .origin = PROS_DRIVER_ORIGIN_NATIVE,
    .ids = ps2_keyboard_ids,
    .id_count = 1u,
    .ops = &ps2_keyboard_ops,
    .dependency_count = 0u
};
static uint8_t ps2_keyboard_registered;

int pros_ps2_keyboard_driver_register(void)
{
    int rc;
    if (ps2_keyboard_registered)
        return PROS_DRIVER_EBUSY;

    rc = pros_driver_register(&ps2_keyboard_driver);
    if (rc != PROS_DRIVER_OK)
        return rc;

    rc = pros_device_register(&ps2_keyboard_device);
    if (rc != PROS_DRIVER_OK) {
        (void)pros_driver_unregister(&ps2_keyboard_driver);
        return rc;
    }

    rc = pros_driver_bind(ps2_keyboard_device.id);
    if (rc != PROS_DRIVER_OK) {
        (void)pros_device_unregister(ps2_keyboard_device.id);
        (void)pros_driver_unregister(&ps2_keyboard_driver);
        ps2_keyboard_device.id = 0u;
        return rc;
    }

    ps2_keyboard_registered = 1u;
    return PROS_DRIVER_OK;
}

int pros_ps2_keyboard_driver_unregister(void)
{
    int rc;
    if (!ps2_keyboard_registered)
        return PROS_DRIVER_ENOTSUP;
    rc = pros_driver_unbind(ps2_keyboard_device.id);
    if (rc != PROS_DRIVER_OK)
        return rc;
    rc = pros_device_unregister(ps2_keyboard_device.id);
    if (rc != PROS_DRIVER_OK)
        return rc;
    rc = pros_driver_unregister(&ps2_keyboard_driver);
    if (rc == PROS_DRIVER_OK) {
        ps2_keyboard_device.id = 0u;
        ps2_keyboard_registered = 0u;
    }
    return rc;
}

void pros_ps2_keyboard_irq(void)
{
    uint8_t status = ps2_in8(0x64u);
    if (ps2_keyboard_active && (status & 0x01u) != 0u) {
        uint8_t value = ps2_in8(0x60u);
        if ((status & 0x20u) == 0u)
            (void)pros_input_ps2_scancode(value, timer_uptime_ms());
    }
    pic_eoi_master();
}
#else
int pros_ps2_keyboard_init(void)
{
    return PROS_INPUT_ENOTSUP;
}

int pros_ps2_keyboard_shutdown(void)
{
    return PROS_INPUT_ENOTSUP;
}

int pros_ps2_keyboard_driver_register(void)
{
    return PROS_INPUT_ENOTSUP;
}

int pros_ps2_keyboard_driver_unregister(void)
{
    return PROS_INPUT_ENOTSUP;
}

void pros_ps2_keyboard_irq(void)
{
}
#endif
