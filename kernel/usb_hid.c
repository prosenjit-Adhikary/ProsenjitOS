#include "usb_hid.h"
#include "input.h"

static int hid_usage_to_set1(uint8_t usage, uint16_t *keycode)
{
    static const uint8_t letters[26] = {
        0x1Eu, 0x30u, 0x2Eu, 0x20u, 0x12u, 0x21u, 0x22u, 0x23u,
        0x17u, 0x24u, 0x25u, 0x26u, 0x32u, 0x31u, 0x18u, 0x19u,
        0x10u, 0x13u, 0x1Fu, 0x14u, 0x16u, 0x2Fu, 0x11u, 0x2Du,
        0x15u, 0x2Cu
    };
    static const uint8_t numbers[10] = {
        0x02u, 0x03u, 0x04u, 0x05u, 0x06u,
        0x07u, 0x08u, 0x09u, 0x0Au, 0x0Bu
    };

    if (!keycode)
        return PROS_USB_HID_EINVAL;
    if (usage >= 0x04u && usage <= 0x1Du)
        *keycode = letters[usage - 0x04u];
    else if (usage >= 0x1Eu && usage <= 0x27u)
        *keycode = numbers[usage - 0x1Eu];
    else {
        switch (usage) {
        case 0x28u: *keycode = 0x01Cu; break; /* Enter */
        case 0x29u: *keycode = 0x001u; break; /* Escape */
        case 0x2Au: *keycode = 0x00Eu; break; /* Backspace */
        case 0x2Bu: *keycode = 0x00Fu; break; /* Tab */
        case 0x2Cu: *keycode = 0x039u; break; /* Space */
        case 0x2Du: *keycode = 0x00Cu; break;
        case 0x2Eu: *keycode = 0x00Du; break;
        case 0x2Fu: *keycode = 0x01Au; break;
        case 0x30u: *keycode = 0x01Bu; break;
        case 0x31u: *keycode = 0x02Bu; break;
        case 0x33u: *keycode = 0x027u; break;
        case 0x34u: *keycode = 0x028u; break;
        case 0x35u: *keycode = 0x029u; break;
        case 0x36u: *keycode = 0x033u; break;
        case 0x37u: *keycode = 0x034u; break;
        case 0x38u: *keycode = 0x035u; break;
        case 0x39u: *keycode = 0x03Au; break;
        case 0x3Au: *keycode = 0x03Bu; break; /* F1 */
        case 0x3Bu: *keycode = 0x03Cu; break;
        case 0x3Cu: *keycode = 0x03Du; break;
        case 0x3Du: *keycode = 0x03Eu; break;
        case 0x3Eu: *keycode = 0x03Fu; break;
        case 0x3Fu: *keycode = 0x040u; break;
        case 0x40u: *keycode = 0x041u; break;
        case 0x41u: *keycode = 0x042u; break;
        case 0x42u: *keycode = 0x043u; break;
        case 0x43u: *keycode = 0x044u; break;
        case 0x44u: *keycode = 0x057u; break; /* F11 */
        case 0x45u: *keycode = 0x058u; break; /* F12 */
        case 0x49u: *keycode = 0x152u; break; /* Insert */
        case 0x4Au: *keycode = 0x147u; break; /* Home */
        case 0x4Bu: *keycode = 0x149u; break; /* Page Up */
        case 0x4Cu: *keycode = 0x153u; break; /* Delete */
        case 0x4Du: *keycode = 0x14Fu; break; /* End */
        case 0x4Eu: *keycode = 0x151u; break; /* Page Down */
        case 0x4Fu: *keycode = 0x14Du; break; /* Right */
        case 0x50u: *keycode = 0x14Bu; break; /* Left */
        case 0x51u: *keycode = 0x150u; break; /* Down */
        case 0x52u: *keycode = 0x148u; break; /* Up */
        case 0x46u: *keycode = 0x137u; break; /* Print Screen */
        case 0x47u: *keycode = 0x046u; break; /* Scroll Lock */
        case 0x53u: *keycode = 0x045u; break; /* Num Lock */
        case 0x54u: *keycode = 0x135u; break; /* Keypad / */
        case 0x55u: *keycode = 0x037u; break; /* Keypad * */
        case 0x56u: *keycode = 0x04Au; break; /* Keypad - */
        case 0x57u: *keycode = 0x04Eu; break; /* Keypad + */
        case 0x58u: *keycode = 0x11Cu; break; /* Keypad Enter */
        case 0x59u: *keycode = 0x04Fu; break; /* Keypad 1 */
        case 0x5Au: *keycode = 0x050u; break; /* Keypad 2 */
        case 0x5Bu: *keycode = 0x051u; break; /* Keypad 3 */
        case 0x5Cu: *keycode = 0x04Bu; break; /* Keypad 4 */
        case 0x5Du: *keycode = 0x04Cu; break; /* Keypad 5 */
        case 0x5Eu: *keycode = 0x04Du; break; /* Keypad 6 */
        case 0x5Fu: *keycode = 0x047u; break; /* Keypad 7 */
        case 0x60u: *keycode = 0x048u; break; /* Keypad 8 */
        case 0x61u: *keycode = 0x049u; break; /* Keypad 9 */
        case 0x62u: *keycode = 0x052u; break; /* Keypad 0 */
        case 0x63u: *keycode = 0x053u; break; /* Keypad . */
        case 0x64u: *keycode = 0x056u; break; /* Non-US backslash */
        case 0x65u: *keycode = 0x15Du; break; /* Application */
        case 0xE0u: *keycode = 0x01Du; break; /* Left Ctrl */
        case 0xE1u: *keycode = 0x02Au; break; /* Left Shift */
        case 0xE2u: *keycode = 0x038u; break; /* Left Alt */
        case 0xE3u: *keycode = 0x15Bu; break; /* Left GUI */
        case 0xE4u: *keycode = 0x11Du; break; /* Right Ctrl */
        case 0xE5u: *keycode = 0x036u; break; /* Right Shift */
        case 0xE6u: *keycode = 0x138u; break; /* Right Alt */
        case 0xE7u: *keycode = 0x15Cu; break; /* Right GUI */
        default:
            return PROS_USB_HID_EUNSUPPORTED;
        }
    }
    return PROS_USB_HID_OK;
}

static int hid_key_present(const uint16_t *keys, uint8_t count,
                           uint16_t keycode)
{
    for (uint8_t i = 0u; i < count; ++i)
        if (keys[i] == keycode)
            return 1;
    return 0;
}

static int hid_build_current_keys(const uint8_t *report,
                                  uint16_t *keys, uint8_t *count_out)
{
    uint8_t count = 0u;
    if (!report || !keys || !count_out)
        return PROS_USB_HID_EINVAL;

    for (uint8_t bit = 0u; bit < 8u; ++bit) {
        uint16_t keycode;
        if ((report[0] & (uint8_t)(1u << bit)) == 0u)
            continue;
        if (hid_usage_to_set1((uint8_t)(0xE0u + bit), &keycode) !=
            PROS_USB_HID_OK)
            return PROS_USB_HID_EUNSUPPORTED;
        if (hid_key_present(keys, count, keycode))
            return PROS_USB_HID_EIO;
        keys[count++] = keycode;
    }

    for (uint8_t i = 0u; i < 6u; ++i) {
        uint8_t usage = report[2u + i];
        uint16_t keycode;
        int rc;
        if (usage == 0u)
            continue;
        /* ErrorRollOver, POSTFail and ErrorUndefined preserve prior key state. */
        if (usage <= 3u)
            return PROS_USB_HID_EAGAIN;
        rc = hid_usage_to_set1(usage, &keycode);
        if (rc == PROS_USB_HID_EUNSUPPORTED)
            continue;
        if (rc != PROS_USB_HID_OK)
            return rc;
        if (hid_key_present(keys, count, keycode) ||
            count >= PROS_USB_HID_KEY_MAX)
            return PROS_USB_HID_EIO;
        keys[count++] = keycode;
    }
    *count_out = count;
    return PROS_USB_HID_OK;
}

int pros_usb_hid_decode_boot_keyboard(
    struct pros_usb_hid_decoder *decoder,
    const uint8_t *report, uint32_t report_length, uint64_t timestamp)
{
    struct pros_input_event events[PROS_USB_HID_KEY_MAX * 2u];
    uint16_t current[PROS_USB_HID_KEY_MAX];
    uint8_t current_count = 0u;
    uint32_t event_count = 0u;
    int rc;

    if (!decoder || !report || report_length < 8u)
        return PROS_USB_HID_EINVAL;
    rc = hid_build_current_keys(report, current, &current_count);
    if (rc != PROS_USB_HID_OK)
        return rc;

    /*
     * Release ordinary keys before modifier keys. The boot report stores
     * modifiers first, followed by the six-key array; walking it backwards
     * prevents a consumer from observing Shift-up before the final key-up
     * for a chord such as Shift+A.
     */
    for (uint8_t i = decoder->previous_key_count; i > 0u; --i) {
        uint16_t key = decoder->previous_keycodes[i - 1u];
        if (!hid_key_present(current, current_count, key)) {
            events[event_count++] = (struct pros_input_event) {
                PROSENJIT_INPUT_ABI_VERSION, PROS_INPUT_KEY, timestamp,
                (int32_t)key, 0, PROS_INPUT_FLAG_RELEASE
            };
        }
    }
    for (uint8_t i = 0u; i < current_count; ++i) {
        uint16_t key = current[i];
        if (!hid_key_present(decoder->previous_keycodes,
                             decoder->previous_key_count, key)) {
            events[event_count++] = (struct pros_input_event) {
                PROSENJIT_INPUT_ABI_VERSION, PROS_INPUT_KEY, timestamp,
                (int32_t)key, 0, PROS_INPUT_FLAG_PRESS
            };
        }
    }
    if (event_count != 0u) {
        rc = pros_input_submit_batch(events, event_count);
        if (rc != PROS_INPUT_OK)
            return rc == PROS_INPUT_ENOSPC ? PROS_USB_HID_EBUSY :
                                             PROS_USB_HID_EIO;
    }
    for (uint8_t i = 0u; i < current_count; ++i)
        decoder->previous_keycodes[i] = current[i];
    decoder->previous_key_count = current_count;
    decoder->initialized = 1u;
    return PROS_USB_HID_OK;
}

int pros_usb_hid_decode_boot_mouse(
    struct pros_usb_hid_decoder *decoder,
    const uint8_t *report, uint32_t report_length, uint64_t timestamp)
{
    uint8_t buttons;
    int8_t dx, dy;
    int rc;

    if (!decoder || !report || report_length < 3u)
        return PROS_USB_HID_EINVAL;
    /* Bits 3-7 are reserved/device-specific in the boot protocol; ignore them. */
    buttons = (uint8_t)(report[0] & 0x07u);
    dx = (int8_t)report[1];
    dy = (int8_t)report[2];
    if (buttons == decoder->previous_buttons && dx == 0 && dy == 0) {
        /* The first idle report still establishes a valid known key/button state. */
        decoder->initialized = 1u;
        return PROS_USB_HID_OK;
    }

    rc = pros_input_submit_pointer((int16_t)dx, (int16_t)dy,
                                   buttons, timestamp);
    if (rc != PROS_INPUT_OK)
        return rc == PROS_INPUT_ENOSPC ? PROS_USB_HID_EBUSY :
                                         PROS_USB_HID_EIO;
    decoder->previous_buttons = buttons;
    decoder->initialized = 1u;
    return PROS_USB_HID_OK;
}

int pros_usb_hid_selftest(void)
{
    struct pros_usb_hid_decoder keyboard = {0};
    struct pros_usb_hid_decoder mouse = {0};
    struct pros_input_event events[PROS_INPUT_QUEUE_CAPACITY];
    uint8_t report[8] = {0};
    uint32_t count = 0u;

    pros_input_init();
    report[2] = 0x04u; /* USB HID A */
    if (pros_usb_hid_decode_boot_keyboard(&keyboard, report,
            sizeof(report), 10u) != PROS_USB_HID_OK)
        return -1;
    report[2] = 0u;
    if (pros_usb_hid_decode_boot_keyboard(&keyboard, report,
            sizeof(report), 11u) != PROS_USB_HID_OK ||
        pros_input_read_events(events, PROS_INPUT_QUEUE_CAPACITY,
                               &count) != PROS_INPUT_OK ||
        count != 2u || events[0].value0 != 0x1Eu ||
        events[0].flags != PROS_INPUT_FLAG_PRESS ||
        events[1].value0 != 0x1Eu ||
        events[1].flags != PROS_INPUT_FLAG_RELEASE)
        return -2;

    pros_input_init();
    keyboard = (struct pros_usb_hid_decoder){0};
    report[0] = 0x02u; /* Left Shift */
    report[2] = 0x04u;
    if (pros_usb_hid_decode_boot_keyboard(&keyboard, report,
            sizeof(report), 12u) != PROS_USB_HID_OK ||
        pros_input_read_events(events, PROS_INPUT_QUEUE_CAPACITY,
                               &count) != PROS_INPUT_OK ||
        count != 2u || events[0].value0 != 0x2Au ||
        events[1].value0 != 0x1Eu)
        return -3;

    report[2] = 1u;
    if (pros_usb_hid_decode_boot_keyboard(&keyboard, report,
            sizeof(report), 13u) != PROS_USB_HID_EAGAIN)
        return -4;
    report[0] = 0u;
    report[2] = 0u;
    if (pros_usb_hid_decode_boot_keyboard(&keyboard, report,
            sizeof(report), 14u) != PROS_USB_HID_OK ||
        pros_input_read_events(events, PROS_INPUT_QUEUE_CAPACITY,
                               &count) != PROS_INPUT_OK ||
        count != 2u || events[0].value0 != 0x1Eu ||
        events[0].flags != PROS_INPUT_FLAG_RELEASE ||
        events[1].value0 != 0x2Au ||
        events[1].flags != PROS_INPUT_FLAG_RELEASE)
        return -5;

    pros_input_init();
    keyboard = (struct pros_usb_hid_decoder){0};
    if (pros_usb_hid_decode_boot_keyboard(&keyboard, report, 7u, 20u) !=
        PROS_USB_HID_EINVAL)
        return -6;

    if (pros_usb_hid_decode_boot_mouse(&mouse,
            (const uint8_t[]){0x00u, 0u, 0u}, 3u, 29u) !=
            PROS_USB_HID_OK || !mouse.initialized ||
            pros_input_read_events(events, PROS_INPUT_QUEUE_CAPACITY,
                                   &count) != PROS_INPUT_ENOENT)
        return -15;
    mouse = (struct pros_usb_hid_decoder){0};
    if (pros_usb_hid_decode_boot_mouse(&mouse,
            (const uint8_t[]){0x01u, 5u, 0xFCu}, 3u, 30u) !=
            PROS_USB_HID_OK ||
        pros_input_read_events(events, PROS_INPUT_QUEUE_CAPACITY,
                               &count) != PROS_INPUT_OK ||
        count != 1u || events[0].type != PROS_INPUT_POINTER ||
        events[0].value0 != 5 || events[0].value1 != -4 ||
        events[0].flags != (PROS_INPUT_FLAG_RELATIVE |
                            PROS_INPUT_FLAG_BUTTON1))
        return -7;
    if (pros_usb_hid_decode_boot_mouse(&mouse,
            (const uint8_t[]){0x00u, 0u, 0u}, 3u, 31u) !=
            PROS_USB_HID_OK ||
        pros_input_read_events(events, PROS_INPUT_QUEUE_CAPACITY,
                               &count) != PROS_INPUT_OK ||
        count != 1u || events[0].flags != PROS_INPUT_FLAG_RELATIVE)
        return -8;


    /* Boot mouse button byte bits 3-7 are reserved; ignore them. */
    mouse = (struct pros_usb_hid_decoder){0};
    if (pros_usb_hid_decode_boot_mouse(&mouse,
            (const uint8_t[]){0x09u, 2u, 3u}, 3u, 32u) != PROS_USB_HID_OK ||
        pros_input_read_events(events, PROS_INPUT_QUEUE_CAPACITY,
                               &count) != PROS_INPUT_OK ||
        count != 1u || events[0].value0 != 2 || events[0].value1 != 3 ||
        events[0].flags != (PROS_INPUT_FLAG_RELATIVE |
                            PROS_INPUT_FLAG_BUTTON1))
        return -9;
    /* Keypad and system keys use the same keycodes as the PS/2 path. */
    {
        static const struct { uint8_t usage; uint16_t key; } map[] = {
            {0x46u,0x137u},{0x47u,0x046u},{0x53u,0x045u},{0x54u,0x135u},
            {0x55u,0x037u},{0x56u,0x04Au},{0x57u,0x04Eu},{0x58u,0x11Cu},
            {0x59u,0x04Fu},{0x5Au,0x050u},{0x5Bu,0x051u},{0x5Cu,0x04Bu},
            {0x5Du,0x04Cu},{0x5Eu,0x04Du},{0x5Fu,0x047u},{0x60u,0x048u},
            {0x61u,0x049u},{0x62u,0x052u},{0x63u,0x053u},{0x64u,0x056u},
            {0x65u,0x15Du}
        };
        for (uint32_t i = 0u; i < sizeof(map) / sizeof(map[0]); ++i) {
            uint8_t r[8] = {0};
            pros_input_init();
            keyboard = (struct pros_usb_hid_decoder){0};
            r[2] = map[i].usage;
            if (pros_usb_hid_decode_boot_keyboard(&keyboard, r, sizeof(r),
                    40u) != PROS_USB_HID_OK ||
                pros_input_read_events(events, PROS_INPUT_QUEUE_CAPACITY,
                                       &count) != PROS_INPUT_OK ||
                count != 1u || events[0].value0 != (int32_t)map[i].key)
                return -10;
        }
    }
    return PROS_USB_HID_OK;
}
