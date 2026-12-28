#include "paint_ui.h"
#include <stddef.h>

#define UI_BG       0xff20242au
#define UI_PANEL    0xff30363fu
#define UI_BUTTON   0xff46505cu
#define UI_ACTIVE   0xff2478b8u
#define UI_CANVAS   0xfff0f0f0u
#define UI_TEXT     0xffe8edf2u
#define UI_TOOL_W   38u
#define UI_TOP_H    40u
#define UI_SIDE_W   48u
#define UI_STATUS_H 20u
#define UI_MAX_SURFACE_DIMENSION 16384u

static const uint32_t palette[] = {
    0xff000000u, 0xffffffffu, 0xffff0000u, 0xff00a000u,
    0xff0000ffu, 0xffffff00u, 0xffff8000u, 0xff800080u
};

static void rect(struct pros_paint_ui *u, uint32_t x, uint32_t y,
                 uint32_t w, uint32_t h, uint32_t color)
{
    uint32_t yy, xx;
    if (x >= u->width || y >= u->height) return;
    if (w > u->width - x) w = u->width - x;
    if (h > u->height - y) h = u->height - y;
    for (yy = 0; yy < h; ++yy)
        for (xx = 0; xx < w; ++xx)
            u->surface[(size_t)(y + yy) * u->stride + x + xx] = color;
}

static int valid(const struct pros_paint_ui *u)
{
    return u && u->frontend && u->frontend->canvas &&
           u->frontend->canvas->pixels && u->surface &&
           u->width >= 280u && u->height >= 120u &&
           u->width <= UI_MAX_SURFACE_DIMENSION &&
           u->height <= UI_MAX_SURFACE_DIMENSION && u->stride >= u->width;
}

int pros_paint_ui_init(struct pros_paint_ui *u,
                       struct pros_paint_frontend *frontend,
                       uint32_t *surface, uint32_t width,
                       uint32_t height, uint32_t stride)
{
    uint32_t sx, sy;
    if (!u || !frontend || !frontend->canvas ||
        !frontend->canvas->pixels || !surface || width < 280u ||
        height < 120u || width > UI_MAX_SURFACE_DIMENSION ||
        height > UI_MAX_SURFACE_DIMENSION || stride < width)
        return PROS_PAINT_EINVAL;
    u->frontend = frontend;
    u->surface = surface;
    u->width = width;
    u->height = height;
    u->stride = stride;
    u->canvas_x = UI_SIDE_W + 8u;
    u->canvas_y = UI_TOP_H + 8u;
    u->canvas_width = width - u->canvas_x - 8u;
    u->canvas_height = height - u->canvas_y - UI_STATUS_H - 8u;
    sx = u->canvas_width / frontend->canvas->width;
    sy = u->canvas_height / frontend->canvas->height;
    u->scale = sx < sy ? sx : sy;
    if (!u->scale) u->scale = 1u;
    u->drawing = 0;
    return PROS_PAINT_OK;
}

int pros_paint_ui_render(struct pros_paint_ui *u)
{
    uint32_t x, y, i, tool_color;
    struct pros_paint_canvas *c;
    if (!valid(u)) return PROS_PAINT_EINVAL;
    c = u->frontend->canvas;
    rect(u, 0, 0, u->width, u->height, UI_BG);
    rect(u, 0, 0, u->width, UI_TOP_H, UI_PANEL);
    /* Tool buttons: pencil, line, rectangle, ellipse, fill, undo, redo. */
    for (i = 0; i < 7u; ++i) {
        uint32_t bx = 4u + i * UI_TOOL_W;
        int active = (i < 5u && (uint32_t)u->frontend->tool == i + 1u);
        rect(u, bx, 4u, 32u, 32u, active ? UI_ACTIVE : UI_BUTTON);
        tool_color = (i == 5u || i == 6u) ? UI_TEXT : 0xfff4f4f4u;
        rect(u, bx + 8u, 12u, 16u, 16u, tool_color);
        if (i == 5u || i == 6u)
            rect(u, bx + 12u, 16u, 8u, 8u, UI_BUTTON);
    }
    rect(u, 0, UI_TOP_H, UI_SIDE_W, u->height - UI_TOP_H, UI_PANEL);
    for (i = 0; i < sizeof(palette) / sizeof(palette[0]); ++i) {
        rect(u, 10u, 52u + i * 25u, 26u, 22u, UI_BUTTON);
        rect(u, 13u, 55u + i * 25u, 20u, 16u, palette[i]);
        if (u->frontend->color == palette[i])
            rect(u, 8u, 50u + i * 25u, 2u, 26u, UI_ACTIVE);
    }
    /* Brush width controls and current foreground swatch. */
    rect(u, 8u, 260u, 32u, 24u, UI_BUTTON);
    rect(u, 18u, 270u, 12u, 4u, UI_TEXT);
    rect(u, 8u, 290u, 32u, 24u, UI_BUTTON);
    rect(u, 18u, 300u, 12u, 4u, UI_TEXT);
    rect(u, 8u, 326u, 32u, 24u, UI_BUTTON);
    rect(u, 12u, 330u, 24u, 16u, u->frontend->color);
    rect(u, u->canvas_x - 2u, u->canvas_y - 2u,
         u->canvas_width + 4u, u->canvas_height + 4u, UI_BUTTON);
    rect(u, u->canvas_x, u->canvas_y, u->canvas_width,
         u->canvas_height, UI_CANVAS);
    for (y = 0; y < c->height; ++y) {
        uint32_t dy = u->canvas_y + y * u->scale;
        if (dy >= u->canvas_y + u->canvas_height) break;
        for (x = 0; x < c->width; ++x) {
            uint32_t dx = u->canvas_x + x * u->scale;
            if (dx >= u->canvas_x + u->canvas_width) break;
            rect(u, dx, dy, u->scale, u->scale, c->pixels[(size_t)y * c->width + x]);
        }
    }
    rect(u, 0, u->height - UI_STATUS_H, u->width, UI_STATUS_H, UI_PANEL);
    return PROS_PAINT_OK;
}

int pros_paint_ui_pointer_down(struct pros_paint_ui *u, int32_t x, int32_t y)
{
    uint32_t i, cx, cy;
    if (!valid(u) || x < 0 || y < 0 ||
        (uint32_t)x >= u->width || (uint32_t)y >= u->height)
        return PROS_PAINT_EINVAL;
    if ((uint32_t)y < UI_TOP_H) {
        i = (uint32_t)x / UI_TOOL_W;
        if (i < 5u)
            return pros_paint_frontend_set_tool(u->frontend,
                                                (enum pros_paint_tool)(i + 1u));
        if (i == 5u) return pros_paint_frontend_undo(u->frontend);
        if (i == 6u) return pros_paint_frontend_redo(u->frontend);
        return PROS_PAINT_OK;
    }
    if ((uint32_t)x < UI_SIDE_W) {
        if ((uint32_t)y >= 52u && (uint32_t)y < 252u) {
            i = ((uint32_t)y - 52u) / 25u;
            if (i < sizeof(palette) / sizeof(palette[0]))
                return pros_paint_frontend_set_color(u->frontend, palette[i]);
        }
        if ((uint32_t)y >= 260u && (uint32_t)y < 284u) {
            if (u->frontend->brush_width < 128u)
                return pros_paint_frontend_set_brush_width(
                    u->frontend, u->frontend->brush_width + 1u);
        }
        if ((uint32_t)y >= 290u && (uint32_t)y < 314u) {
            if (u->frontend->brush_width > 1u)
                return pros_paint_frontend_set_brush_width(
                    u->frontend, u->frontend->brush_width - 1u);
        }
        return PROS_PAINT_OK;
    }
    if ((uint32_t)x < u->canvas_x || (uint32_t)y < u->canvas_y ||
        (uint32_t)x >= u->canvas_x + u->canvas_width ||
        (uint32_t)y >= u->canvas_y + u->canvas_height)
        return PROS_PAINT_OK;
    cx = ((uint32_t)x - u->canvas_x) / u->scale;
    cy = ((uint32_t)y - u->canvas_y) / u->scale;
    if (cx >= u->frontend->canvas->width || cy >= u->frontend->canvas->height)
        return PROS_PAINT_OK;
    if (u->frontend->tool != PROS_PAINT_TOOL_FILL) u->drawing = 1;
    return pros_paint_frontend_pointer_down(u->frontend, (int32_t)cx, (int32_t)cy);
}

int pros_paint_ui_pointer_up(struct pros_paint_ui *u, int32_t x, int32_t y)
{
    uint32_t cx, cy;
    if (!valid(u) || !u->drawing) return PROS_PAINT_EINVAL;
    u->drawing = 0;
    if (x < (int32_t)u->canvas_x) x = (int32_t)u->canvas_x;
    if (y < (int32_t)u->canvas_y) y = (int32_t)u->canvas_y;
    if (x >= (int32_t)(u->canvas_x + u->canvas_width))
        x = (int32_t)(u->canvas_x + u->canvas_width - 1u);
    if (y >= (int32_t)(u->canvas_y + u->canvas_height))
        y = (int32_t)(u->canvas_y + u->canvas_height - 1u);
    cx = ((uint32_t)x - u->canvas_x) / u->scale;
    cy = ((uint32_t)y - u->canvas_y) / u->scale;
    if (cx >= u->frontend->canvas->width) cx = u->frontend->canvas->width - 1u;
    if (cy >= u->frontend->canvas->height) cy = u->frontend->canvas->height - 1u;
    return pros_paint_frontend_pointer_up(u->frontend, (int32_t)cx, (int32_t)cy);
}

int pros_paint_ui_key(struct pros_paint_ui *u, char key, int control)
{
    if (!valid(u)) return PROS_PAINT_EINVAL;
    if (control && (key == 'z' || key == 'Z'))
        return pros_paint_frontend_undo(u->frontend);
    if (control && (key == 'y' || key == 'Y'))
        return pros_paint_frontend_redo(u->frontend);
    switch (key) {
    case 'b': case 'B': return pros_paint_frontend_set_tool(u->frontend, PROS_PAINT_TOOL_PENCIL);
    case 'l': case 'L': return pros_paint_frontend_set_tool(u->frontend, PROS_PAINT_TOOL_LINE);
    case 'r': case 'R': return pros_paint_frontend_set_tool(u->frontend, PROS_PAINT_TOOL_RECTANGLE);
    case 'e': case 'E': return pros_paint_frontend_set_tool(u->frontend, PROS_PAINT_TOOL_ELLIPSE);
    case 'f': case 'F': return pros_paint_frontend_set_tool(u->frontend, PROS_PAINT_TOOL_FILL);
    case '+': if (u->frontend->brush_width < 128u)
                  return pros_paint_frontend_set_brush_width(u->frontend, u->frontend->brush_width + 1u);
              return PROS_PAINT_OK;
    case '-': if (u->frontend->brush_width > 1u)
                  return pros_paint_frontend_set_brush_width(u->frontend, u->frontend->brush_width - 1u);
              return PROS_PAINT_OK;
    default: return PROS_PAINT_EINVAL;
    }
}
