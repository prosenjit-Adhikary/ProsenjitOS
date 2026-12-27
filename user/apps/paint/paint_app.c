#include "paint_app.h"
#include <string.h>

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
