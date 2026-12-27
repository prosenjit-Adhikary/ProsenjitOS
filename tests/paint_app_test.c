#include "../user/apps/paint/paint_app.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "paint app check failed at %s:%d: %s\n", __FILE__, __LINE__, #x); return EXIT_FAILURE; } } while (0)

struct mock_platform {
    uint32_t surface[320u * 240u];
    struct pros_paint_event events[8];
    uint32_t event_count, event_index, presents;
    int open_result, save_result;
    const char *open_path, *save_path;
};

static int mock_acquire(void *context, uint32_t **pixels, uint32_t *width,
                        uint32_t *height, uint32_t *stride)
{
    struct mock_platform *mock = context;
    *pixels = mock->surface;
    *width = 320u;
    *height = 240u;
    *stride = 320u;
    return 0;
}

static int mock_present(void *context, const uint32_t *pixels, uint32_t width,
                        uint32_t height, uint32_t stride)
{
    struct mock_platform *mock = context;
    if (!pixels || width != 320u || height != 240u || stride != 320u)
        return -1;
    ++mock->presents;
    return 0;
}

static int mock_next_event(void *context, struct pros_paint_event *event)
{
    struct mock_platform *mock = context;
    if (mock->event_index >= mock->event_count) return 0;
    *event = mock->events[mock->event_index++];
    return 1;
}

static int mock_choose_open(void *context, char *path, uint32_t capacity)
{
    struct mock_platform *mock = context;
    if (mock->open_result != 0) return mock->open_result;
    if (!mock->open_path || strlen(mock->open_path) >= capacity) return -1;
    strcpy(path, mock->open_path);
    return 0;
}

static int mock_choose_save(void *context, char *path, uint32_t capacity)
{
    struct mock_platform *mock = context;
    if (mock->save_result != 0) return mock->save_result;
    if (!mock->save_path || strlen(mock->save_path) >= capacity) return -1;
    strcpy(path, mock->save_path);
    return 0;
}

int main(void)
{
    struct pros_paint_app app;
    struct pros_paint_canvas imported;
    struct mock_platform mock;
    struct pros_paint_platform platform;
    uint32_t surface[320u * 240u];
    const char *path = "paint_app_roundtrip.bmp";
    const char *other_path = "paint_app_different_size.bmp";
    const char *adapter_open_path = "paint_adapter_open.bmp";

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

    memset(&mock, 0, sizeof(mock));
    memset(&platform, 0, sizeof(platform));
    platform.abi_version = PROS_PAINT_PLATFORM_ABI_VERSION;
    platform.context = &mock;
    platform.acquire_surface = mock_acquire;
    platform.present = mock_present;
    platform.next_event = mock_next_event;
    platform.choose_open_path = mock_choose_open;
    platform.choose_save_path = mock_choose_save;
    mock.save_path = "paint_adapter_saved.bmp";
    mock.events[0] = (struct pros_paint_event){.type = PROS_PAINT_EVENT_POINTER_DOWN,
        .x = 5, .y = 10}; /* toolbar click */
    mock.events[1] = (struct pros_paint_event){.type = PROS_PAINT_EVENT_POINTER_UP,
        .x = 5, .y = 10}; /* release without an active canvas stroke */
    mock.events[2] = (struct pros_paint_event){.type = PROS_PAINT_EVENT_POINTER_DOWN,
        .x = 150, .y = 150};
    mock.events[3] = (struct pros_paint_event){.type = PROS_PAINT_EVENT_POINTER_UP,
        .x = 170, .y = 150};
    mock.events[4] = (struct pros_paint_event){.type = PROS_PAINT_EVENT_KEY,
        .key = 's', .modifiers = PROS_PAINT_MOD_CONTROL};
    mock.events[5] = (struct pros_paint_event){.type = PROS_PAINT_EVENT_QUIT};
    mock.event_count = 6u;
    CHECK(pros_paint_app_run(&platform, 32u, 24u, 0xffffffffu) == PROS_PAINT_OK);
    CHECK(mock.presents == 6u);
    remove(mock.save_path);

    {
        struct pros_paint_canvas source;
        CHECK(pros_paint_init(&source, 20u, 10u, 0xff123456u) == PROS_PAINT_OK);
        CHECK(pros_paint_save_bmp(&source, adapter_open_path) == PROS_PAINT_OK);
        pros_paint_destroy(&source);
    }
    mock.event_index = 0u;
    mock.event_count = 2u;
    mock.open_path = adapter_open_path;
    mock.events[0] = (struct pros_paint_event){.type = PROS_PAINT_EVENT_KEY,
        .key = 'o', .modifiers = PROS_PAINT_MOD_CONTROL};
    mock.events[1] = (struct pros_paint_event){.type = PROS_PAINT_EVENT_QUIT};
    mock.presents = 0u;
    CHECK(pros_paint_app_run(&platform, 32u, 24u, 0xffffffffu) == PROS_PAINT_OK);
    CHECK(mock.presents == 2u);
    remove(adapter_open_path);

    mock.event_index = 0u;
    mock.event_count = 1u;
    mock.events[0] = (struct pros_paint_event){.type = PROS_PAINT_EVENT_KEY,
        .key = 'o', .modifiers = PROS_PAINT_MOD_CONTROL};
    mock.open_path = "paint_missing_file.bmp";
    CHECK(pros_paint_app_run(&platform, 32u, 24u, 0xffffffffu) == PROS_PAINT_EIO);

    platform.abi_version++;
    CHECK(pros_paint_app_run(&platform, 32u, 24u, 0xffffffffu) == PROS_PAINT_EINVAL);
    return EXIT_SUCCESS;
}
