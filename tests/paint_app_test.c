#include "../user/apps/paint/paint_app.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "paint app check failed at %s:%d: %s\n", __FILE__, __LINE__, #x); return EXIT_FAILURE; } } while (0)

int main(void)
{
    struct pros_paint_app app;
    struct pros_paint_canvas imported;
    uint32_t surface[320u * 240u];
    const char *path = "paint_app_roundtrip.bmp";
    const char *other_path = "paint_app_different_size.bmp";
    memset(&app, 0, sizeof(app));
    CHECK(pros_paint_app_render(&app) == PROS_PAINT_EINVAL);
    CHECK(pros_paint_app_init(&app, 32u, 24u, 0xffffffffu,
                              surface, 320u, 240u, 320u) == PROS_PAINT_OK);
    CHECK(app.initialized == 1);
    CHECK(pros_paint_app_key(&app, 'l', 0) == PROS_PAINT_OK);
    CHECK(pros_paint_app_key(&app, 'z', 1) == PROS_PAINT_ENOHISTORY);
    CHECK(pros_paint_app_pointer_down(&app, (int32_t)(app.ui.canvas_x + 3u),
                                      (int32_t)(app.ui.canvas_y + 3u)) == PROS_PAINT_OK);
    CHECK(pros_paint_app_pointer_up(&app, (int32_t)(app.ui.canvas_x + 30u),
                                    (int32_t)(app.ui.canvas_y + 3u)) == PROS_PAINT_OK);
    CHECK(pros_paint_app_render(&app) == PROS_PAINT_OK);
    CHECK(pros_paint_app_save_bmp(&app, path) == PROS_PAINT_OK);
    CHECK(pros_paint_app_open_bmp(&app, path) == PROS_PAINT_OK);
    CHECK(pros_paint_init(&imported, 64u, 32u, 0xff00ff00u) == PROS_PAINT_OK);
    CHECK(pros_paint_save_bmp(&imported, other_path) == PROS_PAINT_OK);
    pros_paint_destroy(&imported);
    CHECK(pros_paint_app_open_bmp(&app, other_path) == PROS_PAINT_OK);
    CHECK(app.canvas.width == 64u && app.canvas.height == 32u);
    remove(path);
    remove(other_path);
    pros_paint_app_destroy(&app);
    CHECK(app.initialized == 0);
    CHECK(pros_paint_app_key(&app, 'b', 0) == PROS_PAINT_EINVAL);
    pros_paint_app_destroy(&app);
    return EXIT_SUCCESS;
}
