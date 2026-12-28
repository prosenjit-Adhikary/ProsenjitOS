#include "../user/apps/paint/paint_core.h"
#include "../user/apps/paint/paint_frontend.h"
#include "../user/apps/paint/paint_ui.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "paint UI check failed at %s:%d: %s\n", __FILE__, __LINE__, #x); return EXIT_FAILURE; } } while (0)

int main(void)
{
    struct pros_paint_canvas canvas;
    struct pros_paint_frontend frontend;
    struct pros_paint_ui ui;
    uint32_t surface[320u * 240u];
    uint32_t px, py;

    CHECK(pros_paint_init(&canvas, 16u, 12u, 0xffffffffu) == PROS_PAINT_OK);
    CHECK(pros_paint_frontend_init(&frontend, &canvas) == PROS_PAINT_OK);
    CHECK(pros_paint_ui_init(&ui, &frontend, surface, 320u, 240u, 320u) == PROS_PAINT_OK);
    CHECK(ui.scale > 0u);
    CHECK(pros_paint_ui_render(&ui) == PROS_PAINT_OK);
    CHECK(surface[0] != 0u);

    /* Choose red, select line, and draw through the UI coordinate mapper. */
    CHECK(pros_paint_ui_pointer_down(&ui, 12, 52 + 2 * 25 + 1) == PROS_PAINT_OK);
    CHECK(frontend.color == 0xffff0000u);
    CHECK(pros_paint_ui_pointer_down(&ui, 4 + 38 + 8, 12) == PROS_PAINT_OK);
    CHECK(frontend.tool == PROS_PAINT_TOOL_LINE);
    px = ui.canvas_x + 2u * ui.scale + 1u;
    py = ui.canvas_y + 3u * ui.scale + 1u;
    CHECK(pros_paint_ui_pointer_down(&ui, (int32_t)px, (int32_t)py) == PROS_PAINT_OK);
    CHECK(pros_paint_ui_pointer_up(&ui, (int32_t)(px + 4u * ui.scale),
                                  (int32_t)py) == PROS_PAINT_OK);
    CHECK(canvas.pixels[3u * canvas.width + 4u] == 0xffff0000u);

    CHECK(pros_paint_ui_key(&ui, 'z', 1) == PROS_PAINT_OK);
    CHECK(canvas.pixels[3u * canvas.width + 4u] == 0xffffffffu);
    CHECK(pros_paint_ui_key(&ui, 'y', 1) == PROS_PAINT_OK);
    CHECK(canvas.pixels[3u * canvas.width + 4u] == 0xffff0000u);
    CHECK(pros_paint_ui_key(&ui, 'e', 0) == PROS_PAINT_OK);
    CHECK(frontend.tool == PROS_PAINT_TOOL_ELLIPSE);
    CHECK(pros_paint_ui_key(&ui, '+', 0) == PROS_PAINT_OK);
    CHECK(frontend.brush_width == 2u);
    CHECK(pros_paint_ui_render(&ui) == PROS_PAINT_OK);

    CHECK(pros_paint_ui_init(&ui, &frontend, surface, 100u, 100u, 100u) == PROS_PAINT_EINVAL);
    CHECK(pros_paint_ui_init(&ui, &frontend, surface, 16385u, 120u, 16385u) == PROS_PAINT_EINVAL);
    CHECK(pros_paint_ui_pointer_up(&ui, 0, 0) == PROS_PAINT_EINVAL);
    pros_paint_destroy(&canvas);
    puts("ProsenjitOS Paint UI model tests passed");
    return EXIT_SUCCESS;
}
