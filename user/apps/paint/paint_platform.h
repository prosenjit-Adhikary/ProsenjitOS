#ifndef PROSENJIT_PAINT_PLATFORM_H
#define PROSENJIT_PAINT_PLATFORM_H

#include <stdint.h>

#define PROS_PAINT_PLATFORM_ABI_VERSION 1u
#define PROS_PAINT_MOD_CONTROL 0x00000001u
#define PROS_PAINT_PATH_CAPACITY 1024u

enum pros_paint_event_type {
    PROS_PAINT_EVENT_NONE = 0,
    PROS_PAINT_EVENT_POINTER_DOWN,
    PROS_PAINT_EVENT_POINTER_UP,
    PROS_PAINT_EVENT_KEY,
    PROS_PAINT_EVENT_QUIT
};

struct pros_paint_event {
    uint32_t type;
    int32_t x, y;
    uint32_t key;
    uint32_t modifiers;
};

/*
 * Adapter contract:
 * - acquire_surface/present return 0 on success, negative on failure.
 * - next_event blocks and returns 1 for one event, 0 for clean shutdown,
 *   and a negative value on failure.
 * - choose_open_path/choose_save_path return 0 for a NUL-terminated path,
 *   1 when the user cancels, and a negative value on failure.
 * - The surface remains valid and writable until pros_paint_app_run returns.
 * - All callbacks execute synchronously on the app thread.
 */
struct pros_paint_platform {
    uint32_t abi_version;
    void *context;
    int (*acquire_surface)(void *context, uint32_t **pixels,
                           uint32_t *width, uint32_t *height,
                           uint32_t *stride);
    int (*present)(void *context, const uint32_t *pixels,
                   uint32_t width, uint32_t height, uint32_t stride);
    int (*next_event)(void *context, struct pros_paint_event *event);
    int (*choose_open_path)(void *context, char *path, uint32_t capacity);
    int (*choose_save_path)(void *context, char *path, uint32_t capacity);
};

#endif
