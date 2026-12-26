#ifndef PROSENJIT_PAINT_UI_H
#define PROSENJIT_PAINT_UI_H

#include <stdint.h>
#include "paint_frontend.h"

/* Host-testable native Paint UI model. The caller owns the XRGB8888 surface. */
struct pros_paint_ui {
    struct pros_paint_frontend *frontend;
    uint32_t *surface;
    uint32_t width, height, stride;
    uint32_t canvas_x, canvas_y, canvas_width, canvas_height, scale;
    int drawing;
};

int pros_paint_ui_init(struct pros_paint_ui *, struct pros_paint_frontend *,
                       uint32_t *, uint32_t, uint32_t, uint32_t);
int pros_paint_ui_render(struct pros_paint_ui *);
int pros_paint_ui_pointer_down(struct pros_paint_ui *, int32_t, int32_t);
int pros_paint_ui_pointer_up(struct pros_paint_ui *, int32_t, int32_t);
int pros_paint_ui_key(struct pros_paint_ui *, char key, int control);

#endif
