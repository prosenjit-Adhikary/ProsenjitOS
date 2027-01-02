#include "input.h"
#include "driver.h"
#include "ticket_lock.h"
#ifndef PROSENJIT_HOST_TEST
#include "pic.h"
#include "timer.h"
#endif

_Static_assert(sizeof(struct pros_input_event) == 32u,
               "input event ABI size must remain stable");

static struct pros_input_event event_queue[PROS_INPUT_QUEUE_CAPACITY];
static volatile uint32_t event_head;
static volatile uint32_t event_tail;
static volatile uint64_t event_dropped;
static struct pros_ticket_lock input_queue_lock = PROS_TICKET_LOCK_INITIALIZER;
static uint8_t input_consumer_reserved;
static uint8_t ps2_extended_prefix;
static uint8_t ps2_pause_remaining;

void pros_input_init(void)
{
    uint64_t irq_flags = pros_ticket_lock_acquire(&input_queue_lock);
    event_head = 0u;
    event_tail = 0u;
    event_dropped = 0u;
    input_consumer_reserved = 0u;
    pros_ticket_lock_release(&input_queue_lock, irq_flags);
    ps2_extended_prefix = 0u;
    ps2_pause_remaining = 0u;
}

static int pros_input_event_valid(const struct pros_input_event *event)
{
    if (!event || event->version != PROSENJIT_INPUT_ABI_VERSION)
        return 0;
    if (event->type == PROS_INPUT_KEY)
        return event->value0 > 0 && event->value0 <= 0x1FF &&
               (event->flags == PROS_INPUT_FLAG_PRESS ||
                event->flags == PROS_INPUT_FLAG_RELEASE);
    if (event->type == PROS_INPUT_POINTER)
        return (event->flags & PROS_INPUT_FLAG_RELATIVE) != 0u &&
               (event->flags & ~(PROS_INPUT_FLAG_RELATIVE |
                   PROS_INPUT_FLAG_BUTTON1 | PROS_INPUT_FLAG_BUTTON2 |
                   PROS_INPUT_FLAG_BUTTON3)) == 0u;
    return 0;
}

int pros_input_submit_batch(const struct pros_input_event *events,
                            uint32_t count)
{
    uint64_t irq_flags;
    uint32_t used;

    if (!events || count == 0u || count > PROS_INPUT_QUEUE_CAPACITY)
        return PROS_INPUT_EINVAL;
    for (uint32_t i = 0u; i < count; ++i)
        if (!pros_input_event_valid(&events[i]))
            return PROS_INPUT_EINVAL;

    irq_flags = pros_ticket_lock_acquire(&input_queue_lock);
    used = (uint32_t)(event_head - event_tail);
    if (used > PROS_INPUT_QUEUE_CAPACITY ||
        count > PROS_INPUT_QUEUE_CAPACITY - used) {
        event_dropped += count;
        pros_ticket_lock_release(&input_queue_lock, irq_flags);
        return PROS_INPUT_ENOSPC;
    }
    for (uint32_t i = 0u; i < count; ++i)
        event_queue[(event_head + i) & (PROS_INPUT_QUEUE_CAPACITY - 1u)] =
            events[i];
    event_head += count;
    pros_ticket_lock_release(&input_queue_lock, irq_flags);
    return PROS_INPUT_OK;
}

int pros_input_submit_key(uint16_t keycode, uint8_t pressed,
                          uint64_t timestamp)
{
    struct pros_input_event event;
    if (keycode == 0u || keycode > 0x1FFu || pressed > 1u)
        return PROS_INPUT_EINVAL;
    event.version = PROSENJIT_INPUT_ABI_VERSION;
    event.type = PROS_INPUT_KEY;
    event.timestamp = timestamp;
    event.value0 = (int32_t)keycode;
    event.value1 = 0;
    event.flags = pressed ? PROS_INPUT_FLAG_PRESS : PROS_INPUT_FLAG_RELEASE;
    return pros_input_submit_batch(&event, 1u);
}

int pros_input_submit_pointer(int16_t delta_x, int16_t delta_y,
                              uint8_t buttons, uint64_t timestamp)
{
    struct pros_input_event event;
    if ((buttons & (uint8_t)~0x07u) != 0u)
        return PROS_INPUT_EINVAL;
    event.version = PROSENJIT_INPUT_ABI_VERSION;
    event.type = PROS_INPUT_POINTER;
    event.timestamp = timestamp;
    event.value0 = delta_x;
    event.value1 = delta_y;
    event.flags = PROS_INPUT_FLAG_RELATIVE |
        ((buttons & 0x01u) ? PROS_INPUT_FLAG_BUTTON1 : 0u) |
        ((buttons & 0x02u) ? PROS_INPUT_FLAG_BUTTON2 : 0u) |
        ((buttons & 0x04u) ? PROS_INPUT_FLAG_BUTTON3 : 0u);
    return pros_input_submit_batch(&event, 1u);
}

int pros_input_ps2_scancode(uint8_t scancode, uint64_t timestamp)
{
    uint8_t extended;
    uint8_t released;
    uint8_t code;
    uint16_t keycode;

    /* 0x00 and 0xFF report key-detection errors or buffer overrun. */
    if (scancode == 0x00u || scancode == 0xFFu) {
        ps2_extended_prefix = 0u;
        ps2_pause_remaining = 0u;
        return PROS_INPUT_OK;
    }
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
    keycode = (uint16_t)code | (extended ? 0x100u : 0u);
    return pros_input_submit_key(keycode, (uint8_t)!released, timestamp);
}

int pros_input_ps2_controller_byte(uint8_t status, uint8_t value,
                                   uint64_t timestamp)
{
    if ((status & 0x20u) != 0u)
        return PROS_INPUT_OK;
    /* Timeout (bit 6) or parity (bit 7) error: the byte and any pending
     * prefix cannot be trusted. */
    if ((status & 0xC0u) != 0u) {
        ps2_extended_prefix = 0u;
        ps2_pause_remaining = 0u;
        return PROS_INPUT_EIO;
    }
    return pros_input_ps2_scancode(value, timestamp);
}

int pros_input_reserve_events(struct pros_input_event *events,
                              uint32_t capacity,
                              struct pros_input_batch *batch)
{
    uint64_t irq_flags;
    uint32_t available, count;

    if (!events || !batch || capacity == 0u ||
        capacity > PROS_INPUT_QUEUE_CAPACITY)
        return PROS_INPUT_EINVAL;
    irq_flags = pros_ticket_lock_acquire(&input_queue_lock);
    if (input_consumer_reserved) {
        pros_ticket_lock_release(&input_queue_lock, irq_flags);
        return PROS_INPUT_EBUSY;
    }
    batch->tail = 0u;
    batch->count = 0u;
    batch->active = 0u;
    available = (uint32_t)(event_head - event_tail);
    if (available > PROS_INPUT_QUEUE_CAPACITY) {
        pros_ticket_lock_release(&input_queue_lock, irq_flags);
        return PROS_INPUT_EIO;
    }
    count = available < capacity ? available : capacity;
    if (count == 0u) {
        pros_ticket_lock_release(&input_queue_lock, irq_flags);
        return PROS_INPUT_ENOENT;
    }
    for (uint32_t i = 0u; i < count; ++i)
        events[i] = event_queue[(event_tail + i) &
                                (PROS_INPUT_QUEUE_CAPACITY - 1u)];
    input_consumer_reserved = 1u;
    batch->tail = event_tail;
    batch->count = count;
    batch->active = 1u;
    pros_ticket_lock_release(&input_queue_lock, irq_flags);
    return PROS_INPUT_OK;
}

int pros_input_commit_events(struct pros_input_batch *batch)
{
    uint64_t irq_flags;
    int rc = PROS_INPUT_EIO;

    if (!batch || !batch->active || batch->count == 0u)
        return PROS_INPUT_EINVAL;
    irq_flags = pros_ticket_lock_acquire(&input_queue_lock);
    if (input_consumer_reserved && event_tail == batch->tail &&
        batch->count <= (uint32_t)(event_head - event_tail)) {
        event_tail += batch->count;
        input_consumer_reserved = 0u;
        rc = PROS_INPUT_OK;
    }
    pros_ticket_lock_release(&input_queue_lock, irq_flags);
    batch->active = 0u;
    return rc;
}

void pros_input_cancel_events(struct pros_input_batch *batch)
{
    uint64_t irq_flags;
    if (!batch || !batch->active)
        return;
    irq_flags = pros_ticket_lock_acquire(&input_queue_lock);
    if (input_consumer_reserved && event_tail == batch->tail)
        input_consumer_reserved = 0u;
    pros_ticket_lock_release(&input_queue_lock, irq_flags);
    batch->active = 0u;
}

int pros_input_read_events(struct pros_input_event *events,
                           uint32_t capacity, uint32_t *count_out)
{
    struct pros_input_batch batch;
    int rc;
    if (count_out)
        *count_out = 0u;
    if (!events || !count_out)
        return PROS_INPUT_EINVAL;
    rc = pros_input_reserve_events(events, capacity, &batch);
    if (rc != PROS_INPUT_OK)
        return rc;
    *count_out = batch.count;
    rc = pros_input_commit_events(&batch);
    if (rc != PROS_INPUT_OK)
        *count_out = 0u;
    return rc;
}

uint64_t pros_input_dropped_count(void)
{
    uint64_t irq_flags = pros_ticket_lock_acquire(&input_queue_lock);
    uint64_t dropped = event_dropped;
    pros_ticket_lock_release(&input_queue_lock, irq_flags);
    return dropped;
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
    {
        struct pros_input_event reserved[2];
        struct pros_input_batch batch = {0};
        struct pros_input_batch second_batch = {0};
        uint32_t reserved_count = 0u;
        if (pros_input_submit_key(0x1Eu, 1u, 200u) != PROS_INPUT_OK ||
            pros_input_reserve_events(reserved, 2u, &batch) != PROS_INPUT_OK ||
            batch.count != 1u ||
            pros_input_reserve_events(reserved, 2u, &second_batch) != PROS_INPUT_EBUSY) {
            pros_input_cancel_events(&batch);
            return PROS_INPUT_EIO;
        }
        pros_input_cancel_events(&batch);
        if (pros_input_read_events(reserved, 2u, &reserved_count) !=
                PROS_INPUT_OK || reserved_count != 1u ||
            reserved[0].value0 != 0x1Eu ||
            reserved[0].flags != PROS_INPUT_FLAG_PRESS)
            return PROS_INPUT_EIO;
    }
    if (pros_input_submit_pointer(-3, 7, 5u, 201u) != PROS_INPUT_OK)
        return PROS_INPUT_EIO;
    {
        struct pros_input_event pointer_event;
        uint32_t pointer_count = 0u;
        if (pros_input_read_events(&pointer_event, 1u, &pointer_count) !=
                PROS_INPUT_OK || pointer_count != 1u ||
            pointer_event.type != PROS_INPUT_POINTER ||
            pointer_event.value0 != -3 || pointer_event.value1 != 7 ||
            pointer_event.flags != (PROS_INPUT_FLAG_RELATIVE |
                PROS_INPUT_FLAG_BUTTON1 | PROS_INPUT_FLAG_BUTTON3))
            return PROS_INPUT_EIO;
    }
    pros_input_init();
    return PROS_INPUT_OK;
}

#ifndef PROSENJIT_HOST_TEST
#define PROS_PS2_KEYBOARD_CONFIG_IRQ1 0x01u
#define PROS_PS2_KEYBOARD_CONFIG_FIRST_PORT_DISABLED 0x10u
#define PROS_PS2_KEYBOARD_VENDOR_ID 0x8042u
#define PROS_PS2_KEYBOARD_DEVICE_ID 0x0001u

static uint8_t ps2_saved_config;
static uint8_t ps2_saved_config_valid;
static uint8_t ps2_controller_config_valid;
static uint8_t ps2_port_may_be_enabled;
static uint8_t ps2_scanning_may_be_enabled;
static uint8_t ps2_keyboard_active;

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

static void ps2_drain_output(void)
{
    for (uint32_t i = 0u; i < 32u && (ps2_in8(0x64u) & 0x01u); ++i)
        (void)ps2_in8(0x60u);
}

/*
 * Fail-closed teardown: mask IRQ1 before touching the controller, stop
 * scanning best-effort, disable the first port, and leave its IRQ disabled.
 * The original controller configuration is saved so non-IRQ policy bits can
 * be restored; bit 4 is forced to keep port 1 disabled after driver removal.
 */
int pros_ps2_keyboard_shutdown(void)
{
    int rc = PROS_INPUT_OK;
    uint8_t response;
    uint8_t safe_config;

    if (pic_disable_irq(1u) != 0)
        rc = PROS_INPUT_EIO;

    if (ps2_scanning_may_be_enabled) {
        if (ps2_data_write(0xF5u) == PROS_INPUT_OK &&
            ps2_data_read(&response) == PROS_INPUT_OK &&
            response == 0xFAu) {
            ps2_scanning_may_be_enabled = 0u;
        }
        /* A disabled controller port is still the final interrupt barrier. */
    }

    if (ps2_port_may_be_enabled || ps2_controller_config_valid) {
        if (ps2_command(0xADu) == PROS_INPUT_OK) {
            ps2_port_may_be_enabled = 0u;
            ps2_drain_output();
        } else {
            rc = PROS_INPUT_EIO;
        }
    }

    if (ps2_saved_config_valid) {
        safe_config = (uint8_t)(
            (ps2_saved_config & (uint8_t)~PROS_PS2_KEYBOARD_CONFIG_IRQ1) |
            PROS_PS2_KEYBOARD_CONFIG_FIRST_PORT_DISABLED);
        if (ps2_command(0x60u) != PROS_INPUT_OK ||
            ps2_data_write(safe_config) != PROS_INPUT_OK) {
            rc = PROS_INPUT_EIO;
        } else {
            ps2_saved_config = safe_config;
            ps2_controller_config_valid = 1u;
            ps2_saved_config_valid = 0u;
        }
    }

    if (rc == PROS_INPUT_OK) {
        ps2_keyboard_active = 0u;
        ps2_port_may_be_enabled = 0u;
        ps2_scanning_may_be_enabled = 0u;
        ps2_controller_config_valid = 0u;
    }
    return rc;
}

int pros_ps2_keyboard_init(void)
{
    uint8_t config;
    uint8_t response;

    if (ps2_keyboard_active || ps2_saved_config_valid ||
        ps2_controller_config_valid || ps2_port_may_be_enabled ||
        ps2_scanning_may_be_enabled)
        return PROS_INPUT_EIO;

    if (pic_disable_irq(1u) != 0)
        return PROS_INPUT_EIO;

    /* Disable the first PS/2 port while configuring its controller. */
    if (ps2_command(0xADu) != PROS_INPUT_OK)
        return PROS_INPUT_EIO;
    ps2_drain_output();

    if (ps2_command(0x20u) != PROS_INPUT_OK ||
        ps2_data_read(&config) != PROS_INPUT_OK)
        return PROS_INPUT_EIO;

    ps2_saved_config = config;
    ps2_saved_config_valid = 1u;
    config = (uint8_t)((config | 0x41u) &
                       (uint8_t)~PROS_PS2_KEYBOARD_CONFIG_FIRST_PORT_DISABLED);
    if (ps2_command(0x60u) != PROS_INPUT_OK ||
        ps2_data_write(config) != PROS_INPUT_OK) {
        (void)pros_ps2_keyboard_shutdown();
        return PROS_INPUT_EIO;
    }
    ps2_controller_config_valid = 1u;

    if (ps2_command(0xAEu) != PROS_INPUT_OK) {
        (void)pros_ps2_keyboard_shutdown();
        return PROS_INPUT_EIO;
    }
    ps2_port_may_be_enabled = 1u;

    if (ps2_data_write(0xF4u) != PROS_INPUT_OK) {
        (void)pros_ps2_keyboard_shutdown();
        return PROS_INPUT_EIO;
    }
    ps2_scanning_may_be_enabled = 1u;
    if (ps2_data_read(&response) != PROS_INPUT_OK || response != 0xFAu) {
        (void)pros_ps2_keyboard_shutdown();
        return PROS_INPUT_EIO;
    }

    if (pic_enable_irq(1u) != 0) {
        (void)pros_ps2_keyboard_shutdown();
        return PROS_INPUT_EIO;
    }
    ps2_keyboard_active = 1u;
    return PROS_INPUT_OK;
}

void pros_ps2_keyboard_irq(void)
{
    uint8_t status = ps2_in8(0x64u);
    if ((status & 0x01u) != 0u) {
        uint8_t value = ps2_in8(0x60u);
        (void)pros_input_ps2_controller_byte(status, value,
                                             timer_uptime_ms());
    }
    pic_eoi_master();
}

static int ps2_driver_probe(struct pros_driver_device *device)
{
    if (!device || device->class_id != PROS_DEVICE_CLASS_INPUT)
        return PROS_DRIVER_EINVAL;
    device->driver_data = &ps2_keyboard_active;
    if (pros_ps2_keyboard_init() != PROS_INPUT_OK) {
        device->driver_data = 0;
        return PROS_DRIVER_EIO;
    }
    return PROS_DRIVER_OK;
}

static int ps2_driver_remove(struct pros_driver_device *device)
{
    if (!device || device->driver_data != &ps2_keyboard_active)
        return PROS_DRIVER_EINVAL;
    if (pros_ps2_keyboard_shutdown() != PROS_INPUT_OK)
        return PROS_DRIVER_EIO;
    device->driver_data = 0;
    return PROS_DRIVER_OK;
}

static void ps2_driver_probe_abort(struct pros_driver_device *device)
{
    (void)pros_ps2_keyboard_shutdown();
    if (device)
        device->driver_data = 0;
}

static const struct pros_driver_id ps2_keyboard_ids[] = {
    { PROS_DRIVER_BUS_PLATFORM, PROS_PS2_KEYBOARD_VENDOR_ID,
      PROS_PS2_KEYBOARD_DEVICE_ID, 0u, 0u, 0u }
};

static const struct pros_driver_ops ps2_keyboard_ops = {
    .probe = ps2_driver_probe,
    .remove = ps2_driver_remove,
    .probe_abort = ps2_driver_probe_abort
};

static const struct pros_driver ps2_keyboard_driver = {
    .name = "ps2-8042-keyboard",
    .version = "1.0.0",
    .abi_version = PROS_DRIVER_ABI_VERSION,
    .flags = PROS_DRIVER_FLAG_NATIVE,
    .origin = PROS_DRIVER_ORIGIN_NATIVE,
    .ids = ps2_keyboard_ids,
    .id_count = 1u,
    .ops = &ps2_keyboard_ops
};

static struct pros_driver_device ps2_keyboard_device = {
    .bus = PROS_DRIVER_BUS_PLATFORM,
    .class_id = PROS_DEVICE_CLASS_INPUT,
    .state = PROS_DEVICE_DISCOVERED,
    .hwid = { PROS_DRIVER_BUS_PLATFORM, PROS_PS2_KEYBOARD_VENDOR_ID,
              PROS_PS2_KEYBOARD_DEVICE_ID, 0u, 0u, 0u },
    .name = "ps2-8042-keyboard",
    .bus_data = &ps2_keyboard_active
};

static uint8_t ps2_keyboard_driver_registered;

int pros_ps2_keyboard_driver_register(void)
{
    int rc;

    if (ps2_keyboard_driver_registered)
        return PROS_DRIVER_EBUSY;

    ps2_keyboard_device.id = 0u;
    ps2_keyboard_device.state = PROS_DEVICE_DISCOVERED;
    ps2_keyboard_device.driver = 0;
    ps2_keyboard_device.driver_data = 0;

    rc = pros_driver_register(&ps2_keyboard_driver);
    if (rc != PROS_DRIVER_OK)
        return rc;
    ps2_keyboard_driver_registered = 1u;

    rc = pros_device_register(&ps2_keyboard_device);
    if (rc != PROS_DRIVER_OK) {
        (void)pros_driver_unregister(&ps2_keyboard_driver);
        ps2_keyboard_driver_registered = 0u;
        return rc;
    }

    rc = pros_driver_bind(ps2_keyboard_device.id);
    if (rc != PROS_DRIVER_OK) {
        (void)pros_device_unregister(ps2_keyboard_device.id);
        (void)pros_driver_unregister(&ps2_keyboard_driver);
        ps2_keyboard_driver_registered = 0u;
        ps2_keyboard_device.id = 0u;
        return rc;
    }
    return PROS_DRIVER_OK;
}

int pros_ps2_keyboard_driver_unregister(void)
{
    int rc;
    uint32_t device_id;

    if (!ps2_keyboard_driver_registered)
        return PROS_DRIVER_ENODEV;
    device_id = ps2_keyboard_device.id;

    rc = pros_driver_unbind(device_id);
    if (rc != PROS_DRIVER_OK)
        return rc;
    rc = pros_device_unregister(device_id);
    if (rc != PROS_DRIVER_OK)
        return rc;
    rc = pros_driver_unregister(&ps2_keyboard_driver);
    if (rc != PROS_DRIVER_OK)
        return rc;

    ps2_keyboard_driver_registered = 0u;
    ps2_keyboard_device.id = 0u;
    ps2_keyboard_device.state = PROS_DEVICE_DISCOVERED;
    ps2_keyboard_device.driver = 0;
    ps2_keyboard_device.driver_data = 0;
    return PROS_DRIVER_OK;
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
    return PROS_DRIVER_ENOTSUP;
}

int pros_ps2_keyboard_driver_unregister(void)
{
    return PROS_DRIVER_ENOTSUP;
}

void pros_ps2_keyboard_irq(void)
{
}
#endif
