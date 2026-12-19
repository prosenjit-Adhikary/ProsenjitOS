#include <stdio.h>
#include "usb_hid.h"
#include "input.h"

int main(void)
{
    if (pros_usb_hid_selftest() != PROS_USB_HID_OK) {
        fputs("USB HID boot-keyboard descriptor tests failed\n", stderr);
        return 1;
    }
    {
        struct pros_input_event events[4];
        uint32_t count = 0u;
        static const uint8_t pressed[8] = {
            0x02u, 0u, 0x04u, 0u, 0u, 0u, 0u, 0u
        };
        static const uint8_t rollover[8] = {
            0u, 0u, 0x01u, 0u, 0u, 0u, 0u, 0u
        };
        static const uint8_t released[8] = {0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};

        pros_input_init();
        if (pros_usb_hid_submit_boot_report(pressed, sizeof(pressed), 100u) !=
                PROS_USB_HID_OK ||
            pros_input_read_events(events, 4u, &count) != PROS_INPUT_OK ||
            count != 2u ||
            events[0].type != PROS_INPUT_KEY || events[0].value0 != 0x2Au ||
            events[0].flags != PROS_INPUT_FLAG_PRESS ||
            events[1].type != PROS_INPUT_KEY || events[1].value0 != 0x1Eu ||
            events[1].flags != PROS_INPUT_FLAG_PRESS) {
            fputs("USB HID decoded report did not publish canonical key presses\n", stderr);
            return 1;
        }

        /* Repeating an unchanged report must not synthesize duplicate presses. */
        if (pros_usb_hid_submit_boot_report(pressed, sizeof(pressed), 100u) !=
                PROS_USB_HID_OK ||
            pros_input_read_events(events, 4u, &count) != PROS_INPUT_ENOENT ||
            count != 0u) {
            fputs("USB HID repeated report generated duplicate key events\n", stderr);
            return 1;
        }

        /* Rollover is not a trustworthy state snapshot: it must not release keys. */
        if (pros_usb_hid_submit_boot_report(rollover, sizeof(rollover), 101u) !=
                PROS_USB_HID_EFORMAT ||
            pros_usb_hid_submit_boot_report(released, sizeof(released), 102u) !=
                PROS_USB_HID_OK ||
            pros_input_read_events(events, 4u, &count) != PROS_INPUT_OK ||
            count != 2u ||
            events[0].value0 != 0x2Au ||
            events[0].flags != PROS_INPUT_FLAG_RELEASE ||
            events[1].value0 != 0x1Eu ||
            events[1].flags != PROS_INPUT_FLAG_RELEASE) {
            fputs("USB HID malformed report changed held-key state\n", stderr);
            return 1;
        }
        /* A full queue must be retryable without losing the held-key transition. */
        {
            struct pros_input_event full[PROS_INPUT_QUEUE_CAPACITY];
            pros_input_init();
            for (uint32_t i = 0u; i < PROS_INPUT_QUEUE_CAPACITY; ++i) {
                if (pros_input_submit_key(0x1Eu, 1u, i) != PROS_INPUT_OK) {
                    fputs("USB HID queue-pressure fixture could not fill input queue\n", stderr);
                    return 1;
                }
            }
            if (pros_usb_hid_submit_boot_report(pressed, sizeof(pressed), 200u) !=
                    PROS_USB_HID_EQUEUE ||
                pros_input_read_events(full, PROS_INPUT_QUEUE_CAPACITY, &count) !=
                    PROS_INPUT_OK ||
                count != PROS_INPUT_QUEUE_CAPACITY ||
                pros_usb_hid_submit_boot_report(pressed, sizeof(pressed), 201u) !=
                    PROS_USB_HID_OK ||
                pros_input_read_events(events, 4u, &count) != PROS_INPUT_OK ||
                count != 2u ||
                events[0].value0 != 0x2Au ||
                events[0].flags != PROS_INPUT_FLAG_PRESS ||
                events[1].value0 != 0x1Eu ||
                events[1].flags != PROS_INPUT_FLAG_PRESS) {
                fputs("USB HID queue-pressure retry lost key transitions\n", stderr);
                return 1;
            }
        }
        /* A report that fills the final queue slot must resume at the first
         * unpublished transition, not duplicate the modifier on retry. */
        {
            struct pros_input_event full[PROS_INPUT_QUEUE_CAPACITY];
            pros_input_init();
            for (uint32_t i = 0u; i + 1u < PROS_INPUT_QUEUE_CAPACITY; ++i) {
                if (pros_input_submit_key(0x1Eu, 1u, i) != PROS_INPUT_OK) {
                    fputs("USB HID partial-pressure fixture could not fill input queue\n", stderr);
                    return 1;
                }
            }
            if (pros_usb_hid_submit_boot_report(pressed, sizeof(pressed), 300u) !=
                    PROS_USB_HID_EQUEUE ||
                pros_input_read_events(full, PROS_INPUT_QUEUE_CAPACITY, &count) !=
                    PROS_INPUT_OK ||
                count != PROS_INPUT_QUEUE_CAPACITY ||
                full[count - 1u].value0 != 0x2Au ||
                full[count - 1u].flags != PROS_INPUT_FLAG_PRESS ||
                pros_usb_hid_submit_boot_report(pressed, sizeof(pressed), 301u) !=
                    PROS_USB_HID_OK ||
                pros_input_read_events(events, 4u, &count) != PROS_INPUT_OK ||
                count != 1u || events[0].value0 != 0x1Eu ||
                events[0].flags != PROS_INPUT_FLAG_PRESS) {
                fputs("USB HID partial queue-pressure retry duplicated or lost a key transition\n", stderr);
                return 1;
            }
        }
        /* Detach/release-all must also resume after a partial queue commit. */
        {
            struct pros_input_event full[PROS_INPUT_QUEUE_CAPACITY];
            pros_input_init();
            if (pros_usb_hid_submit_boot_report(pressed, sizeof(pressed), 400u) !=
                    PROS_USB_HID_OK ||
                pros_input_read_events(events, 4u, &count) != PROS_INPUT_OK ||
                count != 2u) {
                fputs("USB HID release-all fixture could not establish held keys\n", stderr);
                return 1;
            }
            for (uint32_t i = 0u; i + 1u < PROS_INPUT_QUEUE_CAPACITY; ++i) {
                if (pros_input_submit_key(0x1Eu, 1u, i) != PROS_INPUT_OK) {
                    fputs("USB HID release-all fixture could not fill input queue\n", stderr);
                    return 1;
                }
            }
            if (pros_input_usb_hid_release_all(401u) != PROS_INPUT_ENOSPC ||
                pros_input_read_events(full, PROS_INPUT_QUEUE_CAPACITY, &count) !=
                    PROS_INPUT_OK ||
                count != PROS_INPUT_QUEUE_CAPACITY ||
                full[count - 1u].value0 != 0x2Au ||
                full[count - 1u].flags != PROS_INPUT_FLAG_RELEASE ||
                pros_input_usb_hid_release_all(402u) != PROS_INPUT_OK ||
                pros_input_read_events(events, 4u, &count) != PROS_INPUT_OK ||
                count != 1u || events[0].value0 != 0x1Eu ||
                events[0].flags != PROS_INPUT_FLAG_RELEASE ||
                pros_input_usb_hid_release_all(403u) != PROS_INPUT_OK ||
                pros_input_read_events(events, 4u, &count) != PROS_INPUT_ENOENT ||
                count != 0u) {
                fputs("USB HID release-all queue-pressure retry duplicated or lost a release\n", stderr);
                return 1;
            }
        }
    }
    puts("USB HID descriptor/decode/input-queue/queue-pressure tests passed");
    return 0;
}
