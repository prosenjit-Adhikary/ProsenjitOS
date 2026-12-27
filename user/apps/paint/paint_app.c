#include "paint_app.h"
#include <string.h>

static int pros_paint_platform_valid(const struct pros_paint_platform *platform)
{
    return platform &&
           platform->abi_version == PROS_PAINT_PLATFORM_ABI_VERSION &&
           platform->acquire_surface && platform->present &&
           platform->next_event && platform->choose_open_path &&
           platform->choose_save_path;
}

int pros_paint_app_init(struct pros_paint_app *app, uint32_t canvas_width,
                        uint32_t canvas_height, uint32_t background,
                        uint32_t *surface, uint32_t surface_width,
                        uint32_t surface_height, uint32_t surface_stride)
{
    int rc;
    if (!app || !surface) return PROS_PAINT_EINVAL;
    memset(app, 0, sizeof(*app));
    rc = pros_paint_init(&app->canvas, canvas_width, canvas_height, background);
    if (rc != PROS_PAINT_OK) return rc;
    rc = pros_paint_frontend_init(&app->frontend, &app->canvas);
    if (rc != PROS_PAINT_OK) {
        pros_paint_destroy(&app->canvas);
        return rc;
    }
    rc = pros_paint_ui_init(&app->ui, &app->frontend, surface,
                            surface_width, surface_height, surface_stride);
    if (rc != PROS_PAINT_OK) {
        pros_paint_destroy(&app->canvas);
        memset(app, 0, sizeof(*app));
        return rc;
    }
    app->initialized = 1;
    rc = pros_paint_app_render(app);
    if (rc != PROS_PAINT_OK) pros_paint_app_destroy(app);
    return rc;
}

void pros_paint_app_destroy(struct pros_paint_app *app)
{
    if (!app) return;
    if (app->initialized) pros_paint_destroy(&app->canvas);
    memset(app, 0, sizeof(*app));
}

int pros_paint_app_render(struct pros_paint_app *app)
{
    if (!app || !app->initialized) return PROS_PAINT_EINVAL;
    return pros_paint_ui_render(&app->ui);
}

int pros_paint_app_pointer_down(struct pros_paint_app *app, int32_t x, int32_t y)
{
    if (!app || !app->initialized) return PROS_PAINT_EINVAL;
    return pros_paint_ui_pointer_down(&app->ui, x, y);
}

int pros_paint_app_pointer_up(struct pros_paint_app *app, int32_t x, int32_t y)
{
    if (!app || !app->initialized) return PROS_PAINT_EINVAL;
    /* A toolbar click or an OS-generated stray release is not a draw gesture. */
    if (!app->ui.drawing) return PROS_PAINT_OK;
    return pros_paint_ui_pointer_up(&app->ui, x, y);
}

int pros_paint_app_key(struct pros_paint_app *app, char key, int control)
{
    if (!app || !app->initialized) return PROS_PAINT_EINVAL;
    return pros_paint_ui_key(&app->ui, key, control);
}

int pros_paint_app_open_bmp(struct pros_paint_app *app, const char *path)
{
    int rc;
    if (!app || !app->initialized || !path) return PROS_PAINT_EINVAL;
    rc = pros_paint_load_bmp(&app->canvas, path);
    if (rc == PROS_PAINT_OK) {
        /* Imported dimensions may differ; recompute the viewport scale. */
        rc = pros_paint_ui_init(&app->ui, &app->frontend, app->ui.surface,
                                app->ui.width, app->ui.height, app->ui.stride);
        if (rc == PROS_PAINT_OK) rc = pros_paint_app_render(app);
    }
    return rc;
}

int pros_paint_app_save_bmp(const struct pros_paint_app *app, const char *path)
{
    if (!app || !app->initialized || !path) return PROS_PAINT_EINVAL;
    return pros_paint_save_bmp(&app->canvas, path);
}

static int pros_paint_app_dispatch(struct pros_paint_app *app,
                                   const struct pros_paint_platform *platform,
                                   const struct pros_paint_event *event)
{
    char path[PROS_PAINT_PATH_CAPACITY];
    int rc, selected;

    switch (event->type) {
    case PROS_PAINT_EVENT_POINTER_DOWN:
        return pros_paint_app_pointer_down(app, event->x, event->y);
    case PROS_PAINT_EVENT_POINTER_UP:
        return pros_paint_app_pointer_up(app, event->x, event->y);
    case PROS_PAINT_EVENT_KEY:
        if ((event->modifiers & PROS_PAINT_MOD_CONTROL) != 0u &&
            (event->key == 'o' || event->key == 'O')) {
            memset(path, 0, sizeof(path));
            selected = platform->choose_open_path(platform->context, path,
                                                  sizeof(path));
            if (selected == 1) return PROS_PAINT_OK;
            if (selected != 0 || path[0] == '\0' ||
                memchr(path, '\0', sizeof(path)) == NULL)
                return PROS_PAINT_EIO;
            return pros_paint_app_open_bmp(app, path);
        }
        if ((event->modifiers & PROS_PAINT_MOD_CONTROL) != 0u &&
            (event->key == 's' || event->key == 'S')) {
            memset(path, 0, sizeof(path));
            selected = platform->choose_save_path(platform->context, path,
                                                  sizeof(path));
            if (selected == 1) return PROS_PAINT_OK;
            if (selected != 0 || path[0] == '\0' ||
                memchr(path, '\0', sizeof(path)) == NULL)
                return PROS_PAINT_EIO;
            return pros_paint_app_save_bmp(app, path);
        }
        if (event->key > 0x7fu) return PROS_PAINT_EINVAL;
        return pros_paint_app_key(app, (char)event->key,
                                  (event->modifiers & PROS_PAINT_MOD_CONTROL) != 0u);
    case PROS_PAINT_EVENT_NONE:
        return PROS_PAINT_OK;
    case PROS_PAINT_EVENT_QUIT:
        return 1;
    default:
        return PROS_PAINT_EINVAL;
    }
}

int pros_paint_app_run(const struct pros_paint_platform *platform,
                       uint32_t canvas_width, uint32_t canvas_height,
                       uint32_t background)
{
    struct pros_paint_app app;
    struct pros_paint_event event;
    uint32_t *surface = NULL, width = 0u, height = 0u, stride = 0u;
    int rc, event_rc;

    if (!pros_paint_platform_valid(platform)) return PROS_PAINT_EINVAL;
    rc = platform->acquire_surface(platform->context, &surface, &width,
                                   &height, &stride);
    if (rc != 0 || !surface) return PROS_PAINT_EIO;

    rc = pros_paint_app_init(&app, canvas_width, canvas_height, background,
                             surface, width, height, stride);
    if (rc != PROS_PAINT_OK) return rc;
    rc = platform->present(platform->context, app.ui.surface,
                           app.ui.width, app.ui.height, app.ui.stride);
    if (rc != 0) {
        pros_paint_app_destroy(&app);
        return PROS_PAINT_EIO;
    }

    for (;;) {
        memset(&event, 0, sizeof(event));
        event_rc = platform->next_event(platform->context, &event);
        if (event_rc == 0) break;
        if (event_rc != 1) {
            rc = PROS_PAINT_EIO;
            break;
        }
        rc = pros_paint_app_dispatch(&app, platform, &event);
        if (rc == 1 && event.type == PROS_PAINT_EVENT_QUIT) {
            rc = PROS_PAINT_OK;
            break;
        }
        if (rc != PROS_PAINT_OK) break;
        rc = pros_paint_app_render(&app);
        if (rc != PROS_PAINT_OK) break;
        if (platform->present(platform->context, app.ui.surface,
                              app.ui.width, app.ui.height, app.ui.stride) != 0) {
            rc = PROS_PAINT_EIO;
            break;
        }
    }

    pros_paint_app_destroy(&app);
    return rc;
}
