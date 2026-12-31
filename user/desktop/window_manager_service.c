#include "window_manager_service.h"

static int service_valid(const struct pros_wm_service *service)
{
    return service != 0 &&
           service->magic == PROS_WM_SERVICE_MAGIC &&
           service->reserved == 0u &&
           service->frame != 0 &&
           service->ops.present != 0 &&
           service->ops.deliver_input != 0 &&
           service->manager.width != 0u &&
           service->manager.height != 0u &&
           service->manager.count <= PROS_WM_MAX_WINDOWS &&
           service->frame_pixels >=
               (uint64_t)service->manager.width * service->manager.height &&
           service->frame_pixels <= PROS_WM_MAX_FRAME_PIXELS;
}

int pros_wm_service_init(
    struct pros_wm_service *service,
    uint32_t width,
    uint32_t height,
    uint32_t *frame,
    uint64_t frame_pixels,
    const struct pros_wm_service_ops *ops,
    void *context)
{
    uint64_t required_pixels;
    int rc;

    if (!service)
        return PROS_WM_SERVICE_EINVAL;
    /* The public service object must be zero-initialized and initialized once. */
    if (service->magic != 0u || service->reserved != 0u)
        return PROS_WM_SERVICE_ESTATE;
    if (!frame || !ops || !ops->present || !ops->deliver_input ||
        width == 0u || height == 0u ||
        width > PROS_DESKTOP_MAX_DIMENSION ||
        height > PROS_DESKTOP_MAX_DIMENSION)
        return PROS_WM_SERVICE_EINVAL;

    required_pixels = (uint64_t)width * (uint64_t)height;
    if (required_pixels > PROS_WM_MAX_FRAME_PIXELS ||
        frame_pixels < required_pixels ||
        frame_pixels > PROS_WM_MAX_FRAME_PIXELS)
        return PROS_WM_SERVICE_ENOSPC;

    rc = pros_wm_init(&service->manager, width, height);
    if (rc != PROS_WM_OK)
        return rc == PROS_WM_ENOSPC ? PROS_WM_SERVICE_ENOSPC
                                     : PROS_WM_SERVICE_EINVAL;

    service->reserved = 0u;
    service->ops = *ops;
    service->context = context;
    service->frame = frame;
    service->frame_pixels = frame_pixels;
    service->magic = PROS_WM_SERVICE_MAGIC;
    return PROS_WM_SERVICE_OK;
}

int pros_wm_service_window_request(
    struct pros_wm_service *service,
    uint64_t authenticated_client,
    const struct pros_desktop_window_request *request,
    uint64_t received_bytes,
    uint64_t *created_window_id)
{
    uint64_t created = 0u;
    int rc;

    if (created_window_id)
        *created_window_id = 0u;
    if (!service_valid(service) || !request ||
        received_bytes < sizeof(*request) ||
        !pros_desktop_window_request_valid(request, received_bytes))
        return PROS_WM_SERVICE_EINVAL;
    if (authenticated_client == 0u)
        return PROS_WM_SERVICE_EPERM;
    if (request->header.type == PROS_DESKTOP_MSG_WINDOW_CREATE &&
        created_window_id == 0)
        return PROS_WM_SERVICE_EINVAL;

    rc = pros_wm_request(&service->manager, authenticated_client, request,
                         received_bytes, &created);
    if (rc == PROS_WM_EPERM)
        return PROS_WM_SERVICE_EPERM;
    if (rc == PROS_WM_ENOSPC)
        return PROS_WM_SERVICE_ENOSPC;
    if (rc != PROS_WM_OK)
        return PROS_WM_SERVICE_EINVAL;

    if (created_window_id)
        *created_window_id = created;
    return PROS_WM_SERVICE_OK;
}

int pros_wm_service_attach_surface(
    struct pros_wm_service *service,
    uint64_t authenticated_client,
    uint64_t window_id,
    const uint32_t *pixels,
    uint64_t pixel_count)
{
    int rc;

    if (!service_valid(service) || !pixels || window_id == 0u)
        return PROS_WM_SERVICE_EINVAL;
    if (authenticated_client == 0u)
        return PROS_WM_SERVICE_EPERM;

    rc = pros_wm_attach_surface(&service->manager, authenticated_client,
                                window_id, pixels, pixel_count);
    if (rc == PROS_WM_EPERM)
        return PROS_WM_SERVICE_EPERM;
    return rc == PROS_WM_OK ? PROS_WM_SERVICE_OK : PROS_WM_SERVICE_EINVAL;
}

int pros_wm_service_route_input(
    struct pros_wm_service *service,
    const struct pros_desktop_input_event *trusted_event,
    uint64_t received_bytes)
{
    struct pros_desktop_input_event event;
    uint64_t client;

    if (!service_valid(service) || !trusted_event ||
        received_bytes != sizeof(*trusted_event) ||
        !pros_desktop_input_event_valid(trusted_event, received_bytes))
        return PROS_WM_SERVICE_EINVAL;

    /* Do not mutate the provider's event storage or leak a stale target id. */
    event = *trusted_event;
    event.target_window = 0u;
    client = pros_wm_route_input(&service->manager, &event);
    if (client == 0u)
        return PROS_WM_SERVICE_OK;
    if (event.target_window == 0u)
        return PROS_WM_SERVICE_EINVAL;

    return service->ops.deliver_input(client, &event, service->context) == 0
        ? PROS_WM_SERVICE_OK : PROS_WM_SERVICE_EBACKEND;
}

int pros_wm_service_present(
    struct pros_wm_service *service,
    uint32_t background_xrgb8888)
{
    uint32_t pitch;
    int rc;

    if (!service_valid(service))
        return PROS_WM_SERVICE_EINVAL;
    if (service->manager.width > UINT32_MAX / sizeof(uint32_t))
        return PROS_WM_SERVICE_EINVAL;

    pitch = service->manager.width * (uint32_t)sizeof(uint32_t);
    rc = pros_wm_compose(&service->manager, service->frame,
                         service->frame_pixels, background_xrgb8888);
    if (rc != PROS_WM_OK)
        return PROS_WM_SERVICE_EINVAL;

    return service->ops.present(
        service->frame, service->manager.width, service->manager.height,
        pitch, PROS_WM_SERVICE_FORMAT_XRGB8888, service->context) == 0
        ? PROS_WM_SERVICE_OK : PROS_WM_SERVICE_EBACKEND;
}

void pros_wm_service_client_gone(
    struct pros_wm_service *service,
    uint64_t authenticated_client)
{
    if (!service_valid(service) || authenticated_client == 0u)
        return;
    pros_wm_client_gone(&service->manager, authenticated_client);
}

int pros_wm_service_shutdown(struct pros_wm_service *service)
{
    if (!service_valid(service))
        return PROS_WM_SERVICE_EINVAL;

    if (service->manager.count > PROS_WM_MAX_WINDOWS)
        return PROS_WM_SERVICE_EINVAL;
    for (uint32_t retired = 0u;
         service->manager.count != 0u && retired < PROS_WM_MAX_WINDOWS;
         ++retired) {
        uint32_t slot = service->manager.order[0];
        uint32_t before = service->manager.count;
        uint64_t client;
        if (slot >= PROS_WM_MAX_WINDOWS)
            return PROS_WM_SERVICE_EINVAL;
        client = service->manager.slot[slot].client;
        if (client == 0u)
            return PROS_WM_SERVICE_EINVAL;
        pros_wm_client_gone(&service->manager, client);
        if (service->manager.count >= before)
            return PROS_WM_SERVICE_EINVAL;
    }
    if (service->manager.count != 0u)
        return PROS_WM_SERVICE_EINVAL;

    service->magic = 0u;
    service->reserved = 0u;
    service->context = 0;
    service->frame = 0;
    service->frame_pixels = 0u;
    service->ops = (struct pros_wm_service_ops){0};
    return PROS_WM_SERVICE_OK;
}
