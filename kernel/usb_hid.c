#include "usb_hid.h"
#include "input.h"

#define USB_HID_DESC_CONFIGURATION 2u
#define USB_HID_DESC_INTERFACE 4u
#define USB_HID_DESC_ENDPOINT 5u
#define USB_HID_DESC_HID 0x21u
#define USB_HID_DESC_REPORT 0x22u
#define USB_HID_CLASS 0x03u
#define USB_HID_SUBCLASS_BOOT 0x01u
#define USB_HID_PROTOCOL_KEYBOARD 0x01u
#define USB_HID_ENDPOINT_IN 0x80u
#define USB_HID_ENDPOINT_NUMBER_MASK 0x0Fu
#define USB_HID_ENDPOINT_TRANSFER_MASK 0x03u
#define USB_HID_ENDPOINT_INTERRUPT 0x03u
#define USB_HID_MAX_REPORT_DESCRIPTOR 4096u

struct usb_hid_interface_state {
    uint8_t number;
    uint8_t alternate;
    uint8_t expected_endpoints;
    uint8_t actual_endpoints;
    uint8_t is_boot_keyboard;
    uint8_t hid_descriptor_seen;
    uint8_t endpoint_in;
    uint8_t endpoint_out;
    uint8_t interval;
    uint16_t packet_in;
    uint16_t packet_out;
    uint16_t report_length;
};

static uint16_t usb_hid_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void usb_hid_clear(struct pros_usb_hid_keyboard_interface *out)
{
    out->interface_number = 0u;
    out->alternate_setting = 0u;
    out->endpoint_in = 0u;
    out->endpoint_out = 0u;
    out->max_packet_in = 0u;
    out->max_packet_out = 0u;
    out->report_descriptor_length = 0u;
    out->interval = 0u;
    out->configuration_value = 0u;
}

static int usb_hid_finish_interface(
    const struct usb_hid_interface_state *state, uint8_t config_value,
    struct pros_usb_hid_keyboard_interface *selected, uint32_t *matches)
{
    if (state->actual_endpoints != state->expected_endpoints)
        return PROS_USB_HID_EFORMAT;

    if (state->is_boot_keyboard && state->alternate == 0u) {
        if (!state->hid_descriptor_seen || state->report_length == 0u ||
            state->endpoint_in == 0u || state->interval == 0u)
            return PROS_USB_HID_EFORMAT;
        ++*matches;
        if (*matches == 1u) {
            selected->interface_number = state->number;
            selected->alternate_setting = state->alternate;
            selected->endpoint_in = state->endpoint_in;
            selected->endpoint_out = state->endpoint_out;
            selected->max_packet_in = state->packet_in;
            selected->max_packet_out = state->packet_out;
            selected->report_descriptor_length = state->report_length;
            selected->interval = state->interval;
            selected->configuration_value = config_value;
        }
    }
    return PROS_USB_HID_OK;
}

int pros_usb_hid_select_boot_keyboard(
    const uint8_t *descriptors, uint32_t descriptor_length,
    struct pros_usb_hid_keyboard_interface *out)
{
    uint8_t seen_interfaces[256];
    uint8_t seen_default_interfaces[256];
    uint8_t config_value, declared_interfaces;
    uint16_t total_length;
    uint32_t offset, interface_count = 0u, matches = 0u;
    uint8_t have_interface = 0u;
    struct usb_hid_interface_state state = {0};
    struct pros_usb_hid_keyboard_interface selected = {0};

    if (!descriptors || !out)
        return PROS_USB_HID_EINVAL;
    usb_hid_clear(out);
    usb_hid_clear(&selected);
    for (uint32_t i = 0u; i < sizeof(seen_interfaces); ++i) {
        seen_interfaces[i] = 0u;
        seen_default_interfaces[i] = 0u;
    }

    if (descriptor_length < 9u || descriptors[0] != 9u ||
        descriptors[1] != USB_HID_DESC_CONFIGURATION ||
        (descriptors[7] & 0x80u) == 0u ||
        (descriptors[7] & 0x1Fu) != 0u)
        return PROS_USB_HID_EFORMAT;

    total_length = usb_hid_le16(descriptors + 2u);
    declared_interfaces = descriptors[4];
    config_value = descriptors[5];
    if (total_length < 9u || total_length > descriptor_length ||
        declared_interfaces == 0u || config_value == 0u)
        return PROS_USB_HID_EFORMAT;

    offset = 9u;
    while (offset < total_length) {
        uint8_t length, type;
        const uint8_t *d;

        if (total_length - offset < 2u)
            return PROS_USB_HID_EFORMAT;
        d = descriptors + offset;
        length = d[0];
        type = d[1];
        if (length < 2u || length > total_length - offset)
            return PROS_USB_HID_EFORMAT;

        if (type == USB_HID_DESC_INTERFACE) {
            int rc;
            if (length != 9u)
                return PROS_USB_HID_EFORMAT;
            if (have_interface) {
                rc = usb_hid_finish_interface(&state, config_value,
                                               &selected, &matches);
                if (rc != PROS_USB_HID_OK)
                    return rc;
            }

            if (d[3] == 0u) {
                if (seen_default_interfaces[d[2]] != 0u)
                    return PROS_USB_HID_EFORMAT;
                seen_default_interfaces[d[2]] = 1u;
            }
            state.number = d[2];
            state.alternate = d[3];
            state.expected_endpoints = d[4];
            state.actual_endpoints = 0u;
            state.is_boot_keyboard =
                (d[5] == USB_HID_CLASS &&
                 d[6] == USB_HID_SUBCLASS_BOOT &&
                 d[7] == USB_HID_PROTOCOL_KEYBOARD) ? 1u : 0u;
            state.hid_descriptor_seen = 0u;
            state.endpoint_in = 0u;
            state.endpoint_out = 0u;
            state.interval = 0u;
            state.packet_in = 0u;
            state.packet_out = 0u;
            state.report_length = 0u;
            have_interface = 1u;

            if (seen_interfaces[state.number] == 0u) {
                seen_interfaces[state.number] = 1u;
                ++interface_count;
            }
        } else if (type == USB_HID_DESC_HID && have_interface &&
                   state.is_boot_keyboard && state.alternate == 0u) {
            uint8_t descriptor_count;
            uint8_t report_count = 0u;
            uint16_t report_length = 0u;
            if (length < 9u || state.hid_descriptor_seen)
                return PROS_USB_HID_EFORMAT;
            descriptor_count = d[5];
            if (descriptor_count == 0u ||
                length != (uint8_t)(6u + 3u * descriptor_count))
                return PROS_USB_HID_EFORMAT;
            for (uint32_t i = 0u; i < descriptor_count; ++i) {
                const uint8_t *entry = d + 6u + i * 3u;
                if (entry[0] == USB_HID_DESC_REPORT) {
                    ++report_count;
                    report_length = usb_hid_le16(entry + 1u);
                }
            }
            if (report_count != 1u || report_length == 0u ||
                report_length > USB_HID_MAX_REPORT_DESCRIPTOR)
                return PROS_USB_HID_EFORMAT;
            state.hid_descriptor_seen = 1u;
            state.report_length = report_length;
        } else if (type == USB_HID_DESC_ENDPOINT) {
            uint8_t address, attributes, number;
            uint16_t raw_packet, packet;
            if (!have_interface || length != 7u ||
                state.actual_endpoints == 0xFFu)
                return PROS_USB_HID_EFORMAT;
            /* HID class-specific descriptors precede endpoint descriptors. */
            if (state.is_boot_keyboard && state.alternate == 0u &&
                !state.hid_descriptor_seen)
                return PROS_USB_HID_EFORMAT;
            ++state.actual_endpoints;
            if (!state.is_boot_keyboard || state.alternate != 0u)
                continue;

            address = d[2];
            attributes = d[3];
            number = (uint8_t)(address & USB_HID_ENDPOINT_NUMBER_MASK);
            raw_packet = usb_hid_le16(d + 4u);
            packet = (uint16_t)(raw_packet & 0x07FFu);
            if (number == 0u || (address & 0x70u) != 0u ||
                (raw_packet & 0xF800u) != 0u)
                return PROS_USB_HID_EFORMAT;
            if ((attributes & USB_HID_ENDPOINT_TRANSFER_MASK) !=
                USB_HID_ENDPOINT_INTERRUPT)
                continue;
            if ((attributes & 0xFCu) != 0u || packet == 0u || packet > 64u ||
                d[6] == 0u)
                return PROS_USB_HID_EFORMAT;

            if ((address & USB_HID_ENDPOINT_IN) != 0u) {
                if (state.endpoint_in != 0u)
                    return PROS_USB_HID_EFORMAT;
                if (packet < 8u)
                    return PROS_USB_HID_EFORMAT;
                state.endpoint_in = address;
                state.packet_in = packet;
                state.interval = d[6];
            } else {
                if (state.endpoint_out != 0u)
                    return PROS_USB_HID_EFORMAT;
                state.endpoint_out = address;
                state.packet_out = packet;
            }
        }

        offset += length;
    }

    if (have_interface) {
        int rc = usb_hid_finish_interface(&state, config_value,
                                          &selected, &matches);
        if (rc != PROS_USB_HID_OK)
            return rc;
    }

    if (offset != total_length || interface_count != declared_interfaces)
        return PROS_USB_HID_EFORMAT;
    if (matches == 0u)
        return PROS_USB_HID_ENOTFOUND;
    if (matches != 1u)
        return PROS_USB_HID_EUNSUPPORTED;

    *out = selected;
    return PROS_USB_HID_OK;
}


int pros_usb_hid_decode_boot_report(
    const uint8_t *report, uint32_t report_length,
    struct pros_usb_hid_boot_report *out)
{
    struct pros_usb_hid_boot_report decoded = {0};
    if (!out)
        return PROS_USB_HID_EINVAL;
    /* A rejected device report must not leave stale key state in the caller. */
    *out = decoded;
    if (!report || report_length != PROS_USB_HID_BOOT_REPORT_SIZE)
        return PROS_USB_HID_EINVAL;
    /* Boot-protocol modifier bits 6-7 and byte 1 are reserved and must be zero. */
    if ((report[0] & 0xC0u) != 0u || report[1] != 0u)
        return PROS_USB_HID_EFORMAT;
    decoded.modifiers = report[0];
    for (uint32_t i = 2u; i < PROS_USB_HID_BOOT_REPORT_SIZE; ++i) {
        uint8_t usage = report[i];
        if (usage == 0u)
            continue;
        /* HID ErrorRollOver/ErrorPostFail/ErrorUndefined means the device
         * cannot provide a trustworthy set of simultaneously-held keys. */
        if (usage <= 3u)
            return PROS_USB_HID_EFORMAT;
        for (uint32_t j = 0u; j < decoded.key_count; ++j)
            if (decoded.keycodes[j] == usage)
                return PROS_USB_HID_EFORMAT;
        decoded.keycodes[decoded.key_count++] = usage;
    }
    *out = decoded;
    return PROS_USB_HID_OK;
}


/*
 * Decode one boot-keyboard report and publish it to the canonical input queue.
 * A malformed report never changes held-key state. Queue pressure is reported
 * separately so the caller may retry the same report; the input publisher
 * commits each event/state transition incrementally.
 */
int pros_usb_hid_submit_boot_report(const uint8_t *report,
                                    uint32_t report_length,
                                    uint64_t timestamp)
{
    struct pros_usb_hid_boot_report decoded;
    int rc = pros_usb_hid_decode_boot_report(report, report_length, &decoded);
    if (rc != PROS_USB_HID_OK)
        return rc;
    rc = pros_input_usb_hid_report(decoded.modifiers, decoded.keycodes,
                                   decoded.key_count, timestamp);
    return rc == PROS_INPUT_OK ? PROS_USB_HID_OK : PROS_USB_HID_EQUEUE;
}

int pros_usb_hid_selftest(void)
{
    static const uint8_t valid[] = {
        9u, 2u, 34u, 0u, 1u, 1u, 0u, 0x80u, 50u,
        9u, 4u, 2u, 0u, 1u, 0x03u, 0x01u, 0x01u, 0u,
        9u, 0x21u, 0x11u, 0x01u, 0u, 1u, 0x22u, 63u, 0u,
        7u, 5u, 0x81u, 0x03u, 8u, 0u, 10u
    };
    static const uint8_t duplicate_default[] = {
        9u, 2u, 43u, 0u, 1u, 1u, 0u, 0x80u, 50u,
        9u, 4u, 2u, 0u, 1u, 0x03u, 0x01u, 0x01u, 0u,
        9u, 0x21u, 0x11u, 0x01u, 0u, 1u, 0x22u, 63u, 0u,
        7u, 5u, 0x81u, 0x03u, 8u, 0u, 10u,
        9u, 4u, 2u, 0u, 1u, 0x03u, 0x01u, 0x01u, 0u
    };
    static const uint8_t hid_after_endpoint[] = {
        9u, 2u, 34u, 0u, 1u, 1u, 0u, 0x80u, 50u,
        9u, 4u, 2u, 0u, 1u, 0x03u, 0x01u, 0x01u, 0u,
        7u, 5u, 0x81u, 0x03u, 8u, 0u, 10u,
        9u, 0x21u, 0x11u, 0x01u, 0u, 1u, 0x22u, 63u, 0u
    };
    struct pros_usb_hid_keyboard_interface selected;
    struct pros_usb_hid_boot_report report_out;
    static const uint8_t boot_report[8] = {0x05u, 0u, 0x04u, 0x05u, 0u, 0u, 0u, 0u};
    static const uint8_t rollover_report[8] = {0u, 0u, 0x01u, 0u, 0u, 0u, 0u, 0u};
    static const uint8_t reserved_modifier_report[8] =
        {0x40u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    static const uint8_t reserved_byte_report[8] =
        {0u, 1u, 0u, 0u, 0u, 0u, 0u, 0u};
    uint8_t malformed[sizeof(valid)];
    if (pros_usb_hid_decode_boot_report(boot_report, sizeof(boot_report),
                                        &report_out) != PROS_USB_HID_OK ||
        report_out.modifiers != 0x05u || report_out.key_count != 2u ||
        report_out.keycodes[0] != 0x04u || report_out.keycodes[1] != 0x05u)
        return -9;
    if (pros_usb_hid_decode_boot_report(rollover_report,
            sizeof(rollover_report), &report_out) != PROS_USB_HID_EFORMAT)
        return -10;
    if (pros_usb_hid_decode_boot_report(boot_report, 7u,
            &report_out) != PROS_USB_HID_EINVAL)
        return -11;
    report_out.modifiers = 0xFFu;
    report_out.key_count = 0xFFu;
    report_out.keycodes[0] = 0xFFu;
    if (pros_usb_hid_decode_boot_report(reserved_modifier_report,
            sizeof(reserved_modifier_report), &report_out) !=
                PROS_USB_HID_EFORMAT ||
        report_out.modifiers != 0u || report_out.key_count != 0u ||
        report_out.keycodes[0] != 0u)
        return -15;
    report_out.modifiers = 0xFFu;
    report_out.key_count = 0xFFu;
    if (pros_usb_hid_decode_boot_report(reserved_byte_report,
            sizeof(reserved_byte_report), &report_out) !=
                PROS_USB_HID_EFORMAT ||
        report_out.modifiers != 0u || report_out.key_count != 0u)
        return -16;


    if (pros_usb_hid_select_boot_keyboard(hid_after_endpoint,
            sizeof(hid_after_endpoint), &selected) != PROS_USB_HID_EFORMAT ||
        selected.endpoint_in != 0u ||
        selected.report_descriptor_length != 0u)
        return -14;

    if (pros_usb_hid_select_boot_keyboard(valid, sizeof(valid), &selected) !=
            PROS_USB_HID_OK ||
        selected.interface_number != 2u ||
        selected.alternate_setting != 0u ||
        selected.endpoint_in != 0x81u ||
        selected.endpoint_out != 0u ||
        selected.max_packet_in != 8u ||
        selected.report_descriptor_length != 63u ||
        selected.interval != 10u || selected.configuration_value != 1u)
        return -1;

    if (pros_usb_hid_select_boot_keyboard(valid, 8u, &selected) !=
        PROS_USB_HID_EFORMAT)
        return -2;

    for (uint32_t i = 0u; i < sizeof(valid); ++i)
        malformed[i] = valid[i];
    malformed[25] = 0u; /* report descriptor length */
    malformed[26] = 0u;
    if (pros_usb_hid_select_boot_keyboard(malformed, sizeof(malformed),
                                          &selected) != PROS_USB_HID_EFORMAT)
        return -3;

    for (uint32_t i = 0u; i < sizeof(valid); ++i)
        malformed[i] = valid[i];
    malformed[30] = 7u; /* boot report requires at least eight bytes */
    if (pros_usb_hid_select_boot_keyboard(malformed, sizeof(malformed),
                                          &selected) != PROS_USB_HID_EFORMAT)
        return -4;

    for (uint32_t i = 0u; i < sizeof(valid); ++i)
        malformed[i] = valid[i];
    malformed[31] = 0u; /* interrupt polling interval must be nonzero */
    if (pros_usb_hid_select_boot_keyboard(malformed, sizeof(malformed),
                                          &selected) != PROS_USB_HID_EFORMAT)
        return -5;

    for (uint32_t i = 0u; i < sizeof(valid); ++i)
        malformed[i] = valid[i];
    malformed[28] = 0x02u; /* bulk endpoints are not HID interrupt endpoints */
    if (pros_usb_hid_select_boot_keyboard(malformed, sizeof(malformed),
                                          &selected) != PROS_USB_HID_EFORMAT)
        return -6;

    for (uint32_t i = 0u; i < sizeof(valid); ++i)
        malformed[i] = valid[i];
    malformed[1] = 0u;
    if (pros_usb_hid_select_boot_keyboard(malformed, sizeof(malformed),
                                          &selected) != PROS_USB_HID_EFORMAT)
        return -7;

    if (pros_usb_hid_select_boot_keyboard(duplicate_default,
                                          sizeof(duplicate_default),
                                          &selected) != PROS_USB_HID_EFORMAT)
        return -8;

    /*
     * Every strict prefix of the valid configuration must fail closed and
     * clear the caller's output, including cuts through descriptor headers.
     */
    for (uint32_t length = 0u; length < sizeof(valid); ++length) {
        selected.endpoint_in = 0xFFu;
        selected.report_descriptor_length = 0xFFFFu;
        if (pros_usb_hid_select_boot_keyboard(valid, length, &selected) !=
                PROS_USB_HID_EFORMAT ||
            selected.endpoint_in != 0u ||
            selected.report_descriptor_length != 0u ||
            selected.configuration_value != 0u)
            return -12;
    }

    /*
     * A second interrupt-IN endpoint on the selected boot interface is
     * ambiguous: reject it rather than silently choosing one.
     */
    {
        uint8_t duplicate_endpoint[sizeof(valid) + 7u];
        for (uint32_t i = 0u; i < sizeof(valid); ++i)
            duplicate_endpoint[i] = valid[i];
        duplicate_endpoint[2] = (uint8_t)sizeof(duplicate_endpoint);
        duplicate_endpoint[3] = 0u;
        duplicate_endpoint[13] = 2u; /* interface endpoint count */
        for (uint32_t i = 0u; i < 7u; ++i)
            duplicate_endpoint[sizeof(valid) + i] = valid[27u + i];
        selected.endpoint_in = 0xFFu;
        if (pros_usb_hid_select_boot_keyboard(duplicate_endpoint,
                sizeof(duplicate_endpoint), &selected) !=
                    PROS_USB_HID_EFORMAT ||
            selected.endpoint_in != 0u ||
            selected.report_descriptor_length != 0u)
            return -13;
    }

    /* Failure must leave no partially selected endpoint authority. */
    if (selected.endpoint_in != 0u || selected.report_descriptor_length != 0u)
        return -8;
    return PROS_USB_HID_OK;
}
