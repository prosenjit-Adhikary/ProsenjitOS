#include "window_manager.h"

static uint64_t rect_pixels(const struct pros_desktop_rect *bounds)
{
    return (uint64_t)bounds->width * (uint64_t)bounds->height;
}

static int find(const struct pros_wm *wm, uint64_t id)
{
    if (id == 0u) return -1;
    for (uint32_t i = 0; i < wm->count; ++i)
        if (wm->slot[wm->order[i]].id == id) return (int)i;
    return -1;
}

/* Validate public state before using indexes, lengths, or surface accounting. */
static int manager_valid(const struct pros_wm *wm)
{
    uint64_t surface_total = 0u;
    uint64_t max_id = 0u;
    uint64_t seen_slots = 0u;

    if (!wm || !wm->width || !wm->height ||
        wm->width > PROS_DESKTOP_MAX_DIMENSION ||
        wm->height > PROS_DESKTOP_MAX_DIMENSION ||
        (uint64_t)wm->width * wm->height > PROS_WM_MAX_FRAME_PIXELS ||
        wm->count > PROS_WM_MAX_WINDOWS || wm->next_id == 0u ||
        wm->pointer_x < 0 || wm->pointer_y < 0 ||
        (uint32_t)wm->pointer_x >= wm->width ||
        (uint32_t)wm->pointer_y >= wm->height)
        return 0;

    for (uint32_t i = 0; i < wm->count; ++i) {
        uint32_t slot = wm->order[i];
        const struct pros_wm_window *w;
        uint64_t area;

        if (slot >= PROS_WM_MAX_WINDOWS ||
            (seen_slots & (UINT64_C(1) << slot)) != 0u)
            return 0;
        seen_slots |= UINT64_C(1) << slot;
        w = &wm->slot[slot];
        if (!w->id || !w->client || w->id >= wm->next_id ||
            !pros_desktop_rect_valid(&w->bounds))
            return 0;
        for (uint32_t j = 0; j < i; ++j)
            if (wm->slot[wm->order[j]].id == w->id) return 0;
        if (w->id > max_id) max_id = w->id;

        area = rect_pixels(&w->bounds);
        if (area > PROS_WM_MAX_WINDOW_SURFACE_PIXELS ||
            (w->pixels == 0 && w->surface_pixels != 0u) ||
            (w->pixels != 0 && w->surface_pixels != area))
            return 0;
        if (w->surface_pixels >
            PROS_WM_MAX_TOTAL_SURFACE_PIXELS - surface_total)
            return 0;
        surface_total += w->surface_pixels;
    }
    if (surface_total != wm->surface_pixels ||
        surface_total > PROS_WM_MAX_TOTAL_SURFACE_PIXELS ||
        (max_id != 0u && wm->next_id <= max_id))
        return 0;

    /* Every unused slot must be clean; create() relies on finding one. */
    for (uint32_t slot = 0; slot < PROS_WM_MAX_WINDOWS; ++slot) {
        if ((seen_slots & (UINT64_C(1) << slot)) == 0u &&
            (wm->slot[slot].id != 0u || wm->slot[slot].client != 0u ||
             wm->slot[slot].pixels != 0 ||
             wm->slot[slot].surface_pixels != 0u))
            return 0;
    }

    /* Enforce the per-client aggregate even when inspecting existing state. */
    for (uint32_t i = 0; i < wm->count; ++i) {
        const struct pros_wm_window *w = &wm->slot[wm->order[i]];
        uint64_t client_total = 0u;
        for (uint32_t j = 0; j < wm->count; ++j) {
            const struct pros_wm_window *other = &wm->slot[wm->order[j]];
            if (other->client == w->client) {
                if (other->surface_pixels >
                    PROS_WM_MAX_CLIENT_SURFACE_PIXELS - client_total)
                    return 0;
                client_total += other->surface_pixels;
            }
        }
    }
    if ((wm->focus != 0u && find(wm, wm->focus) < 0) ||
        (wm->grab != 0u && find(wm, wm->grab) < 0))
        return 0;
    return 1;
}

static void raise_window(struct pros_wm *wm, uint32_t at)
{
    uint8_t slot = wm->order[at];
    for (; at + 1u < wm->count; ++at)
        wm->order[at] = wm->order[at + 1u];
    wm->order[at] = slot;
    wm->focus = wm->slot[slot].id;
}

static void detach_surface(struct pros_wm *wm, struct pros_wm_window *window)
{
    if (window->surface_pixels <= wm->surface_pixels)
        wm->surface_pixels -= window->surface_pixels;
    else
        wm->surface_pixels = 0u;
    window->surface_pixels = 0u;
    window->pixels = 0;
}

static void remove_at(struct pros_wm *wm, uint32_t at)
{
    struct pros_wm_window *window = &wm->slot[wm->order[at]];
    if (wm->grab == window->id) wm->grab = 0u;
    /* Focus is never handed on silently: keys must not reach another app. */
    if (wm->focus == window->id) wm->focus = 0u;
    detach_surface(wm, window);
    window->id = 0u;
    window->client = 0u;
    window->bounds = (struct pros_desktop_rect){0};
    for (; at + 1u < wm->count; ++at)
        wm->order[at] = wm->order[at + 1u];
    --wm->count;
}

int pros_wm_init(struct pros_wm *wm, uint32_t width, uint32_t height)
{
    if (!wm || !width || !height ||
        width > PROS_DESKTOP_MAX_DIMENSION ||
        height > PROS_DESKTOP_MAX_DIMENSION)
        return PROS_WM_EINVAL;
    if ((uint64_t)width * height > PROS_WM_MAX_FRAME_PIXELS)
        return PROS_WM_ENOSPC;

    for (uint32_t i = 0; i < PROS_WM_MAX_WINDOWS; ++i) {
        wm->slot[i] = (struct pros_wm_window){0};
        wm->order[i] = 0u;
    }
    wm->count = 0u;
    wm->width = width;
    wm->height = height;
    wm->pointer_x = wm->pointer_y = 0;
    wm->next_id = 1u;
    wm->focus = wm->grab = 0u;
    wm->surface_pixels = 0u;
    return PROS_WM_OK;
}

static int create(struct pros_wm *wm, uint64_t client,
                  const struct pros_desktop_rect *bounds, uint64_t *created)
{
    uint32_t mine = 0u;
    uint32_t slot = 0u;

    if (rect_pixels(bounds) > PROS_WM_MAX_WINDOW_SURFACE_PIXELS)
        return PROS_WM_ENOSPC;
    for (uint32_t i = 0; i < wm->count; ++i)
        mine += wm->slot[wm->order[i]].client == client;
    if (mine >= PROS_WM_MAX_PER_CLIENT ||
        wm->count >= PROS_WM_MAX_WINDOWS || wm->next_id == UINT64_MAX)
        return PROS_WM_ENOSPC;
    while (slot < PROS_WM_MAX_WINDOWS && wm->slot[slot].id != 0u)
        ++slot;
    if (slot >= PROS_WM_MAX_WINDOWS) return PROS_WM_ENOSPC;

    wm->slot[slot].id = wm->next_id++;
    wm->slot[slot].client = client;
    wm->slot[slot].bounds = *bounds;
    wm->slot[slot].pixels = 0;
    wm->slot[slot].surface_pixels = 0u;
    /* A new window goes on top but does not steal keyboard focus. */
    wm->order[wm->count++] = (uint8_t)slot;
    *created = wm->slot[slot].id;
    return PROS_WM_OK;
}

int pros_wm_request(struct pros_wm *wm, uint64_t client,
                    const struct pros_desktop_window_request *request,
                    uint64_t received_bytes, uint64_t *created_id)
{
    if (created_id) *created_id = 0u;
    if (!manager_valid(wm) || !client ||
        !pros_desktop_window_request_valid(request, received_bytes))
        return PROS_WM_EINVAL;
    if (request->header.type == PROS_DESKTOP_MSG_WINDOW_CREATE)
        return created_id ? create(wm, client, &request->bounds, created_id)
                          : PROS_WM_EINVAL;

    int at = find(wm, request->window_id);
    /* Same answer for "missing" and "not yours": no ID probing. */
    if (at < 0 || wm->slot[wm->order[at]].client != client)
        return PROS_WM_EPERM;
    struct pros_wm_window *window = &wm->slot[wm->order[at]];
    struct pros_desktop_rect next = window->bounds;

    switch (request->header.type) {
    case PROS_DESKTOP_MSG_WINDOW_DESTROY:
        remove_at(wm, (uint32_t)at);
        return PROS_WM_OK;
    case PROS_DESKTOP_MSG_WINDOW_MOVE:
        next.x = request->bounds.x;
        next.y = request->bounds.y;
        break;
    case PROS_DESKTOP_MSG_WINDOW_RESIZE:
        next.width = request->bounds.width;
        next.height = request->bounds.height;
        if (rect_pixels(&next) > PROS_WM_MAX_WINDOW_SURFACE_PIXELS)
            return PROS_WM_ENOSPC;
        break;
    case PROS_DESKTOP_MSG_WINDOW_FOCUS: {
        /* An app may move focus among its own windows only while it owns focus. */
        int focused = find(wm, wm->focus);
        if (focused < 0 ||
            wm->slot[wm->order[focused]].client != client)
            return PROS_WM_EPERM;
        raise_window(wm, (uint32_t)at);
        return PROS_WM_OK;
    }
    default:
        return PROS_WM_EINVAL;
    }
    if (!pros_desktop_rect_valid(&next)) return PROS_WM_EINVAL;
    if (next.width != window->bounds.width ||
        next.height != window->bounds.height)
        detach_surface(wm, window);
    window->bounds = next;
    return PROS_WM_OK;
}

int pros_wm_attach_surface(struct pros_wm *wm, uint64_t client, uint64_t id,
                           const uint32_t *pixels, uint64_t pixel_count)
{
    if (!manager_valid(wm) || !client || !pixels)
        return PROS_WM_EINVAL;
    int at = find(wm, id);
    if (at < 0 || wm->slot[wm->order[at]].client != client)
        return PROS_WM_EPERM;
    struct pros_wm_window *window = &wm->slot[wm->order[at]];
    uint64_t required = rect_pixels(&window->bounds);
    uint64_t client_used = 0u;

    if (pixel_count != required) return PROS_WM_EINVAL;
    if (pixel_count > PROS_WM_MAX_WINDOW_SURFACE_PIXELS)
        return PROS_WM_ENOSPC;
    if (window->pixels == pixels) return PROS_WM_OK;
    for (uint32_t i = 0; i < wm->count; ++i) {
        const struct pros_wm_window *other = &wm->slot[wm->order[i]];
        if (other->client == client && other != window)
            client_used += other->surface_pixels;
    }
    if (client_used > PROS_WM_MAX_CLIENT_SURFACE_PIXELS ||
        pixel_count > PROS_WM_MAX_CLIENT_SURFACE_PIXELS - client_used)
        return PROS_WM_ENOSPC;
    if (wm->surface_pixels < window->surface_pixels ||
        wm->surface_pixels - window->surface_pixels >
            PROS_WM_MAX_TOTAL_SURFACE_PIXELS ||
        pixel_count > PROS_WM_MAX_TOTAL_SURFACE_PIXELS -
                      (wm->surface_pixels - window->surface_pixels))
        return PROS_WM_ENOSPC;

    wm->surface_pixels =
        wm->surface_pixels - window->surface_pixels + pixel_count;
    window->pixels = pixels;
    window->surface_pixels = pixel_count;
    return PROS_WM_OK;
}

void pros_wm_client_gone(struct pros_wm *wm, uint64_t client)
{
    if (!client || !manager_valid(wm)) return;
    for (uint32_t i = wm->count; i-- > 0u;)
        if (wm->slot[wm->order[i]].client == client)
            remove_at(wm, i);
}

static int32_t clamp(int64_t value, uint32_t limit)
{
    if (value < 0) return 0;
    return value >= (int64_t)limit ? (int32_t)(limit - 1u) : (int32_t)value;
}

static int hit(const struct pros_wm *wm, int32_t x, int32_t y)
{
    for (uint32_t i = wm->count; i-- > 0u;) {
        const struct pros_desktop_rect *r =
            &wm->slot[wm->order[i]].bounds;
        if (x >= r->x && y >= r->y &&
            (int64_t)x < (int64_t)r->x + r->width &&
            (int64_t)y < (int64_t)r->y + r->height)
            return (int)i;
    }
    return -1;
}

uint64_t pros_wm_route_input(struct pros_wm *wm,
                             struct pros_desktop_input_event *event)
{
    if (event) event->target_window = 0u;
    if (!manager_valid(wm) || !event ||
        !pros_desktop_input_event_valid(event, sizeof(*event)))
        return 0u;

    int at;
    if (event->header.type == PROS_DESKTOP_MSG_INPUT_KEY) {
        at = find(wm, wm->focus);
    } else {
        int relative =
            (event->input_flags & PROS_DESKTOP_INPUT_RELATIVE) != 0u;
        int release =
            (event->input_flags & PROS_DESKTOP_INPUT_RELEASE) != 0u;
        wm->pointer_x = clamp((int64_t)event->x +
                             (relative ? wm->pointer_x : 0), wm->width);
        wm->pointer_y = clamp((int64_t)event->y +
                             (relative ? wm->pointer_y : 0), wm->height);

        /* A release without a matching active grab is never routed by hit-test. */
        at = release && wm->grab == 0u ? -1 :
             (wm->grab ? find(wm, wm->grab) :
              hit(wm, wm->pointer_x, wm->pointer_y));
        if (event->input_flags & PROS_DESKTOP_INPUT_PRESS) {
            if (at < 0) {
                wm->focus = 0u;
            } else if (!wm->grab) {
                wm->grab = wm->slot[wm->order[at]].id;
                raise_window(wm, (uint32_t)at);
                at = (int)wm->count - 1;
            }
        }
        if (release && wm->grab != 0u) wm->grab = 0u;
    }
    if (at < 0) return 0u;

    const struct pros_wm_window *window = &wm->slot[wm->order[at]];
    event->target_window = window->id;
    if (event->header.type == PROS_DESKTOP_MSG_INPUT_POINTER) {
        /* int64 first: a grabbed window may be far from the pointer. */
        int64_t local_x = (int64_t)wm->pointer_x - window->bounds.x;
        int64_t local_y = (int64_t)wm->pointer_y - window->bounds.y;
        event->x = local_x > INT32_MAX ? INT32_MAX : (int32_t)local_x;
        event->y = local_y > INT32_MAX ? INT32_MAX : (int32_t)local_y;
        event->input_flags &= ~(uint32_t)PROS_DESKTOP_INPUT_RELATIVE;
    }
    return window->client;
}

int pros_wm_compose(const struct pros_wm *wm, uint32_t *frame,
                    uint64_t pixel_count, uint32_t background)
{
    if (!manager_valid(wm) || !frame ||
        pixel_count < (uint64_t)wm->width * wm->height)
        return PROS_WM_EINVAL;
    for (uint64_t i = 0; i < (uint64_t)wm->width * wm->height; ++i)
        frame[i] = background;
    for (uint32_t i = 0; i < wm->count; ++i) {
        const struct pros_wm_window *window =
            &wm->slot[wm->order[i]];
        if (!window->pixels) continue;
        int64_t left = window->bounds.x;
        int64_t top = window->bounds.y;
        int64_t x0 = left > 0 ? left : 0;
        int64_t y0 = top > 0 ? top : 0;
        int64_t x1 = left + window->bounds.width;
        int64_t y1 = top + window->bounds.height;
        if (x1 > wm->width) x1 = wm->width;
        if (y1 > wm->height) y1 = wm->height;
        for (int64_t y = y0; y < y1; ++y) {
            for (int64_t x = x0; x < x1; ++x) {
                frame[(uint64_t)y * wm->width + (uint64_t)x] =
                    window->pixels[(uint64_t)(y - top) *
                                   window->bounds.width +
                                   (uint64_t)(x - left)];
            }
        }
    }
    return PROS_WM_OK;
}
