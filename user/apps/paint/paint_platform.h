#ifndef PROSENJIT_PAINT_PLATFORM_H
#define PROSENJIT_PAINT_PLATFORM_H

#include <stdint.h>

/*
 * Versioned boundary for a future ProsenjitOS adapter.
 * No implementation is provided until the OS exposes real userspace display,
 * input, process-lifecycle, and permission-brokered VFS services.
 */
#define PROS_PAINT_PLATFORM_ABI_VERSION 1u

enum pros_paint_event_type {
    PROS_PAINT_EVENT_NONE = 0,
    PROS_PAINT_EVENT_POINTER_DOWN,
    PROS_PAINT_EVENT_POINTER_UP,
    PROS_PAINT_EVENT_KEY
};

struct pros_paint_event {
    uint32_t type;
    int32_t x, y;
    uint32_t key;
    uint32_t modifiers;
};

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

/* Adapters must validate all returned dimensions, paths, and event fields. */
#endif
