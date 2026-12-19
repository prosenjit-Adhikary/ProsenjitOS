#include "input.h"
#ifndef PROSENJIT_HOST_TEST
#include "driver.h"
#include "device_broker.h"
#endif
#ifndef PROSENJIT_HOST_TEST
#include "pic.h"
#include "timer.h"
#endif

/* The sequence-number ring indexes slots with a power-of-two mask. */
_Static_assert((PROS_INPUT_QUEUE_CAPACITY &
                (PROS_INPUT_QUEUE_CAPACITY - 1u)) == 0u,
               "input queue capacity must be a power of two");
_Static_assert(PROS_INPUT_QUEUE_CAPACITY < 0x80000000u,
               "input queue capacity must fit signed sequence differences");

_Static_assert(sizeof(struct pros_input_event) == 32u,
               "input event ABI size must remain stable");

/*
 * Bounded sequence-number ring. Producers may run from different input
 * backends (for example PS/2 IRQ and USB polling) without reserving the same
 * slot. The sequence protocol also keeps the consumer from observing a
 * partially published event.
 */
static struct pros_input_event event_queue[PROS_INPUT_QUEUE_CAPACITY];
static volatile uint32_t event_sequence[PROS_INPUT_QUEUE_CAPACITY];
static volatile uint32_t event_enqueue_position;
static volatile uint32_t event_dequeue_position;
/* One consumer reservation may span copy_to_user; producers remain lock-free. */
static volatile uint32_t event_consumer_lock;
static uint32_t event_reserved_position;
static uint32_t event_reserved_count;
static volatile uint64_t event_dropped;
static uint8_t ps2_extended_prefix;
static uint8_t ps2_pause_state;
static uint8_t input_usb_hid_modifiers;
static uint8_t input_usb_hid_usages[PROS_INPUT_USB_HID_KEY_MAX];
static uint8_t input_usb_hid_usage_count;
static const uint8_t ps2_pause_tail[5] = { 0x1Du, 0x45u, 0xE1u, 0x9Du, 0xC5u };

#ifndef PROSENJIT_HOST_TEST
/*
 * All native input backends feed the common event queue. Publish that
 * aggregate stream as a kernel-owned virtual input device so userspace access
 * must pass through the ordinary device broker rather than bypassing device identity.
 */
static int input_device_probe(struct pros_driver_device *device)
{
    if (!device || device->class_id != PROS_DEVICE_CLASS_INPUT)
        return PROS_DRIVER_EINVAL;
    device->driver_data = (void *)(uintptr_t)1u;
    return PROS_DRIVER_OK;
}

static int input_device_remove(struct pros_driver_device *device)
{
    if (!device)
        return PROS_DRIVER_EINVAL;
    device->driver_data = 0;
    return PROS_DRIVER_OK;
}

static const struct pros_driver_id input_driver_ids[] = {
    { PROS_DRIVER_BUS_VIRTUAL, 0x5052u, 0x534Bu, 0x09u, 0u, 0u }
};
static const struct pros_driver_ops input_driver_ops = {
    .probe = input_device_probe,
    .remove = input_device_remove
};
static const struct pros_driver input_driver = {
    .name = "prosenjit-input-core",
    .version = "1.0.0",
    .abi_version = PROS_DRIVER_ABI_VERSION,
    .flags = PROS_DRIVER_FLAG_NATIVE,
    .origin = PROS_DRIVER_ORIGIN_NATIVE,
    .ids = input_driver_ids,
    .id_count = 1u,
    .ops = &input_driver_ops
};
static struct pros_driver_device input_device = {
    .id = 0u,
    .bus = PROS_DRIVER_BUS_VIRTUAL,
    .class_id = PROS_DEVICE_CLASS_INPUT,
    .state = PROS_DEVICE_DISCOVERED,
    .hwid = { PROS_DRIVER_BUS_VIRTUAL, 0x5052u, 0x534Bu, 0x09u, 0u, 0u },
    .name = "native-input-event-stream"
};
static uint8_t input_device_registered;

int pros_input_register_device(uint32_t *device_id_out)
{
    int rc;
    if (device_id_out)
        *device_id_out = 0u;
    if (input_device_registered)
        return PROS_INPUT_EIO;

    rc = pros_driver_register(&input_driver);
    if (rc != PROS_DRIVER_OK)
        return PROS_INPUT_EIO;

    rc = pros_device_register(&input_device);
    if (rc != PROS_DRIVER_OK) {
        (void)pros_driver_unregister(&input_driver);
        return PROS_INPUT_EIO;
    }

    rc = pros_driver_bind(input_device.id);
    if (rc != PROS_DRIVER_OK) {
        (void)pros_device_unregister(input_device.id);
        (void)pros_driver_unregister(&input_driver);
        return PROS_INPUT_EIO;
    }

    if (input_device.state != PROS_DEVICE_BOUND ||
        input_device.driver != &input_driver ||
        input_device.driver_data == 0) {
        (void)pros_driver_unbind(input_device.id);
        (void)pros_device_unregister(input_device.id);
        (void)pros_driver_unregister(&input_driver);
        return PROS_INPUT_EIO;
    }

    input_device_registered = 1u;
    if (device_id_out)
        *device_id_out = input_device.id;
    return PROS_INPUT_OK;
}

int pros_input_check_read_access(uint64_t process_id)
{
    if (process_id == 0u || process_id > UINT32_MAX)
        return PROS_INPUT_EINVAL;
    if (!input_device_registered || input_device.id == 0u)
        return PROS_INPUT_ENOTSUP;
    return pros_device_check(input_device.id, (uint32_t)process_id,
                             PROS_DEVICE_PERMISSION_READ) == PROS_DRIVER_OK
        ? PROS_INPUT_OK : PROS_INPUT_EPERM;
}
#else
int pros_input_register_device(uint32_t *device_id_out)
{
    if (device_id_out)
        *device_id_out = 0u;
    return PROS_INPUT_ENOTSUP;
}

int pros_input_check_read_access(uint64_t process_id)
{
    (void)process_id;
    return PROS_INPUT_ENOTSUP;
}
#endif


void pros_input_init(void)
{
    /*
     * Initialization/reset is a quiescent operation: callers must ensure no
     * producer or consumer is active while the queue is reinitialized.
     */
    __atomic_store_n(&event_enqueue_position, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&event_dequeue_position, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&event_consumer_lock, 0u, __ATOMIC_RELAXED);
    event_reserved_position = 0u;
    event_reserved_count = 0u;
    for (uint32_t i = 0u; i < PROS_INPUT_QUEUE_CAPACITY; ++i)
        __atomic_store_n(&event_sequence[i], i, __ATOMIC_RELAXED);
    __atomic_store_n(&event_dropped, 0u, __ATOMIC_RELEASE);
    ps2_extended_prefix = 0u;
    ps2_pause_state = 0u;
    input_usb_hid_modifiers = 0u;
    input_usb_hid_usage_count = 0u;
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

    for (;;) {
        uint32_t position = __atomic_load_n(&event_enqueue_position,
                                            __ATOMIC_RELAXED);
        uint32_t slot = position & (PROS_INPUT_QUEUE_CAPACITY - 1u);
        uint32_t sequence = __atomic_load_n(&event_sequence[slot],
                                            __ATOMIC_ACQUIRE);
        int32_t difference = (int32_t)(sequence - position);

        if (difference == 0) {
            uint32_t expected = position;
            if (__atomic_compare_exchange_n(&event_enqueue_position,
                    &expected, position + 1u, 1,
                    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                event_queue[slot] = event;
                __atomic_store_n(&event_sequence[slot], position + 1u,
                                 __ATOMIC_RELEASE);
                return PROS_INPUT_OK;
            }
            continue;
        }
        if (difference < 0) {
            (void)__atomic_add_fetch(&event_dropped, 1u, __ATOMIC_RELAXED);
            return PROS_INPUT_ENOSPC;
        }
    }
}
int pros_ps2_status_valid(uint8_t status)
{
    /* OBF must be set; auxiliary, timeout and parity-error bytes are rejected. */
    return (status & 0x01u) != 0u && (status & 0xE0u) == 0u;
}

/* Return 1 for ACK, 0 for RESEND, and -1 for every other response. */
int pros_ps2_response_status(uint8_t response)
{
    if (response == 0xFAu)
        return 1;
    if (response == 0xFEu)
        return 0;
    return -1;
}

/*
 * Select the first keyboard port only: enable IRQ1 and translation, disable
 * IRQ12 and the auxiliary clock, and enable the first-port clock.
 * Preserve controller system/reserved bits.
 */
uint8_t pros_ps2_configure_first_port(uint8_t config)
{
    return (uint8_t)((config | 0x61u) & (uint8_t)~0x12u);
}

int pros_input_ps2_scancode(uint8_t scancode, uint64_t timestamp)
{
    uint8_t extended;
    uint8_t released;
    uint8_t code;
    uint16_t keycode;

    /* Match Pause's exact tail; reprocess a mismatch as a fresh scan code. */
    if (ps2_pause_state != 0u) {
        uint8_t expected = ps2_pause_tail[ps2_pause_state - 1u];
        if (scancode == expected) {
            if (ps2_pause_state == sizeof(ps2_pause_tail))
                ps2_pause_state = 0u;
            else
                ++ps2_pause_state;
            return PROS_INPUT_OK;
        }
        ps2_pause_state = 0u;
    }
    if (scancode == 0xE1u) {
        ps2_pause_state = 1u;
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


/*
 * USB HID Keyboard/Keypad usage IDs are translated to the same physical
 * Set-1-style key identifiers used by the legacy PS/2 path. This is a
 * physical-key mapping, not a character/layout conversion.
 */
static uint16_t input_hid_usage_to_keycode(uint8_t usage)
{
    static const uint8_t letters[26] = {
        0x1Eu, 0x30u, 0x2Eu, 0x20u, 0x12u, 0x21u, 0x22u, 0x23u, 0x17u,
        0x24u, 0x25u, 0x26u, 0x32u, 0x31u, 0x18u, 0x19u, 0x10u, 0x13u,
        0x1Fu, 0x14u, 0x16u, 0x2Fu, 0x11u, 0x2Du, 0x15u, 0x2Cu
    };
    static const uint8_t digits[10] = {
        0x02u, 0x03u, 0x04u, 0x05u, 0x06u,
        0x07u, 0x08u, 0x09u, 0x0Au, 0x0Bu
    };
    static const uint8_t functions[12] = {
        0x3Bu, 0x3Cu, 0x3Du, 0x3Eu, 0x3Fu, 0x40u,
        0x41u, 0x42u, 0x43u, 0x44u, 0x57u, 0x58u
    };
    static const uint16_t keypad_digits[9] = {
        0x04Fu, 0x050u, 0x051u, 0x04Bu, 0x04Cu,
        0x04Du, 0x047u, 0x048u, 0x049u
    };

    if (usage >= 0x04u && usage <= 0x1Du)
        return letters[usage - 0x04u];
    if (usage >= 0x1Eu && usage <= 0x27u)
        return digits[usage - 0x1Eu];
    if (usage >= 0x3Au && usage <= 0x45u)
        return functions[usage - 0x3Au];
    if (usage >= 0x59u && usage <= 0x61u)
        return keypad_digits[usage - 0x59u];

    switch (usage) {
    case 0x28u: return 0x01Cu; /* Enter */
    case 0x29u: return 0x001u; /* Escape */
    case 0x2Au: return 0x00Eu; /* Backspace */
    case 0x2Bu: return 0x00Fu; /* Tab */
    case 0x2Cu: return 0x039u; /* Space */
    case 0x2Du: return 0x00Cu; /* - _ */
    case 0x2Eu: return 0x00Du; /* = + */
    case 0x2Fu: return 0x01Au; /* [ { */
    case 0x30u: return 0x01Bu; /* ] } */
    case 0x31u: return 0x02Bu; /* Backslash */
    case 0x32u: return 0x056u; /* Non-US # ~ */
    case 0x33u: return 0x027u; /* ; : */
    case 0x34u: return 0x028u; /* ' " */
    case 0x35u: return 0x029u; /* Grave/tilde */
    case 0x36u: return 0x033u; /* , < */
    case 0x37u: return 0x034u; /* . > */
    case 0x38u: return 0x035u; /* / ? */
    case 0x39u: return 0x03Au; /* Caps Lock */
    case 0x46u: return 0x137u; /* Print Screen */
    case 0x47u: return 0x046u; /* Scroll Lock */
    case 0x49u: return 0x152u; /* Insert */
    case 0x4Au: return 0x147u; /* Home */
    case 0x4Bu: return 0x149u; /* Page Up */
    case 0x4Cu: return 0x153u; /* Delete */
    case 0x4Du: return 0x14Fu; /* End */
    case 0x4Eu: return 0x151u; /* Page Down */
    case 0x4Fu: return 0x14Du; /* Right */
    case 0x50u: return 0x14Bu; /* Left */
    case 0x51u: return 0x150u; /* Down */
    case 0x52u: return 0x148u; /* Up */
    case 0x53u: return 0x145u; /* Num Lock */
    case 0x54u: return 0x135u; /* Keypad / */
    case 0x55u: return 0x037u; /* Keypad * */
    case 0x56u: return 0x04Au; /* Keypad - */
    case 0x57u: return 0x04Eu; /* Keypad + */
    case 0x58u: return 0x11Cu; /* Keypad Enter */
    case 0x62u: return 0x052u; /* Keypad 0 */
    case 0x63u: return 0x053u; /* Keypad . */
    case 0x64u: return 0x056u; /* Non-US Backslash */
    case 0x65u: return 0x15Du; /* Application */
    case 0xE0u: return 0x01Du; /* Left Control */
    case 0xE1u: return 0x02Au; /* Left Shift */
    case 0xE2u: return 0x038u; /* Left Alt */
    case 0xE3u: return 0x15Bu; /* Left GUI */
    case 0xE4u: return 0x11Du; /* Right Control */
    case 0xE5u: return 0x036u; /* Right Shift */
    case 0xE6u: return 0x138u; /* Right Alt */
    case 0xE7u: return 0x15Cu; /* Right GUI */
    default: return 0u;
    }
}

static uint8_t input_hid_has_usage(const uint8_t *usages, uint8_t count,
                                   uint8_t usage)
{
    for (uint8_t i = 0u; i < count; ++i)
        if (usages[i] == usage)
            return 1u;
    return 0u;
}

/* The USB report consumer is single-owner; event publication remains MPMC. */
int pros_input_usb_hid_report(uint8_t modifiers, const uint8_t *usages,
                              uint8_t usage_count, uint64_t timestamp)
{
    uint8_t new_usages[6];
    uint8_t new_count = 0u;

    if (usage_count > PROS_INPUT_USB_HID_KEY_MAX ||
        (usage_count != 0u && !usages))
        return PROS_INPUT_EINVAL;

    for (uint8_t i = 0u; i < usage_count; ++i) {
        if (usages[i] <= 3u || usages[i] >= 0xE0u)
            return PROS_INPUT_EINVAL;
        for (uint8_t j = 0u; j < i; ++j)
            if (usages[i] == usages[j])
                return PROS_INPUT_EINVAL;
        if (input_hid_usage_to_keycode(usages[i]) != 0u)
            new_usages[new_count++] = usages[i];
    }

    for (uint8_t bit = 0u; bit < 8u; ++bit) {
        uint8_t mask = (uint8_t)(1u << bit);
        if ((input_usb_hid_modifiers & mask) != 0u &&
            (modifiers & mask) == 0u) {
            int rc = pros_input_submit_key(
                input_hid_usage_to_keycode((uint8_t)(0xE0u + bit)),
                0u, timestamp);
            if (rc != PROS_INPUT_OK)
                return rc;
            input_usb_hid_modifiers &= (uint8_t)~mask;
        }
    }

    for (uint8_t i = 0u; i < input_usb_hid_usage_count;) {
        uint8_t old_usage = input_usb_hid_usages[i];
        if (!input_hid_has_usage(new_usages, new_count, old_usage)) {
            int rc = pros_input_submit_key(
                input_hid_usage_to_keycode(old_usage), 0u, timestamp);
            if (rc != PROS_INPUT_OK)
                return rc;
            input_usb_hid_usages[i] =
                input_usb_hid_usages[--input_usb_hid_usage_count];
        } else {
            ++i;
        }
    }

    for (uint8_t bit = 0u; bit < 8u; ++bit) {
        uint8_t mask = (uint8_t)(1u << bit);
        if ((modifiers & mask) != 0u &&
            (input_usb_hid_modifiers & mask) == 0u) {
            int rc = pros_input_submit_key(
                input_hid_usage_to_keycode((uint8_t)(0xE0u + bit)),
                1u, timestamp);
            if (rc != PROS_INPUT_OK)
                return rc;
            input_usb_hid_modifiers |= mask;
        }
    }

    for (uint8_t i = 0u; i < new_count; ++i) {
        uint8_t usage = new_usages[i];
        if (!input_hid_has_usage(input_usb_hid_usages,
                                 input_usb_hid_usage_count, usage)) {
            int rc = pros_input_submit_key(
                input_hid_usage_to_keycode(usage), 1u, timestamp);
            if (rc != PROS_INPUT_OK)
                return rc;
            input_usb_hid_usages[input_usb_hid_usage_count++] = usage;
        }
    }
    return PROS_INPUT_OK;
}

int pros_input_usb_hid_release_all(uint64_t timestamp)
{
    for (uint8_t bit = 0u; bit < 8u; ++bit) {
        uint8_t mask = (uint8_t)(1u << bit);
        if ((input_usb_hid_modifiers & mask) != 0u) {
            int rc = pros_input_submit_key(
                input_hid_usage_to_keycode((uint8_t)(0xE0u + bit)),
                0u, timestamp);
            if (rc != PROS_INPUT_OK)
                return rc;
            input_usb_hid_modifiers &= (uint8_t)~mask;
        }
    }
    while (input_usb_hid_usage_count != 0u) {
        uint8_t usage =
            input_usb_hid_usages[input_usb_hid_usage_count - 1u];
        int rc = pros_input_submit_key(
            input_hid_usage_to_keycode(usage), 0u, timestamp);
        if (rc != PROS_INPUT_OK)
            return rc;
        --input_usb_hid_usage_count;
    }
    return PROS_INPUT_OK;
}

/*
 * US-QWERTY character translation is deliberately separate from physical
 * input collection. Each consumer owns its modifier/caps state, so multiple
 * sessions do not share sticky modifiers. Key identifiers are Set-1 make
 * codes with bit 8 set for E0-prefixed keys.
 */
struct input_keymap_entry {
    uint16_t keycode;
    uint8_t normal;
    uint8_t shifted;
    uint8_t alphabetic;
};

static const struct input_keymap_entry input_us_keymap[] = {
    {0x1Eu,'a','A',1u},{0x30u,'b','B',1u},{0x2Eu,'c','C',1u},
    {0x20u,'d','D',1u},{0x12u,'e','E',1u},{0x21u,'f','F',1u},
    {0x22u,'g','G',1u},{0x23u,'h','H',1u},{0x17u,'i','I',1u},
    {0x24u,'j','J',1u},{0x25u,'k','K',1u},{0x26u,'l','L',1u},
    {0x32u,'m','M',1u},{0x31u,'n','N',1u},{0x18u,'o','O',1u},
    {0x19u,'p','P',1u},{0x10u,'q','Q',1u},{0x13u,'r','R',1u},
    {0x1Fu,'s','S',1u},{0x14u,'t','T',1u},{0x16u,'u','U',1u},
    {0x2Fu,'v','V',1u},{0x11u,'w','W',1u},{0x2Du,'x','X',1u},
    {0x15u,'y','Y',1u},{0x2Cu,'z','Z',1u},
    {0x02u,'1','!',0u},{0x03u,'2','@',0u},{0x04u,'3','#',0u},
    {0x05u,'4','$',0u},{0x06u,'5','%',0u},{0x07u,'6','^',0u},
    {0x08u,'7','&',0u},{0x09u,'8','*',0u},{0x0Au,'9','(',0u},
    {0x0Bu,'0',')',0u},{0x0Cu,'-','_',0u},{0x0Du,'=','+',0u},
    {0x1Au,'[','{',0u},{0x1Bu,']','}',0u},{0x2Bu,'\\','|',0u},
    {0x27u,';',':',0u},{0x28u,'\'','"',0u},{0x29u,'`','~',0u},
    {0x33u,',','<',0u},{0x34u,'.','>',0u},{0x35u,'/','?',0u},
    {0x39u,' ',' ',0u}
};

void pros_input_keymap_us_reset(struct pros_input_keymap_state *state)
{
    if (state)
        *state = (struct pros_input_keymap_state){0};
}

int pros_input_keymap_us_translate(struct pros_input_keymap_state *state,
                                   uint16_t keycode, uint8_t pressed,
                                   uint32_t *codepoint)
{
    uint8_t shift, control, alt;

    if (!state || !codepoint || keycode == 0u || keycode > 0x1FFu ||
        pressed > 1u)
        return PROS_INPUT_EINVAL;
    *codepoint = 0u;

    switch (keycode) {
    case 0x02Au: state->left_shift = pressed; return PROS_INPUT_OK;
    case 0x036u: state->right_shift = pressed; return PROS_INPUT_OK;
    case 0x01Du: state->left_ctrl = pressed; return PROS_INPUT_OK;
    case 0x11Du: state->right_ctrl = pressed; return PROS_INPUT_OK;
    case 0x038u: state->left_alt = pressed; return PROS_INPUT_OK;
    case 0x138u: state->right_alt = pressed; return PROS_INPUT_OK;
    case 0x03Au:
        if (pressed && !state->caps_down)
            state->caps_lock ^= 1u;
        state->caps_down = pressed;
        return PROS_INPUT_OK;
    default: break;
    }

    if (!pressed)
        return PROS_INPUT_OK;
    shift = (uint8_t)(state->left_shift || state->right_shift);
    control = (uint8_t)(state->left_ctrl || state->right_ctrl);
    alt = (uint8_t)(state->left_alt || state->right_alt);
    if (alt)
        return PROS_INPUT_OK;

    if (keycode == 0x01Cu) {
        *codepoint = control ? 0u : (uint32_t)'\n';
        return PROS_INPUT_OK;
    }
    if (keycode == 0x00Fu) {
        *codepoint = control ? 0u : (uint32_t)'\t';
        return PROS_INPUT_OK;
    }
    if (keycode == 0x00Eu) {
        *codepoint = control ? 0u : (uint32_t)'\b';
        return PROS_INPUT_OK;
    }

    for (uint32_t i = 0u;
         i < sizeof(input_us_keymap) / sizeof(input_us_keymap[0]); ++i) {
        const struct input_keymap_entry *entry = &input_us_keymap[i];
        if (entry->keycode != keycode)
            continue;
        if (control) {
            if (entry->alphabetic) {
                uint8_t lower = entry->normal;
                *codepoint = (uint32_t)(lower - 'a' + 1u);
            }
            return PROS_INPUT_OK;
        }
        if (entry->alphabetic)
            *codepoint = (uint32_t)(((shift != 0u) ^
                                     (state->caps_lock != 0u))
                                    ? entry->shifted : entry->normal);
        else
            *codepoint = (uint32_t)(shift ? entry->shifted : entry->normal);
        return PROS_INPUT_OK;
    }
    return PROS_INPUT_OK;
}

int pros_input_read_begin(struct pros_input_event *events,
                          uint32_t capacity, uint32_t *count_out)
{
    uint32_t count = 0u;
    uint32_t position;

    if (count_out)
        *count_out = 0u;
    if (!events || !count_out || capacity == 0u ||
        capacity > PROS_INPUT_QUEUE_CAPACITY)
        return PROS_INPUT_EINVAL;
    if (__atomic_exchange_n(&event_consumer_lock, 1u, __ATOMIC_ACQUIRE) != 0u)
        return PROS_INPUT_EBUSY;

    position = __atomic_load_n(&event_dequeue_position, __ATOMIC_RELAXED);
    while (count < capacity) {
        uint32_t slot = (position + count) &
                        (PROS_INPUT_QUEUE_CAPACITY - 1u);
        uint32_t sequence = __atomic_load_n(&event_sequence[slot],
                                            __ATOMIC_ACQUIRE);
        int32_t difference = (int32_t)(sequence - (position + count + 1u));
        if (difference == 0) {
            events[count++] = event_queue[slot];
            continue;
        }
        if (difference < 0)
            break;
        /* A positive sequence gap is inconsistent with the single-consumer
         * reservation contract; leave the queue untouched and fail closed. */
        __atomic_store_n(&event_consumer_lock, 0u, __ATOMIC_RELEASE);
        return PROS_INPUT_EIO;
    }

    if (count == 0u) {
        __atomic_store_n(&event_consumer_lock, 0u, __ATOMIC_RELEASE);
        return PROS_INPUT_ENOENT;
    }
    event_reserved_position = position;
    event_reserved_count = count;
    *count_out = count;
    return PROS_INPUT_OK;
}

int pros_input_read_commit(uint32_t count)
{
    uint32_t position;
    if (__atomic_load_n(&event_consumer_lock, __ATOMIC_RELAXED) != 1u ||
        count == 0u || count != event_reserved_count)
        return PROS_INPUT_EINVAL;

    position = event_reserved_position;
    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t slot = (position + i) &
                        (PROS_INPUT_QUEUE_CAPACITY - 1u);
        __atomic_store_n(&event_sequence[slot],
            position + i + PROS_INPUT_QUEUE_CAPACITY, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&event_dequeue_position, position + count,
                     __ATOMIC_RELAXED);
    event_reserved_count = 0u;
    __atomic_store_n(&event_consumer_lock, 0u, __ATOMIC_RELEASE);
    return PROS_INPUT_OK;
}

void pros_input_read_abort(void)
{
    if (__atomic_load_n(&event_consumer_lock, __ATOMIC_RELAXED) != 1u)
        return;
    event_reserved_count = 0u;
    __atomic_store_n(&event_consumer_lock, 0u, __ATOMIC_RELEASE);
}

int pros_input_read_events(struct pros_input_event *events,
                           uint32_t capacity, uint32_t *count_out)
{
    int rc = pros_input_read_begin(events, capacity, count_out);
    if (rc != PROS_INPUT_OK)
        return rc;
    rc = pros_input_read_commit(*count_out);
    return rc == PROS_INPUT_OK ? PROS_INPUT_OK : PROS_INPUT_EIO;
}
void pros_input_text_consumer_reset(struct pros_input_text_consumer *consumer)
{
    if (consumer)
        pros_input_keymap_us_reset(&consumer->keymap);
}

int pros_input_read_text(struct pros_input_text_consumer *consumer,
                         uint32_t *codepoints, uint32_t capacity,
                         uint32_t *count_out)
{
    uint32_t produced = 0u;
    uint32_t consumed = 0u;

    if (count_out)
        *count_out = 0u;
    if (!consumer || !codepoints || !count_out || capacity == 0u ||
        capacity > PROS_INPUT_QUEUE_CAPACITY)
        return PROS_INPUT_EINVAL;

    /* Read one event per transaction: never consume characters that do not
     * fit in the caller's output buffer. Modifier-only events are committed
     * too, so their state advances in FIFO order. */
    while (produced < capacity && consumed < PROS_INPUT_QUEUE_CAPACITY) {
        struct pros_input_event event;
        uint32_t event_count = 0u;
        uint32_t codepoint = 0u;
        int rc = pros_input_read_begin(&event, 1u, &event_count);
        if (rc == PROS_INPUT_ENOENT)
            break;
        if (rc != PROS_INPUT_OK) {
            *count_out = produced;
            return produced != 0u ? PROS_INPUT_OK : rc;
        }
        if (event_count != 1u) {
            pros_input_read_abort();
            *count_out = produced;
            return produced != 0u ? PROS_INPUT_OK : PROS_INPUT_EIO;
        }

        /*
         * Translate against a private candidate state. Publish that state
         * only after the matching queue event has been committed; if commit
         * fails and the event is retried, modifiers/Caps must not advance
         * twice for the same physical transition.
         */
        {
            struct pros_input_keymap_state next_keymap = consumer->keymap;

            if (event.type == PROS_INPUT_KEY && event.value0 > 0 &&
                event.value0 <= 0x1FF &&
                (event.flags == PROS_INPUT_FLAG_PRESS ||
                 event.flags == PROS_INPUT_FLAG_RELEASE)) {
                rc = pros_input_keymap_us_translate(&next_keymap,
                    (uint16_t)event.value0,
                    event.flags == PROS_INPUT_FLAG_PRESS ? 1u : 0u,
                    &codepoint);
                if (rc != PROS_INPUT_OK) {
                    pros_input_read_abort();
                    *count_out = produced;
                    return produced != 0u ? PROS_INPUT_OK : PROS_INPUT_EIO;
                }
            }

            rc = pros_input_read_commit(1u);
            if (rc != PROS_INPUT_OK) {
                pros_input_read_abort();
                *count_out = produced;
                return produced != 0u ? PROS_INPUT_OK : PROS_INPUT_EIO;
            }
            consumer->keymap = next_keymap;
        }
        ++consumed;
        if (codepoint != 0u)
            codepoints[produced++] = codepoint;
    }

    *count_out = produced;
    return produced != 0u ? PROS_INPUT_OK : PROS_INPUT_ENOENT;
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

    /* Malformed Pause prefixes must not swallow real or extended keys. */
    pros_input_init();
    if (pros_input_ps2_scancode(0xE1u, 200u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0x30u, 201u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0xE1u, 202u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0xE0u, 203u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0x48u, 204u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0xE1u, 205u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0x1Du, 205u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0x45u, 205u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0xE1u, 205u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0x9Du, 205u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0xC5u, 205u) != PROS_INPUT_OK ||
        pros_input_ps2_scancode(0x20u, 206u) != PROS_INPUT_OK ||
        pros_input_read_events(events, PROS_INPUT_QUEUE_CAPACITY, &count) != PROS_INPUT_OK ||
        count != 3u || events[0].value0 != 0x30 ||
        events[0].flags != PROS_INPUT_FLAG_PRESS || events[1].value0 != 0x148 ||
        events[1].flags != PROS_INPUT_FLAG_PRESS || events[2].value0 != 0x20 ||
        events[2].flags != PROS_INPUT_FLAG_PRESS)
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

    /*
     * Exercise repeated slot reuse across several ring wraps. This catches
     * stale sequence publication and verifies that the queue remains usable
     * after full/empty transitions.
     */
    for (uint32_t round = 0u; round < 16u; ++round) {
        for (uint32_t i = 0u; i < PROS_INPUT_QUEUE_CAPACITY; ++i) {
            uint16_t code = (uint16_t)(((round + i) % 0x1FFu) + 1u);
            if (pros_input_submit_key(code, 1u,
                    (uint64_t)round * PROS_INPUT_QUEUE_CAPACITY + i) !=
                    PROS_INPUT_OK)
                return PROS_INPUT_EIO;
        }
        if (pros_input_read_events(events, PROS_INPUT_QUEUE_CAPACITY,
                                   &count) != PROS_INPUT_OK ||
            count != PROS_INPUT_QUEUE_CAPACITY)
            return PROS_INPUT_EIO;
        for (uint32_t i = 0u; i < count; ++i) {
            uint16_t expected =
                (uint16_t)(((round + i) % 0x1FFu) + 1u);
            if (events[i].value0 != expected ||
                events[i].timestamp !=
                    (uint64_t)round * PROS_INPUT_QUEUE_CAPACITY + i)
                return PROS_INPUT_EIO;
        }
    }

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

/*
 * Drain stale controller output before issuing a command. A bounded drain
 * must end with OBF clear; otherwise command/response framing is ambiguous.
 */
static int ps2_drain_output(void)
{
    for (uint32_t i = 0u; i < 32u; ++i) {
        uint8_t status = ps2_in8(0x64u);
        if ((status & 0x01u) == 0u)
            return PROS_INPUT_OK;
        (void)ps2_in8(0x60u);
    }
    return (ps2_in8(0x64u) & 0x01u) == 0u ?
        PROS_INPUT_OK : PROS_INPUT_EIO;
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
    if (!value)
        return PROS_INPUT_EIO;

    /*
     * Controller output can contain auxiliary-device or corrupt bytes.
     * Always consume OBF data, but accept only a clean first-port response.
     */
    for (uint32_t i = 0u; i < 100000u; ++i) {
        uint8_t status = ps2_in8(0x64u);
        uint8_t response;
        if ((status & 0x01u) == 0u)
            continue;
        response = ps2_in8(0x60u);
        if (!pros_ps2_status_valid(status))
            continue;
        *value = response;
        return PROS_INPUT_OK;
    }
    return PROS_INPUT_EIO;
}

static void ps2_keyboard_init_rollback(void)
{
    /* Never leave IRQ1 unmasked or the controller port enabled on failure. */
    (void)pic_disable_irq(1u);
    if (ps2_command(0xADu) == PROS_INPUT_OK)
        (void)ps2_drain_output();
}

int pros_ps2_keyboard_init(void)
{
    uint8_t config;
    uint8_t response;

    if (pic_disable_irq(1u) != 0)
        return PROS_INPUT_EIO;

    /* Disable both ports while configuring the first-port controller path. */
    if (ps2_command(0xADu) != PROS_INPUT_OK ||
        ps2_command(0xA7u) != PROS_INPUT_OK ||
        ps2_drain_output() != PROS_INPUT_OK)
        goto failed;

    if (ps2_command(0x20u) != PROS_INPUT_OK ||
        ps2_data_read(&config) != PROS_INPUT_OK)
        goto failed;

    config = pros_ps2_configure_first_port(config);
    if (ps2_command(0x60u) != PROS_INPUT_OK ||
        ps2_data_write(config) != PROS_INPUT_OK ||
        ps2_command(0xAEu) != PROS_INPUT_OK)
        goto failed;

    /* Keyboard may request RESEND; retry the bounded F4 command sequence. */
    for (uint32_t attempt = 0u; attempt < 3u; ++attempt) {
        int response_status;
        if (ps2_data_write(0xF4u) != PROS_INPUT_OK ||
            ps2_data_read(&response) != PROS_INPUT_OK)
            goto failed;
        response_status = pros_ps2_response_status(response);
        if (response_status > 0)
            break;
        if (response_status < 0 || attempt == 2u)
            goto failed;
    }

    if (pic_enable_irq(1u) != 0)
        goto failed;
    return PROS_INPUT_OK;

failed:
    ps2_keyboard_init_rollback();
    return PROS_INPUT_EIO;
}

void pros_ps2_keyboard_irq(void)
{
    uint8_t status = ps2_in8(0x64u);
    if ((status & 0x01u) != 0u) {
        uint8_t value = ps2_in8(0x60u);
        if (pros_ps2_status_valid(status))
            (void)pros_input_ps2_scancode(value, timer_uptime_ms());
    }
    (void)pic_eoi_irq(1u);
}
#else
int pros_ps2_keyboard_init(void)
{
    return PROS_INPUT_ENOTSUP;
}

void pros_ps2_keyboard_irq(void)
{
}
#endif
