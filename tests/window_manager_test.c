#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "window_manager.h"

static struct pros_wm wm;
static uint32_t dummy_surface;

static int req(uint64_t client, uint32_t type, uint64_t id, int32_t x,
               int32_t y, uint32_t w, uint32_t h, uint64_t *out)
{
    struct pros_desktop_window_request r = {
        .header = { PROSENJIT_DESKTOP_ABI_VERSION, sizeof(r), type, 0, 0, 0 },
        .window_id = id, .bounds = { x, y, w, h } };
    return pros_wm_request(&wm, client, &r, sizeof(r), out);
}

static struct pros_desktop_input_event ev(uint32_t type, int32_t x, int32_t y,
                                          uint32_t flags)
{
    struct pros_desktop_input_event e = {
        .header = { PROSENJIT_DESKTOP_ABI_VERSION, sizeof(e), type, 0, 0, 0 },
        .x = x, .y = y, .input_flags = flags };
    return e;
}

static void test_normal_window_lifecycle(void)
{
    uint64_t a = 0u, b = 0u, c = 0u, extra = 0u;
    uint32_t frame[64], red[16], blue[16];
    for (int i = 0; i < 16; ++i) {
        red[i] = 0xFF0000u;
        blue[i] = 0x0000FFu;
    }

    assert(pros_wm_init(&wm, 16384u, 16384u) == PROS_WM_ENOSPC);
    assert(pros_wm_init(&wm, 8u, 8u) == PROS_WM_OK);
    assert(req(1u, PROS_DESKTOP_MSG_WINDOW_CREATE, 0u, 0, 0, 16384u, 2049u,
               &a) == PROS_WM_ENOSPC);
    assert(a == 0u);
    assert(req(1u, PROS_DESKTOP_MSG_WINDOW_CREATE, 0u, -2, -2, 4u, 4u,
               &a) == PROS_WM_OK);
    assert(req(2u, PROS_DESKTOP_MSG_WINDOW_CREATE, 0u, 1, 1, 4u, 4u,
               &b) == PROS_WM_OK);

    /* Ownership checks use a real foreign window and do not leak its ID. */
    assert(req(2u, PROS_DESKTOP_MSG_WINDOW_DESTROY, a, 0, 0, 4u, 4u,
               0) == PROS_WM_EPERM);
    assert(req(2u, PROS_DESKTOP_MSG_WINDOW_FOCUS, a, 0, 0, 4u, 4u,
               0) == PROS_WM_EPERM);
    assert(pros_wm_attach_surface(&wm, 2u, a, blue, 16u) == PROS_WM_EPERM);
    assert(pros_wm_attach_surface(&wm, 0u, b, blue, 16u) == PROS_WM_EINVAL);
    assert(pros_wm_attach_surface(&wm, 1u, a, red, 15u) == PROS_WM_EINVAL);
    assert(pros_wm_attach_surface(&wm, 1u, a, red, 16u) == PROS_WM_OK);
    assert(pros_wm_attach_surface(&wm, 2u, b, blue, 16u) == PROS_WM_OK);
    assert(wm.surface_pixels == 32u);

    /* Clipping and z-order. */
    assert(pros_wm_compose(&wm, frame, 63u, 0u) == PROS_WM_EINVAL);
    assert(pros_wm_compose(&wm, frame, 64u, 7u) == PROS_WM_OK);
    assert(frame[0] == 0xFF0000u && frame[9] == 0x0000FFu && frame[63] == 7u);

    /* No focus means no keyboard delivery; stale output IDs are cleared. */
    struct pros_desktop_input_event e =
        ev(PROS_DESKTOP_MSG_INPUT_KEY, 0, 0, PROS_DESKTOP_INPUT_PRESS);
    e.target_window = UINT64_MAX;
    assert(pros_wm_route_input(&wm, &e) == 0u && e.target_window == 0u);

    /* A click focuses a; another client cannot focus its own b over it. */
    e = ev(PROS_DESKTOP_MSG_INPUT_POINTER, 0, 0, PROS_DESKTOP_INPUT_PRESS);
    assert(pros_wm_route_input(&wm, &e) == 1u && e.target_window == a &&
           e.x == 2 && e.y == 2);
    assert(req(2u, PROS_DESKTOP_MSG_WINDOW_FOCUS, b, 0, 0, 4u, 4u,
               0) == PROS_WM_EPERM);

    /* Drag remains captured even after leaving the window; release ends grab. */
    e = ev(PROS_DESKTOP_MSG_INPUT_POINTER, 4, 4, 0u);
    assert(pros_wm_route_input(&wm, &e) == 1u && e.target_window == a);
    e = ev(PROS_DESKTOP_MSG_INPUT_POINTER, 7, 7, PROS_DESKTOP_INPUT_RELEASE);
    assert(pros_wm_route_input(&wm, &e) == 1u && e.target_window == a);
    assert(wm.grab == 0u);

    /* A release without a matching grab must not reach the hit-tested client. */
    e = ev(PROS_DESKTOP_MSG_INPUT_POINTER, 2, 2, PROS_DESKTOP_INPUT_RELEASE);
    e.target_window = UINT64_MAX;
    assert(pros_wm_route_input(&wm, &e) == 0u && e.target_window == 0u);

    /* A client may change focus among its windows only while it owns focus. */
    assert(req(1u, PROS_DESKTOP_MSG_WINDOW_CREATE, 0u, 5, 5, 1u, 1u,
               &c) == PROS_WM_OK);
    assert(req(1u, PROS_DESKTOP_MSG_WINDOW_FOCUS, c, 0, 0, 1u, 1u,
               0) == PROS_WM_OK);
    e = ev(PROS_DESKTOP_MSG_INPUT_KEY, 0, 0, PROS_DESKTOP_INPUT_PRESS);
    assert(pros_wm_route_input(&wm, &e) == 1u && e.target_window == c);
    assert(req(2u, PROS_DESKTOP_MSG_WINDOW_FOCUS, b, 0, 0, 4u, 4u,
               0) == PROS_WM_EPERM);

    /* Invalid input and no-recipient paths do not preserve caller-supplied IDs. */
    e = ev(0u, 0, 0, 0u);
    e.target_window = UINT64_MAX;
    assert(pros_wm_route_input(&wm, &e) == 0u && e.target_window == 0u);

    /* Resize drops the old surface and releases its accounting. */
    assert(req(1u, PROS_DESKTOP_MSG_WINDOW_RESIZE, a, 0, 0, 8u, 8u,
               0) == PROS_WM_OK);
    assert(wm.surface_pixels == 16u);
    assert(pros_wm_compose(&wm, frame, 64u, 7u) == PROS_WM_OK && frame[0] == 7u);
    assert(pros_wm_attach_surface(&wm, 1u, a, red, 64u) == PROS_WM_OK);
    assert(wm.surface_pixels == 80u);

    /* Corrupt order data is rejected before indexing a slot. */
    uint8_t saved_order = wm.order[0];
    wm.order[0] = UINT8_MAX;
    assert(pros_wm_compose(&wm, frame, 64u, 0u) == PROS_WM_EINVAL);
    wm.order[0] = saved_order;

    /* A vanished client's focus, grab, windows, and surfaces are all retired. */
    pros_wm_client_gone(&wm, 1u);
    e = ev(PROS_DESKTOP_MSG_INPUT_KEY, 0, 0, PROS_DESKTOP_INPUT_PRESS);
    assert(wm.count == 1u && wm.surface_pixels == 16u &&
           pros_wm_route_input(&wm, &e) == 0u);

    /* Per-client window quota remains enforced. */
    for (uint32_t i = 1u; i < PROS_WM_MAX_PER_CLIENT; ++i)
        assert(req(2u, PROS_DESKTOP_MSG_WINDOW_CREATE, 0u, 0, 0, 1u, 1u,
                   &extra) == PROS_WM_OK);
    extra = UINT64_MAX;
    assert(req(2u, PROS_DESKTOP_MSG_WINDOW_CREATE, 0u, 0, 0, 1u, 1u,
               &extra) == PROS_WM_ENOSPC);
    assert(extra == 0u);
}

static void test_surface_budgets(void)
{
    const uint32_t side = 4096u;
    const uint64_t large = (uint64_t)side * side;
    uint64_t a1, a2, a3, b1, b2, c1;

    assert(pros_wm_init(&wm, side, side) == PROS_WM_OK);
    assert(req(10u, PROS_DESKTOP_MSG_WINDOW_CREATE, 0u, 0, 0, side, side,
               &a1) == PROS_WM_OK);
    assert(req(10u, PROS_DESKTOP_MSG_WINDOW_CREATE, 0u, 0, 0, side, side,
               &a2) == PROS_WM_OK);
    assert(req(10u, PROS_DESKTOP_MSG_WINDOW_CREATE, 0u, 0, 0, 1u, 1u,
               &a3) == PROS_WM_OK);
    /* The pointer is never dereferenced in this accounting-only test. */
    assert(pros_wm_attach_surface(&wm, 10u, a1, &dummy_surface, large) == PROS_WM_OK);
    assert(pros_wm_attach_surface(&wm, 10u, a2, &dummy_surface, large) == PROS_WM_OK);
    assert(pros_wm_attach_surface(&wm, 10u, a3, &dummy_surface, 1u) == PROS_WM_ENOSPC);
    assert(wm.surface_pixels == PROS_WM_MAX_CLIENT_SURFACE_PIXELS);

    assert(req(11u, PROS_DESKTOP_MSG_WINDOW_CREATE, 0u, 0, 0, side, side,
               &b1) == PROS_WM_OK);
    assert(req(11u, PROS_DESKTOP_MSG_WINDOW_CREATE, 0u, 0, 0, side, side,
               &b2) == PROS_WM_OK);
    assert(pros_wm_attach_surface(&wm, 11u, b1, &dummy_surface, large) == PROS_WM_OK);
    assert(pros_wm_attach_surface(&wm, 11u, b2, &dummy_surface, large) == PROS_WM_OK);
    assert(wm.surface_pixels == PROS_WM_MAX_TOTAL_SURFACE_PIXELS);

    assert(req(12u, PROS_DESKTOP_MSG_WINDOW_CREATE, 0u, 0, 0, 1u, 1u,
               &c1) == PROS_WM_OK);
    assert(pros_wm_attach_surface(&wm, 12u, c1, &dummy_surface, 1u) == PROS_WM_ENOSPC);

    /* Resizing one large surface detaches it and makes budget available. */
    assert(req(10u, PROS_DESKTOP_MSG_WINDOW_RESIZE, a1, 0, 0, 1u, 1u,
               0) == PROS_WM_OK);
    assert(wm.surface_pixels == PROS_WM_MAX_TOTAL_SURFACE_PIXELS - large);
    assert(pros_wm_attach_surface(&wm, 12u, c1, &dummy_surface, 1u) == PROS_WM_OK);
    assert(wm.surface_pixels == PROS_WM_MAX_TOTAL_SURFACE_PIXELS - large + 1u);
}

int main(void)
{
    test_normal_window_lifecycle();
    test_surface_budgets();
    puts("window manager tests: PASS");
    return 0;
}
