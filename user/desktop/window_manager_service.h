#ifndef PROSENJIT_USER_WINDOW_MANAGER_SERVICE_H
#define PROSENJIT_USER_WINDOW_MANAGER_SERVICE_H

/*
 * Single-owner userspace adapter around the window-manager/compositor core.
 *
 * The caller supplies trusted IPC peer identities, trusted input events,
 * service-owned/mapped surface storage, and a display presentation callback.
 * This module does not invent syscalls or access kernel/device memory itself.
 * All methods must be called by the same service-owner thread; callbacks must
 * be synchronous, must not re-enter this service, and must not retain the
 * transient input-event pointer. The public service object must be zero-
 * initialized and initialized exactly once before publication.
 */
#include "window_manager.h"

#define PROS_WM_SERVICE_MAGIC 0x50574D53u /* PWMS */
#define PROS_WM_SERVICE_FORMAT_XRGB8888 1u

enum pros_wm_service_result {
    PROS_WM_SERVICE_OK = 0,
    PROS_WM_SERVICE_EINVAL = -1,
    PROS_WM_SERVICE_EPERM = -2,
    PROS_WM_SERVICE_ENOSPC = -3,
    PROS_WM_SERVICE_EBACKEND = -4,
    PROS_WM_SERVICE_ESTATE = -5
};

typedef int (*pros_wm_service_present_fn)(
    const uint32_t *pixels,
    uint32_t width,
    uint32_t height,
    uint32_t pitch_bytes,
    uint32_t format,
    void *context);

typedef int (*pros_wm_service_deliver_input_fn)(
    uint64_t authenticated_client,
    const struct pros_desktop_input_event *event,
    void *context);

struct pros_wm_service_ops {
    pros_wm_service_present_fn present;
    pros_wm_service_deliver_input_fn deliver_input;
};

struct pros_wm_service {
    uint32_t magic;
    uint32_t reserved;
    struct pros_wm manager;
    struct pros_wm_service_ops ops;
    void *context;
    uint32_t *frame;
    uint64_t frame_pixels;
};

/* frame is caller-owned and must contain at least width*height XRGB8888 pixels. */
int pros_wm_service_init(
    struct pros_wm_service *service,
    uint32_t width,
    uint32_t height,
    uint32_t *frame,
    uint64_t frame_pixels,
    const struct pros_wm_service_ops *ops,
    void *context);

/*
 * authenticated_client must come from the IPC transport's authenticated peer,
 * never from the request payload. created_window_id is required for CREATE
 * and is zeroed before processing; it may be NULL for other operations.
 */
int pros_wm_service_window_request(
    struct pros_wm_service *service,
    uint64_t authenticated_client,
    const struct pros_desktop_window_request *request,
    uint64_t received_bytes,
    uint64_t *created_window_id);

/*
 * Attach only service-owned or kernel-authorized mapped surface storage.
 * The surface must remain immutable and mapped until it is detached by resize,
 * destroy, client_gone, or service shutdown.
 */
int pros_wm_service_attach_surface(
    struct pros_wm_service *service,
    uint64_t authenticated_client,
    uint64_t window_id,
    const uint32_t *pixels,
    uint64_t pixel_count);

/* The input event must come from the trusted kernel/input-service boundary. */
int pros_wm_service_route_input(
    struct pros_wm_service *service,
    const struct pros_desktop_input_event *trusted_event,
    uint64_t received_bytes);

/* Compose the full frame and synchronously submit it to the display provider. */
int pros_wm_service_present(
    struct pros_wm_service *service,
    uint32_t background_xrgb8888);

/* Revoke all windows, surfaces, focus, and grabs belonging to a dead client. */
void pros_wm_service_client_gone(
    struct pros_wm_service *service,
    uint64_t authenticated_client);

/* Stop accepting work and detach every client-owned surface/window. */
int pros_wm_service_shutdown(struct pros_wm_service *service);

#endif
