#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "window_manager_service.h"
#include "window_manager_input_bridge.h"
#include "desktop_manager.h"
#include "dml_runtime.h"

struct fixture {
    uint32_t frame[64];
    struct pros_wm_service service;
    uint32_t present_calls;
    uint32_t input_calls;
    uint32_t present_fails;
    uint32_t input_fails;
    uint64_t last_client;
    uint64_t last_target;
    int32_t last_x;
    int32_t last_y;
    uint32_t last_input_type;
    uint32_t last_input_flags;
    uint32_t last_input_code;
    uint32_t start_count;
    uint32_t stop_count;
    char start_order[4][PROS_DML_ID_MAX];
    char stop_order[4][PROS_DML_ID_MAX];
};

static int present_frame(const uint32_t *pixels, uint32_t width,
                         uint32_t height, uint32_t pitch_bytes,
                         uint32_t format, void *context)
{
    struct fixture *f = (struct fixture *)context;
    assert(f != 0 && pixels != 0);
    assert(width == 8u && height == 8u);
    assert(pitch_bytes == 32u);
    assert(format == PROS_WM_SERVICE_FORMAT_XRGB8888);
    ++f->present_calls;
    return f->present_fails ? -1 : 0;
}

static int deliver_input(uint64_t authenticated_client,
                         const struct pros_desktop_input_event *event,
                         void *context)
{
    struct fixture *f = (struct fixture *)context;
    assert(f != 0 && event != 0);
    f->last_client = authenticated_client;
    f->last_target = event->target_window;
    f->last_x = event->x;
    f->last_y = event->y;
    f->last_input_type = event->header.type;
    f->last_input_flags = event->input_flags;
    f->last_input_code = event->code;
    ++f->input_calls;
    return f->input_fails ? -1 : 0;
}

static struct pros_desktop_window_request window_request(
    uint32_t type, uint64_t id, int32_t x, int32_t y,
    uint32_t width, uint32_t height)
{
    struct pros_desktop_window_request request = {
        .header = {
            PROSENJIT_DESKTOP_ABI_VERSION,
            sizeof(request),
            type, 0u, 0u, 0u
        },
        .window_id = id,
        .bounds = { x, y, width, height },
        .window_flags = 0u,
        .reserved = 0u
    };
    return request;
}

static struct pros_desktop_input_event input_event(
    uint32_t type, int32_t x, int32_t y, uint32_t flags)
{
    struct pros_desktop_input_event event = {
        .header = {
            PROSENJIT_DESKTOP_ABI_VERSION,
            sizeof(event),
            type, 0u, 0u, 0u
        },
        .timestamp = 1u,
        .target_window = UINT64_MAX,
        .x = x,
        .y = y,
        .code = 0x1Eu,
        .input_flags = flags
    };
    return event;
}

static void test_service_boundary_and_composition(void)
{
    struct fixture f = {0};
    const struct pros_wm_service_ops ops = {
        .present = present_frame,
        .deliver_input = deliver_input
    };
    const uint32_t surface[4] = {
        0x00112233u, 0x00445566u, 0x00778899u, 0x00AABBCCu
    };
    struct pros_desktop_window_request request;
    struct pros_desktop_input_event event;
    struct pros_wm_input_bridge input_bridge;
    uint64_t window_id = UINT64_MAX;

    assert(pros_wm_service_init(&f.service, 8u, 8u, f.frame, 63u,
                                &ops, &f) == PROS_WM_SERVICE_ENOSPC);
    assert(pros_wm_service_init(&f.service, 8u, 8u, f.frame, 64u,
                                &ops, &f) == PROS_WM_SERVICE_OK);
    assert(pros_wm_service_init(&f.service, 8u, 8u, f.frame, 64u,
                                &ops, &f) == PROS_WM_SERVICE_ESTATE);

    request = window_request(PROS_DESKTOP_MSG_WINDOW_CREATE, 0u,
                             1, 1, 2u, 2u);
    /* Reject a truncated request before reading its type-specific fields. */
    assert(pros_wm_service_window_request(&f.service, 41u, &request,
              sizeof(request.header), &window_id) == PROS_WM_SERVICE_EINVAL);
    assert(window_id == 0u);
    assert(pros_wm_service_window_request(&f.service, 41u, &request,
              sizeof(request), 0) == PROS_WM_SERVICE_EINVAL);
    assert(pros_wm_service_window_request(&f.service, 0u, &request,
              sizeof(request), &window_id) == PROS_WM_SERVICE_EPERM);
    assert(pros_wm_service_window_request(&f.service, 41u, &request,
              sizeof(request), &window_id) == PROS_WM_SERVICE_OK);
    assert(window_id != 0u);

    request = window_request(PROS_DESKTOP_MSG_WINDOW_DESTROY, window_id,
                             0, 0, 2u, 2u);
    assert(pros_wm_service_window_request(&f.service, 42u, &request,
              sizeof(request), 0) == PROS_WM_SERVICE_EPERM);
    assert(pros_wm_service_attach_surface(&f.service, 42u, window_id,
              surface, 4u) == PROS_WM_SERVICE_EPERM);
    assert(pros_wm_service_attach_surface(&f.service, 41u, window_id,
              surface, 3u) == PROS_WM_SERVICE_EINVAL);
    assert(pros_wm_service_attach_surface(&f.service, 41u, window_id,
              surface, 4u) == PROS_WM_SERVICE_OK);

    assert(pros_wm_service_present(&f.service, 0x00000007u) ==
           PROS_WM_SERVICE_OK);
    assert(f.present_calls == 1u);
    assert(f.frame[0] == 0x00000007u);
    assert(f.frame[9] == 0x00112233u);
    assert(f.frame[10] == 0x00445566u);
    assert(f.frame[17] == 0x00778899u);
    assert(f.frame[18] == 0x00AABBCCu);

    /* Pointer press captures/focuses the owned window; source storage is intact. */
    event = input_event(PROS_DESKTOP_MSG_INPUT_POINTER, 1, 1,
                        PROS_DESKTOP_INPUT_PRESS);
    assert(pros_wm_service_route_input(&f.service, &event, sizeof(event)) ==
           PROS_WM_SERVICE_OK);
    assert(event.target_window == UINT64_MAX);
    assert(f.input_calls == 1u && f.last_client == 41u &&
           f.last_target == window_id && f.last_x == 0 && f.last_y == 0);

    /* Key events are routed only to the focused window. */
    event = input_event(PROS_DESKTOP_MSG_INPUT_KEY, 0, 0,
                        PROS_DESKTOP_INPUT_PRESS);
    assert(pros_wm_service_route_input(&f.service, &event, sizeof(event)) ==
           PROS_WM_SERVICE_OK);
    assert(f.input_calls == 2u && f.last_client == 41u &&
           f.last_target == window_id && f.last_input_type == PROS_DESKTOP_MSG_INPUT_KEY);

    /* Pointer release is delivered to the active grab, then the grab is cleared. */
    event = input_event(PROS_DESKTOP_MSG_INPUT_POINTER, 7, 7,
                        PROS_DESKTOP_INPUT_RELEASE);
    assert(pros_wm_service_route_input(&f.service, &event, sizeof(event)) ==
           PROS_WM_SERVICE_OK);
    assert(f.input_calls == 3u && f.last_target == window_id &&
           f.last_x == 6 && f.last_y == 6);
    event = input_event(PROS_DESKTOP_MSG_INPUT_POINTER, 1, 1,
                        PROS_DESKTOP_INPUT_RELEASE);
    assert(pros_wm_service_route_input(&f.service, &event, sizeof(event)) ==
           PROS_WM_SERVICE_OK);
    assert(f.input_calls == 3u);

    /* Backend failures are reported, not converted to fake success. */
    f.input_fails = 1u;
    event = input_event(PROS_DESKTOP_MSG_INPUT_KEY, 0, 0,
                        PROS_DESKTOP_INPUT_PRESS);
    assert(pros_wm_service_route_input(&f.service, &event, sizeof(event)) ==
           PROS_WM_SERVICE_EBACKEND);
    f.input_fails = 0u;
    f.present_fails = 1u;
    assert(pros_wm_service_present(&f.service, 0u) ==
           PROS_WM_SERVICE_EBACKEND);
    f.present_fails = 0u;


    /* The existing US-QWERTY keymap is now on the actual WM input path. */
    assert(pros_wm_input_bridge_init(&input_bridge, &f.service) ==
           PROS_WM_INPUT_BRIDGE_OK);
    {
        struct pros_input_event raw;
        uint32_t processed = 0u;

        raw = (struct pros_input_event) {
            PROSENJIT_INPUT_ABI_VERSION, PROS_INPUT_KEY, 10u,
            0x2Au, 0, PROS_INPUT_FLAG_PRESS
        };
        assert(pros_wm_input_bridge_process_batch(
            &input_bridge, &raw, 1u, &processed) == PROS_WM_INPUT_BRIDGE_OK);
        assert(processed == 1u &&
               f.last_input_code == (PROS_WM_INPUT_RAW_KEY_FLAG | 0x2Au));

        raw.timestamp++;
        raw.value0 = 0x1Eu;
        assert(pros_wm_input_bridge_process_batch(
            &input_bridge, &raw, 1u, &processed) == PROS_WM_INPUT_BRIDGE_OK);
        assert(processed == 1u && f.last_input_code == 'A');

        raw.timestamp++;
        raw.flags = PROS_INPUT_FLAG_RELEASE;
        assert(pros_wm_input_bridge_process_batch(
            &input_bridge, &raw, 1u, &processed) == PROS_WM_INPUT_BRIDGE_OK);
        assert(processed == 1u && f.last_input_code == 'A');

        raw.timestamp++;
        raw.value0 = 0x2Au;
        assert(pros_wm_input_bridge_process_batch(
            &input_bridge, &raw, 1u, &processed) == PROS_WM_INPUT_BRIDGE_OK);
        assert(processed == 1u &&
               f.last_input_code == (PROS_WM_INPUT_RAW_KEY_FLAG | 0x2Au));

        /* A failed downstream delivery consumes the stateful raw record once. */
        raw.timestamp++;
        raw.value0 = 0x30u;
        raw.flags = PROS_INPUT_FLAG_PRESS;
        f.input_fails = 1u;
        assert(pros_wm_input_bridge_process_batch(
            &input_bridge, &raw, 1u, &processed) ==
               PROS_WM_INPUT_BRIDGE_EBACKEND);
        assert(processed == 1u && input_bridge.delivery_failures == 1u);
        f.input_fails = 0u;
        raw.timestamp++;
        raw.flags = PROS_INPUT_FLAG_RELEASE;
        assert(pros_wm_input_bridge_process_batch(
            &input_bridge, &raw, 1u, &processed) == PROS_WM_INPUT_BRIDGE_OK);
        assert(processed == 1u && f.last_input_code == 'b');

        /* Kernel pointer button levels become desktop press/release edges. */
        raw = (struct pros_input_event) {
            PROSENJIT_INPUT_ABI_VERSION, PROS_INPUT_POINTER, 20u,
            -6, -6,
            PROS_INPUT_FLAG_RELATIVE | PROS_INPUT_FLAG_BUTTON1
        };
        assert(pros_wm_input_bridge_process_batch(
            &input_bridge, &raw, 1u, &processed) == PROS_WM_INPUT_BRIDGE_OK);
        assert(processed == 1u && f.last_client == 41u &&
               f.last_target == window_id && f.last_x == 0 && f.last_y == 0 &&
               f.last_input_flags ==
                   (PROS_DESKTOP_INPUT_RELATIVE | PROS_DESKTOP_INPUT_PRESS) &&
               f.last_input_code == PROS_INPUT_FLAG_BUTTON1);

        raw.timestamp++;
        raw.value0 = 0;
        raw.value1 = 0;
        raw.flags = PROS_INPUT_FLAG_RELATIVE;
        assert(pros_wm_input_bridge_process_batch(
            &input_bridge, &raw, 1u, &processed) == PROS_WM_INPUT_BRIDGE_OK);
        assert(processed == 1u &&
               f.last_input_flags ==
                   (PROS_DESKTOP_INPUT_RELATIVE | PROS_DESKTOP_INPUT_RELEASE));

        raw.value0 = -1;
        raw.flags = PROS_INPUT_FLAG_PRESS;
        assert(pros_wm_input_bridge_process_batch(
            &input_bridge, &raw, 1u, &processed) ==
               PROS_WM_INPUT_BRIDGE_EINVAL);
        assert(processed == 0u);
        assert(input_bridge.delivery_failures == 1u);
    }

    pros_wm_service_client_gone(&f.service, 41u);
    assert(f.service.manager.count == 0u);
    assert(f.service.manager.surface_pixels == 0u);
    assert(pros_wm_service_present(&f.service, 0x00000009u) ==
           PROS_WM_SERVICE_OK);
    assert(f.frame[9] == 0x00000009u);
    assert(pros_wm_service_shutdown(&f.service) == PROS_WM_SERVICE_OK);
    assert(pros_wm_service_present(&f.service, 0u) == PROS_WM_SERVICE_EINVAL);
}

static void manifest_init(struct pros_dml_manifest *manifest, const char *id,
                          const char *entry)
{
    memset(manifest, 0, sizeof(*manifest));
    manifest->struct_size = sizeof(*manifest);
    manifest->abi_version = PROS_DML_ABI_VERSION;
    manifest->version_major = 1u;
    strcpy(manifest->id, id);
    strcpy(manifest->entry_point, entry);
}

static int dml_start(const struct pros_dml_manifest *manifest,
                     uint64_t *process_handle, void *context)
{
    struct fixture *f = (struct fixture *)context;
    const struct pros_wm_service_ops ops = {
        .present = present_frame,
        .deliver_input = deliver_input
    };
    assert(f != 0 && manifest != 0 && process_handle != 0);
    assert(f->start_count < 4u);
    strcpy(f->start_order[f->start_count++], manifest->id);

    if (strcmp(manifest->id, "display-service") == 0) {
        if (pros_wm_service_init(&f->service, 8u, 8u, f->frame, 64u,
                                 &ops, f) != PROS_WM_SERVICE_OK)
            return -1;
        *process_handle = 0xD15u;
        return 0;
    }
    if (strcmp(manifest->id, "xfce-session") == 0) {
        if (f->service.magic != PROS_WM_SERVICE_MAGIC)
            return -1;
        *process_handle = 0x0FCEu;
        return 0;
    }
    return -1;
}

static int dml_stop(const struct pros_dml_manifest *manifest,
                    uint64_t process_handle, void *context)
{
    struct fixture *f = (struct fixture *)context;
    assert(f != 0 && manifest != 0);
    assert(f->stop_count < 4u);
    strcpy(f->stop_order[f->stop_count++], manifest->id);

    if (strcmp(manifest->id, "xfce-session") == 0)
        return process_handle == 0x0FCEu ? 0 : -1;
    if (strcmp(manifest->id, "display-service") == 0) {
        if (process_handle != 0xD15u)
            return -1;
        return pros_wm_service_shutdown(&f->service) == PROS_WM_SERVICE_OK
            ? 0 : -1;
    }
    return -1;
}

static void test_dml_session_owns_display_service_lifecycle(void)
{
    struct fixture f = {0};
    struct pros_dml_manager manager = {0};
    struct pros_dml_runtime runtime = {0};
    struct pros_dml_manifest display;
    struct pros_dml_manifest desktop;
    const struct pros_dml_runtime_ops ops = {
        .start = dml_start,
        .stop = dml_stop
    };
    const char *active = 0;
    struct pros_dml_session_ref session_ref;

    manifest_init(&display, "display-service", "services/display");
    manifest_init(&desktop, "xfce-session", "sessions/xfce");
    desktop.dependency_count = 1u;
    strcpy(desktop.dependencies[0], "display-service");

    assert(pros_dml_init(&manager, 0u) == PROS_DML_OK);
    assert(pros_dml_register(&manager, &display) == PROS_DML_OK);
    assert(pros_dml_register(&manager, &desktop) == PROS_DML_OK);
    assert(pros_dml_runtime_init(&runtime, &manager, &ops, &f) == PROS_DML_OK);
    assert(pros_dml_runtime_start(&runtime, "xfce-session") == PROS_DML_OK);
    assert(f.start_count == 2u);
    assert(strcmp(f.start_order[0], "display-service") == 0);
    assert(strcmp(f.start_order[1], "xfce-session") == 0);
    assert(f.service.magic == PROS_WM_SERVICE_MAGIC);
    assert(pros_dml_runtime_active(&runtime, &active) == PROS_DML_OK);
    assert(strcmp(active, "xfce-session") == 0);
    assert(pros_dml_runtime_get_session_ref(&runtime, &session_ref) == PROS_DML_OK);
    assert(pros_dml_runtime_validate_session_ref(&runtime, &session_ref) ==
           PROS_DML_OK);

    assert(pros_dml_runtime_stop(&runtime) == PROS_DML_OK);
    assert(f.stop_count == 2u);
    assert(strcmp(f.stop_order[0], "xfce-session") == 0);
    assert(strcmp(f.stop_order[1], "display-service") == 0);
    assert(f.service.magic == 0u);
    assert(pros_dml_runtime_validate_session_ref(&runtime, &session_ref) ==
           PROS_DML_ESTALE);
}

int main(void)
{
    test_service_boundary_and_composition();
    test_dml_session_owns_display_service_lifecycle();
    puts("window manager service + DML integration tests: PASS");
    return 0;
}
