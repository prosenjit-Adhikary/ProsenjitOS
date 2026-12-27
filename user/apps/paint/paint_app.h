#ifndef PROSENJIT_PAINT_APP_H
#define PROSENJIT_PAINT_APP_H

#include <stdint.h>
#include "paint_ui.h"
#include "paint_platform.h"

#define PROS_PAINT_APP_ID "org.prosenjitos.paint"
#define PROS_PAINT_APP_VERSION "0.1.0"

struct pros_paint_app {
    struct pros_paint_canvas canvas;
    struct pros_paint_frontend frontend;
    struct pros_paint_ui ui;
    int initialized;
};

/* The host/OS adapter owns the display surface and passes it to init. */
int pros_paint_app_init(struct pros_paint_app *app, uint32_t canvas_width,
                        uint32_t canvas_height, uint32_t background,
                        uint32_t *surface, uint32_t surface_width,
                        uint32_t surface_height, uint32_t surface_stride);
void pros_paint_app_destroy(struct pros_paint_app *app);
int pros_paint_app_render(struct pros_paint_app *app);
int pros_paint_app_pointer_down(struct pros_paint_app *app, int32_t x, int32_t y);
int pros_paint_app_pointer_up(struct pros_paint_app *app, int32_t x, int32_t y);
int pros_paint_app_key(struct pros_paint_app *app, char key, int control);
int pros_paint_app_open_bmp(struct pros_paint_app *app, const char *path);
int pros_paint_app_save_bmp(const struct pros_paint_app *app, const char *path);

/*
 * Run against a real platform adapter. The adapter owns all OS-specific
 * display/input/VFS operations; this function owns only Paint state.
 * Returns PROS_PAINT_OK on clean shutdown or a Paint error on failure.
 */
int pros_paint_app_run(const struct pros_paint_platform *platform,
                       uint32_t canvas_width, uint32_t canvas_height,
                       uint32_t background);

#endif
