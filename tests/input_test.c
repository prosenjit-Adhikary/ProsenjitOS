#include <stdio.h>
#include "driver_class.h"
#include "input.h"

_Static_assert(sizeof(struct pros_input_event) == 32u,
               "versioned userspace input event ABI changed");
_Static_assert(sizeof(struct pros_driver_input_event) == 8u,
               "driver-private input sample layout changed");

int main(void)
{
    if (pros_input_check_read_access(1u) != PROS_INPUT_ENOTSUP ||
        pros_input_check_read_access(0u) != PROS_INPUT_ENOTSUP) {
        fputs("host input access must remain unavailable without the device broker\n", stderr);
        return 1;
    }
    for (uint32_t status = 0u; status <= 0xFFu; ++status) {
        int expected = (status & 0x01u) != 0u &&
                       (status & 0xE0u) == 0u;
        if (pros_ps2_status_valid((uint8_t)status) != expected) {
            fputs("PS/2 controller status filtering tests failed\n", stderr);
            return 1;
        }
    }

    for (uint32_t response = 0u; response <= 0xFFu; ++response) {
        int expected = response == 0xFAu ? 1 :
                       response == 0xFEu ? 0 : -1;
        if (pros_ps2_response_status((uint8_t)response) != expected) {
            fputs("PS/2 keyboard ACK/RESEND classification tests failed\n", stderr);
            return 1;
        }
    }
    /* Exhaustively check that only the primary keyboard port is enabled. */
    for (uint32_t config = 0u; config <= 0xFFu; ++config) {
        uint8_t actual = pros_ps2_configure_first_port((uint8_t)config);
        uint8_t expected = (uint8_t)((config | 0x61u) & (uint8_t)~0x12u);
        if (actual != expected || (actual & 0x53u) != 0x41u ||
            (actual & 0x60u) != 0x60u ||
            (actual & 0x8Cu) != ((uint8_t)config & 0x8Cu)) {
            fputs("PS/2 controller configuration tests failed\n", stderr);
            return 1;
        }
    }
    if (pros_input_selftest() != PROS_INPUT_OK) {
        fputs("native input decoder/queue tests failed\n", stderr);
        return 1;
    }
    {
        struct pros_input_event reserved[4], received[4];
        uint32_t reserved_count = 0u, received_count = 0u;
        pros_input_init();
        if (pros_input_submit_key(0x1Eu, 1u, 100u) != PROS_INPUT_OK ||
            pros_input_read_begin(reserved, 4u, &reserved_count) != PROS_INPUT_OK ||
            reserved_count != 1u || reserved[0].value0 != 0x1Eu ||
            pros_input_read_begin(received, 4u, &received_count) != PROS_INPUT_EBUSY) {
            fputs("input transactional read reservation failed\n", stderr);
            return 1;
        }
        /* A producer may append while the consumer holds an uncommitted read. */
        if (pros_input_submit_key(0x30u, 1u, 101u) != PROS_INPUT_OK) {
            fputs("input producer blocked by read reservation\n", stderr);
            return 1;
        }
        pros_input_read_abort();
        if (pros_input_read_begin(received, 4u, &received_count) != PROS_INPUT_OK ||
            received_count != 2u || received[0].value0 != 0x1Eu ||
            received[1].value0 != 0x30u ||
            pros_input_read_commit(received_count) != PROS_INPUT_OK ||
            pros_input_read_begin(received, 4u, &received_count) != PROS_INPUT_ENOENT) {
            fputs("input read abort/commit did not preserve FIFO events\n", stderr);
            return 1;
        }
    }
    {
        struct pros_input_event reserved[2], received[2];
        uint32_t count = 0u;

        pros_input_init();
        pros_input_read_abort();
        if (pros_input_read_commit(1u) != PROS_INPUT_EINVAL ||
            pros_input_read_begin(0, 1u, &count) != PROS_INPUT_EINVAL ||
            pros_input_read_begin(reserved, 0u, &count) != PROS_INPUT_EINVAL ||
            pros_input_read_begin(reserved, PROS_INPUT_QUEUE_CAPACITY + 1u,
                                  &count) != PROS_INPUT_EINVAL ||
            pros_input_read_begin(reserved, 1u, 0) != PROS_INPUT_EINVAL) {
            fputs("input read invalid-argument handling failed\n", stderr);
            return 1;
        }
        if (pros_input_submit_key(0x1Eu, 1u, 200u) != PROS_INPUT_OK ||
            pros_input_read_begin(reserved, 2u, &count) != PROS_INPUT_OK ||
            count != 1u ||
            pros_input_read_commit(0u) != PROS_INPUT_EINVAL ||
            pros_input_read_commit(2u) != PROS_INPUT_EINVAL ||
            pros_input_read_begin(received, 2u, &count) != PROS_INPUT_EBUSY) {
            fputs("input read rejected-commit reservation recovery failed\n", stderr);
            return 1;
        }
        pros_input_read_abort();
        if (pros_input_read_begin(received, 2u, &count) != PROS_INPUT_OK ||
            count != 1u || received[0].value0 != 0x1Eu ||
            pros_input_read_commit(1u) != PROS_INPUT_OK ||
            pros_input_read_begin(received, 2u, &count) != PROS_INPUT_ENOENT) {
            fputs("input read abort after rejected commit lost queued data\n", stderr);
            return 1;
        }
    }
    {
        struct pros_input_event events[PROS_INPUT_QUEUE_CAPACITY];
        uint32_t count = 0u;
        pros_input_init();
        for (uint32_t i = 0u; i < PROS_INPUT_QUEUE_CAPACITY; ++i)
            if (pros_input_submit_key((uint16_t)(0x40u + i), 1u, 400u + i) !=
                PROS_INPUT_OK) {
                fputs("input queue wraparound initial fill failed\n", stderr);
                return 1;
            }
        if (pros_input_read_events(events, 24u, &count) != PROS_INPUT_OK ||
            count != 24u) {
            fputs("input queue wraparound initial drain failed\n", stderr);
            return 1;
        }
        for (uint32_t i = 0u; i < 24u; ++i)
            if (pros_input_submit_key((uint16_t)(0x80u + i), 1u, 500u + i) !=
                PROS_INPUT_OK) {
                fputs("input queue wraparound refill failed\n", stderr);
                return 1;
            }
        if (pros_input_read_events(events, PROS_INPUT_QUEUE_CAPACITY,
                                   &count) != PROS_INPUT_OK ||
            count != PROS_INPUT_QUEUE_CAPACITY) {
            fputs("input queue wraparound drain failed\n", stderr);
            return 1;
        }
        for (uint32_t i = 0u; i < 8u; ++i)
            if (events[i].value0 != (int32_t)(0x58u + i)) {
                fputs("input queue wraparound FIFO prefix mismatch\n", stderr);
                return 1;
            }
        for (uint32_t i = 0u; i < 24u; ++i)
            if (events[8u + i].value0 != (int32_t)(0x80u + i)) {
                fputs("input queue wraparound FIFO suffix mismatch\n", stderr);
                return 1;
            }
    }
    {
        static const uint8_t first_keys[] = { 0x04u, 0x05u };
        static const uint8_t second_keys[] = { 0x05u, 0x06u };
        static const uint8_t duplicate_keys[] = { 0x04u, 0x04u };
        struct pros_input_event events[PROS_INPUT_QUEUE_CAPACITY];
        uint32_t count = 0u;
        pros_input_init();
        if (pros_input_usb_hid_report(0x02u, first_keys, 2u, 300u) !=
                PROS_INPUT_OK ||
            pros_input_usb_hid_report(0u, second_keys, 2u, 301u) !=
                PROS_INPUT_OK ||
            pros_input_read_events(events, 8u, &count) != PROS_INPUT_OK ||
            count != 6u ||
            events[0].value0 != 0x02Au || events[0].flags != PROS_INPUT_FLAG_PRESS ||
            events[1].value0 != 0x01Eu || events[1].flags != PROS_INPUT_FLAG_PRESS ||
            events[2].value0 != 0x030u || events[2].flags != PROS_INPUT_FLAG_PRESS ||
            events[3].value0 != 0x02Au || events[3].flags != PROS_INPUT_FLAG_RELEASE ||
            events[4].value0 != 0x01Eu || events[4].flags != PROS_INPUT_FLAG_RELEASE ||
            events[5].value0 != 0x02Eu || events[5].flags != PROS_INPUT_FLAG_PRESS) {
            fputs("USB HID to common input event translation failed\n", stderr);
            return 1;
        }
        if (pros_input_usb_hid_report(0u, duplicate_keys, 2u, 302u) !=
                PROS_INPUT_EINVAL) {
            fputs("USB HID duplicate usage validation failed\n", stderr);
            return 1;
        }
        if (pros_input_usb_hid_release_all(303u) != PROS_INPUT_OK ||
            pros_input_read_events(events, 8u, &count) != PROS_INPUT_OK ||
            count != 2u ||
            events[0].value0 != 0x02Eu ||
            events[0].flags != PROS_INPUT_FLAG_RELEASE ||
            events[1].value0 != 0x030u ||
            events[1].flags != PROS_INPUT_FLAG_RELEASE) {
            fputs("USB HID detach key-release cleanup failed\n", stderr);
            return 1;
        }
        {
            static const uint8_t navigation_keys[] = { 0x4Fu, 0x59u };
            if (pros_input_usb_hid_report(0x80u, navigation_keys, 2u, 304u) !=
                    PROS_INPUT_OK ||
                pros_input_read_events(events, 8u, &count) != PROS_INPUT_OK ||
                count != 3u ||
                events[0].value0 != 0x15Cu ||
                events[1].value0 != 0x14Du ||
                events[2].value0 != 0x04Fu ||
                pros_input_usb_hid_release_all(305u) != PROS_INPUT_OK ||
                pros_input_read_events(events, 8u, &count) != PROS_INPUT_OK ||
                count != 3u) {
                fputs("USB HID navigation/keypad/modifier mapping failed\n", stderr);
                return 1;
            }
        }
        {
            static const uint8_t all_keys[] = {
                0x04u, 0x05u, 0x06u, 0x07u, 0x08u, 0x09u
            };
            pros_input_init();
            if (pros_input_usb_hid_report(0xFFu, all_keys, 6u, 306u) !=
                    PROS_INPUT_OK)
                return 1;
            for (uint32_t i = 0u; i < 18u; ++i)
                if (pros_input_submit_key((uint16_t)(0x60u + i), 1u, 307u) !=
                    PROS_INPUT_OK)
                    return 1;
            if (pros_input_usb_hid_report(0u, 0, 0u, 308u) !=
                    PROS_INPUT_ENOSPC ||
                pros_input_read_events(events, PROS_INPUT_QUEUE_CAPACITY,
                                       &count) != PROS_INPUT_OK ||
                count != PROS_INPUT_QUEUE_CAPACITY ||
                pros_input_usb_hid_report(0u, 0, 0u, 309u) !=
                    PROS_INPUT_OK ||
                pros_input_read_events(events, PROS_INPUT_QUEUE_CAPACITY,
                                       &count) != PROS_INPUT_OK ||
                count != 14u) {
                fputs("USB HID queue backpressure recovery failed\n", stderr);
                return 1;
            }
            for (uint32_t i = 0u; i < count; ++i)
                if (events[i].flags != PROS_INPUT_FLAG_RELEASE) {
                    fputs("USB HID queue retry lost held-key state\n", stderr);
                    return 1;
                }
        }
    }

    {
        struct pros_input_keymap_state state;
        uint32_t ch = 0u;
        pros_input_keymap_us_reset(&state);
#define KEY(code, down, expected) \
        do { if (pros_input_keymap_us_translate(&state, (code), (down), &ch) != PROS_INPUT_OK || ch != (expected)) { \
            fputs("US keymap translation regression failed\n", stderr); return 1; } } while (0)
        KEY(0x1Eu, 1u, 'a');
        KEY(0x1Eu, 0u, 0u);
        KEY(0x2Au, 1u, 0u);
        KEY(0x1Eu, 1u, 'A');
        KEY(0x36u, 1u, 0u);
        KEY(0x2Au, 0u, 0u);
        KEY(0x1Eu, 1u, 'A'); /* right shift remains active */
        KEY(0x36u, 0u, 0u);
        KEY(0x3Au, 1u, 0u);
        KEY(0x3Au, 1u, 0u); /* typematic make does not retoggle caps */
        KEY(0x3Au, 0u, 0u);
        KEY(0x1Eu, 1u, 'A');
        KEY(0x2Au, 1u, 0u);
        KEY(0x1Eu, 1u, 'a'); /* caps XOR shift */
        KEY(0x2Au, 0u, 0u);
        KEY(0x3Au, 1u, 0u);
        KEY(0x3Au, 0u, 0u);
        KEY(0x2Au, 1u, 0u);
        KEY(0x02u, 1u, '!');
        KEY(0x02u, 0u, 0u);
        KEY(0x2Au, 0u, 0u);
        KEY(0x1Cu, 1u, '\n');
        KEY(0x1Cu, 0u, 0u);
        KEY(0x0Fu, 1u, '\t');
        KEY(0x0Fu, 0u, 0u);
        KEY(0x1Du, 1u, 0u);
        KEY(0x2Eu, 1u, 3u); /* Ctrl+C */
        KEY(0x2Eu, 0u, 0u);
        KEY(0x1Du, 0u, 0u);
        KEY(0x138u, 1u, 0u); /* Alt suppresses printable output */
        KEY(0x30u, 1u, 0u);
        KEY(0x138u, 0u, 0u);
        if (pros_input_keymap_us_translate(&state, 0u, 1u, &ch) != PROS_INPUT_EINVAL ||
            pros_input_keymap_us_translate(&state, 0x200u, 1u, &ch) != PROS_INPUT_EINVAL ||
            pros_input_keymap_us_translate(&state, 0x1Eu, 2u, &ch) != PROS_INPUT_EINVAL ||
            pros_input_keymap_us_translate(0, 0x1Eu, 1u, &ch) != PROS_INPUT_EINVAL ||
            pros_input_keymap_us_translate(&state, 0x1Eu, 1u, 0) != PROS_INPUT_EINVAL) {
            fputs("US keymap invalid-argument validation failed\n", stderr);
            return 1;
        }
#undef KEY
    }

    {
        struct pros_input_text_consumer consumer;
        uint32_t text[4], count = 0u;
        pros_input_init();
        pros_input_text_consumer_reset(&consumer);
        if (pros_input_submit_key(0x2Au, 1u, 600u) != PROS_INPUT_OK ||
            pros_input_submit_key(0x1Eu, 1u, 601u) != PROS_INPUT_OK ||
            pros_input_submit_key(0x1Eu, 0u, 602u) != PROS_INPUT_OK ||
            pros_input_submit_key(0x2Au, 0u, 603u) != PROS_INPUT_OK ||
            pros_input_submit_key(0x30u, 1u, 604u) != PROS_INPUT_OK ||
            pros_input_read_text(&consumer, text, 4u, &count) != PROS_INPUT_OK ||
            count != 2u || text[0] != (uint32_t)'A' ||
            text[1] != (uint32_t)'b' ||
            pros_input_read_text(&consumer, text, 4u, &count) != PROS_INPUT_ENOENT ||
            count != 0u) {
            fputs("native input event-to-text consumer integration failed\n", stderr);
            return 1;
        }
        /* Output capacity is a hard consumption boundary: no later key lost. */
        pros_input_init();
        pros_input_text_consumer_reset(&consumer);
        if (pros_input_submit_key(0x1Eu, 1u, 610u) != PROS_INPUT_OK ||
            pros_input_submit_key(0x30u, 1u, 611u) != PROS_INPUT_OK ||
            pros_input_read_text(&consumer, text, 1u, &count) != PROS_INPUT_OK ||
            count != 1u || text[0] != (uint32_t)'a' ||
            pros_input_read_text(&consumer, text, 1u, &count) != PROS_INPUT_OK ||
            count != 1u || text[0] != (uint32_t)'b') {
            fputs("native input text consumer output-boundary test failed\n", stderr);
            return 1;
        }
        if (pros_input_read_text(0, text, 1u, &count) != PROS_INPUT_EINVAL ||
            pros_input_read_text(&consumer, text, 0u, &count) != PROS_INPUT_EINVAL ||
            pros_input_read_text(&consumer, text, 1u, 0) != PROS_INPUT_EINVAL) {
            fputs("native input text consumer argument validation failed\n", stderr);
            return 1;
        }
    }

    {
        struct pros_input_text_consumer consumer;
        uint32_t text[4], count = 0u;

        /*
         * Caps Lock is edge-triggered: repeated make events must not toggle
         * it twice. Modifier transitions and printable keys remain FIFO
         * ordered even when a read ends between those transitions.
         */
        pros_input_init();
        pros_input_text_consumer_reset(&consumer);
        if (pros_input_submit_key(0x3Au, 1u, 700u) != PROS_INPUT_OK ||
            pros_input_submit_key(0x3Au, 1u, 701u) != PROS_INPUT_OK ||
            pros_input_submit_key(0x3Au, 0u, 702u) != PROS_INPUT_OK ||
            pros_input_submit_key(0x1Eu, 1u, 703u) != PROS_INPUT_OK ||
            pros_input_read_text(&consumer, text, 1u, &count) != PROS_INPUT_OK ||
            count != 1u || text[0] != (uint32_t)'A' ||
            pros_input_submit_key(0x1Eu, 0u, 704u) != PROS_INPUT_OK ||
            pros_input_submit_key(0x2Au, 1u, 705u) != PROS_INPUT_OK ||
            pros_input_submit_key(0x1Eu, 1u, 706u) != PROS_INPUT_OK ||
            pros_input_read_text(&consumer, text, 1u, &count) != PROS_INPUT_OK ||
            count != 1u || text[0] != (uint32_t)'a') {
            fputs("text consumer Caps Lock edge/modifier ordering failed\\n", stderr);
            return 1;
        }
    }

    {
        struct pros_input_text_consumer consumer;
        uint32_t text[2], count = 0u;

        /* Ctrl+C is emitted as a control code, never as printable 'c'. */
        pros_input_init();
        pros_input_text_consumer_reset(&consumer);
        if (pros_input_submit_key(0x1Du, 1u, 710u) != PROS_INPUT_OK ||
            pros_input_submit_key(0x2Eu, 1u, 711u) != PROS_INPUT_OK ||
            pros_input_read_text(&consumer, text, 2u, &count) != PROS_INPUT_OK ||
            count != 1u || text[0] != 3u) {
            fputs("text consumer Ctrl+C control-code mapping failed\\n", stderr);
            return 1;
        }
    }

    puts("native input decoder/queue tests passed");
    return 0;
}
