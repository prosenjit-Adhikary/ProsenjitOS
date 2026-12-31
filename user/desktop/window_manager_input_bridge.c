#include "window_manager_input_bridge.h"

static void count_delivery_failure(struct pros_wm_input_bridge *bridge)
{
    if (bridge->delivery_failures != UINT32_MAX)
        ++bridge->delivery_failures;
}

static int route_desktop_event(
    struct pros_wm_input_bridge *bridge,
    uint32_t type,
    uint64_t timestamp,
    int32_t x,
    int32_t y,
    uint32_t code,
    uint32_t flags)
{
    struct pros_desktop_input_event event = {
        .header = {
            PROSENJIT_DESKTOP_ABI_VERSION,
            sizeof(event),
            type,
            0u,
            0u,
            0u
        },
        .timestamp = timestamp,
        .target_window = 0u,
        .x = x,
        .y = y,
        .code = code,
        .input_flags = flags
    };
    int rc = pros_wm_service_route_input(
        bridge->service, &event, sizeof(event));
    if (rc == PROS_WM_SERVICE_EBACKEND) {
        count_delivery_failure(bridge);
        return PROS_WM_INPUT_BRIDGE_EBACKEND;
    }
    return rc == PROS_WM_SERVICE_OK
        ? PROS_WM_INPUT_BRIDGE_OK : PROS_WM_INPUT_BRIDGE_EINVAL;
}

static int process_key(
    struct pros_wm_input_bridge *bridge,
    const struct pros_input_event *input)
{
    uint32_t raw;
    uint32_t edge;
    uint32_t translated;
    uint32_t output_code;

    if (input->flags != PROS_INPUT_FLAG_PRESS &&
        input->flags != PROS_INPUT_FLAG_RELEASE)
        return PROS_WM_INPUT_BRIDGE_EINVAL;
    if (input->value0 < 0 || (uint32_t)input->value0 > 0x1FFu)
        return PROS_WM_INPUT_BRIDGE_EINVAL;

    raw = (uint32_t)input->value0;
    if ((raw & 0x80u) != 0u || (raw & 0x7Fu) == 0u)
        return PROS_WM_INPUT_BRIDGE_EINVAL;
    edge = input->flags;

    translated = pros_keymap_translate(&bridge->keymap, input);
    if (edge == PROS_INPUT_FLAG_PRESS) {
        output_code = translated != 0u
            ? translated : (PROS_WM_INPUT_RAW_KEY_FLAG | raw);
        bridge->translated_key[raw] = output_code;
    } else {
        output_code = bridge->translated_key[raw];
        if (output_code == 0u)
            output_code = PROS_WM_INPUT_RAW_KEY_FLAG | raw;
        bridge->translated_key[raw] = 0u;
    }

    return route_desktop_event(
        bridge, PROS_DESKTOP_MSG_INPUT_KEY, input->timestamp,
        0, 0, output_code,
        edge == PROS_INPUT_FLAG_PRESS
            ? PROS_DESKTOP_INPUT_PRESS : PROS_DESKTOP_INPUT_RELEASE);
}

static int process_pointer(
    struct pros_wm_input_bridge *bridge,
    const struct pros_input_event *input)
{
    const uint32_t allowed = PROS_INPUT_FLAG_RELATIVE |
        PROS_INPUT_FLAG_BUTTON1 | PROS_INPUT_FLAG_BUTTON2 |
        PROS_INPUT_FLAG_BUTTON3;
    const uint32_t button_bits = PROS_INPUT_FLAG_BUTTON1 |
        PROS_INPUT_FLAG_BUTTON2 | PROS_INPUT_FLAG_BUTTON3;
    uint32_t current_buttons;
    uint32_t changed;
    uint32_t relative;
    uint32_t first = 1u;

    if ((input->flags & ~allowed) != 0u)
        return PROS_WM_INPUT_BRIDGE_EINVAL;

    current_buttons = input->flags & button_bits;
    changed = current_buttons ^ bridge->pointer_buttons;
    relative = input->flags & PROS_INPUT_FLAG_RELATIVE;

    /*
     * The kernel pointer ABI reports button levels. Convert each level change
     * into the desktop ABI's edge event; send displacement only once when a
     * single raw record changes multiple buttons.
     */
    bridge->pointer_buttons = current_buttons;
    if (changed == 0u) {
        return route_desktop_event(
            bridge, PROS_DESKTOP_MSG_INPUT_POINTER, input->timestamp,
            input->value0, input->value1, current_buttons,
            relative ? PROS_DESKTOP_INPUT_RELATIVE : 0u);
    }

    static const uint32_t button_order[3] = {
        PROS_INPUT_FLAG_BUTTON1,
        PROS_INPUT_FLAG_BUTTON2,
        PROS_INPUT_FLAG_BUTTON3
    };
    for (uint32_t i = 0u; i < 3u; ++i) {
        uint32_t button = button_order[i];
        uint32_t event_flags;
        int32_t x, y;
        int rc;

        if ((changed & button) == 0u)
            continue;

        event_flags = relative ? PROS_DESKTOP_INPUT_RELATIVE : 0u;
        if ((current_buttons & button) != 0u)
            event_flags |= PROS_DESKTOP_INPUT_PRESS;
        else
            event_flags |= PROS_DESKTOP_INPUT_RELEASE;

        x = input->value0;
        y = input->value1;
        if (relative && !first) {
            x = 0;
            y = 0;
        }
        first = 0u;
        rc = route_desktop_event(
            bridge, PROS_DESKTOP_MSG_INPUT_POINTER, input->timestamp,
            x, y, button, event_flags);
        if (rc != PROS_WM_INPUT_BRIDGE_OK)
            return rc;
    }
    return PROS_WM_INPUT_BRIDGE_OK;
}

int pros_wm_input_bridge_init(
    struct pros_wm_input_bridge *bridge,
    struct pros_wm_service *service)
{
    if (!bridge || !service ||
        service->magic != PROS_WM_SERVICE_MAGIC ||
        service->ops.present == 0 ||
        service->ops.deliver_input == 0)
        return PROS_WM_INPUT_BRIDGE_EINVAL;

    *bridge = (struct pros_wm_input_bridge){0};
    bridge->service = service;
    pros_keymap_reset(&bridge->keymap);
    bridge->magic = PROS_WM_INPUT_BRIDGE_MAGIC;
    return PROS_WM_INPUT_BRIDGE_OK;
}

void pros_wm_input_bridge_reset(struct pros_wm_input_bridge *bridge)
{
    if (!bridge || bridge->magic != PROS_WM_INPUT_BRIDGE_MAGIC)
        return;
    bridge->pointer_buttons = 0u;
    bridge->delivery_failures = 0u;
    for (uint32_t i = 0u; i < 512u; ++i)
        bridge->translated_key[i] = 0u;
    pros_keymap_reset(&bridge->keymap);
}

int pros_wm_input_bridge_process_batch(
    struct pros_wm_input_bridge *bridge,
    const struct pros_input_event *events,
    uint32_t count,
    uint32_t *processed_out)
{
    if (processed_out)
        *processed_out = 0u;
    if (!processed_out || !bridge ||
        bridge->magic != PROS_WM_INPUT_BRIDGE_MAGIC ||
        !bridge->service ||
        bridge->service->magic != PROS_WM_SERVICE_MAGIC ||
        (count != 0u && !events) ||
        count > PROS_WM_INPUT_BRIDGE_MAX_BATCH)
        return PROS_WM_INPUT_BRIDGE_EINVAL;

    for (uint32_t i = 0u; i < count; ++i) {
        const struct pros_input_event *input = &events[i];
        int rc;

        if (input->version != PROSENJIT_INPUT_ABI_VERSION)
            return PROS_WM_INPUT_BRIDGE_EINVAL;
        if (input->type == PROS_INPUT_KEY)
            rc = process_key(bridge, input);
        else if (input->type == PROS_INPUT_POINTER)
            rc = process_pointer(bridge, input);
        else
            return PROS_WM_INPUT_BRIDGE_EINVAL;

        /*
         * A delivery error occurs after the bridge has advanced key/button
         * state and the window manager may have updated pointer/focus/grab.
         * Count that input record as consumed; retrying it would duplicate a
         * relative pointer delta. The caller retains only later raw records.
         */
        if (rc == PROS_WM_INPUT_BRIDGE_EBACKEND) {
            *processed_out = i + 1u;
            return rc;
        }
        if (rc != PROS_WM_INPUT_BRIDGE_OK)
            return rc;
        *processed_out = i + 1u;
    }
    return PROS_WM_INPUT_BRIDGE_OK;
}
