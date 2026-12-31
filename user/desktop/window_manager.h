#ifndef PROSENJIT_USER_WINDOW_MANAGER_H
#define PROSENJIT_USER_WINDOW_MANAGER_H

/*
 * Userspace window-manager core and software compositor.
 * No libc, syscalls, or device access: a display/input service supplies both.
 * `client` must come from the authenticated IPC peer, never from a payload.
 *
 * Concurrency contract: initialize before publication, then confine every
 * call (including compose and client_gone) to one service-owner thread. An
 * SMP service must enqueue IPC/input work to that owner; do not call this API
 * concurrently or compose while another thread mutates surfaces/windows.
 * The service owns attached surface storage and must keep it alive and
 * immutable while attached. Resize, destroy, and client_gone detach it.
 */
#include <abi/desktop.h>

#define PROS_WM_MAX_WINDOWS 64u
#define PROS_WM_MAX_PER_CLIENT 16u

/* XRGB8888 accounting limits: 128 MiB/window, 128 MiB/client, 256 MiB total. */
#define PROS_WM_MAX_WINDOW_SURFACE_PIXELS (32u * 1024u * 1024u)
#define PROS_WM_MAX_CLIENT_SURFACE_PIXELS (32u * 1024u * 1024u)
#define PROS_WM_MAX_TOTAL_SURFACE_PIXELS  (64u * 1024u * 1024u)
/* The output framebuffer is caller-owned; cap its declared extent at 256 MiB. */
#define PROS_WM_MAX_FRAME_PIXELS          (64u * 1024u * 1024u)

enum { PROS_WM_OK = 0, PROS_WM_EINVAL = -1, PROS_WM_EPERM = -2,
       PROS_WM_ENOSPC = -3 };

struct pros_wm_window {
    uint64_t id;                 /* 0 marks a free slot; ids are not reused */
    uint64_t client;
    struct pros_desktop_rect bounds;
    const uint32_t *pixels;      /* immutable while attached; owned by service */
    uint64_t surface_pixels;     /* accounted XRGB8888 pixels, 0 when detached */
};

struct pros_wm {
    struct pros_wm_window slot[PROS_WM_MAX_WINDOWS];
    uint8_t order[PROS_WM_MAX_WINDOWS];   /* slot indexes, bottom to top */
    uint32_t count;
    uint32_t width, height;
    int32_t pointer_x, pointer_y;
    uint64_t next_id, focus, grab;
    uint64_t surface_pixels;
};

int pros_wm_init(struct pros_wm *wm, uint32_t width, uint32_t height);
int pros_wm_request(struct pros_wm *wm, uint64_t client,
                    const struct pros_desktop_window_request *request,
                    uint64_t received_bytes, uint64_t *created_id);
/* The surface must hold exactly width*height immutable pixels. A resize
 * detaches it, so stale storage is never read with new dimensions. */
int pros_wm_attach_surface(struct pros_wm *wm, uint64_t client, uint64_t id,
                           const uint32_t *pixels, uint64_t pixel_count);
void pros_wm_client_gone(struct pros_wm *wm, uint64_t client);
/* Rewrites a trusted input-service event into window-local form. Clears
 * target_window on every failure/no-recipient path. Returns receiving client
 * or 0 when nobody may receive it. A release is delivered only to an active
 * pointer grab. */
uint64_t pros_wm_route_input(struct pros_wm *wm,
                             struct pros_desktop_input_event *event);
int pros_wm_compose(const struct pros_wm *wm, uint32_t *frame,
                    uint64_t pixel_count, uint32_t background);
#endif
