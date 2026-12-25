#include "dml_runtime.h"
#include "dml_session_group.h"
#include "dml_service.h"

#include <stdio.h>
#include <string.h>
#include <pthread.h>

#define CHECK(condition, code) do { \
    if (!(condition)) { \
        (void)fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); \
        return (code); \
    } \
} while (0)

struct mock_backend {
    char starts[32][PROS_DML_ID_MAX];
    char stops[32][PROS_DML_ID_MAX];
    uint32_t start_count;
    uint32_t stop_count;
    uint32_t suspend_count;
    uint32_t resume_count;
    uint64_t next_handle;
    const char *fail_start_id;
    const char *fail_stop_id;
    int fail_start_once;
    int fail_stop_once;
    int fail_suspend_once;
    int fail_resume_once;
    int poll_crash_once;
    uint32_t poll_count;
    int return_zero_handle_once;
    int publish_handle_on_failed_start;
    struct pros_dml_runtime *reentry_runtime;
    struct pros_dml_runtime reentry_before;
    struct pros_dml_runtime *reentry_other_runtime;
    int reenter_other_init_once;
    int reentry_other_init_result;
    int reentry_other_init_preserved;
    int reenter_active_once;
    int reentry_active_result;
    int reentry_active_preserved;
    struct pros_dml_manager *reentry_manager;
    const struct pros_dml_runtime_ops *reentry_ops;
    int reenter_init_once;
    int reenter_start_once;
    int reenter_stop_once;
    int reentry_init_result;
    int reentry_start_result;
    int reentry_stop_result;
    int reentry_init_preserved;
};

static int mock_start(const struct pros_dml_manifest *manifest,
                      uint64_t *handle, void *opaque)
{
    struct mock_backend *mock = opaque;

    if (!manifest || !handle || !mock ||
        mock->start_count >= 32u)
        return -77;
    (void)snprintf(mock->starts[mock->start_count],
                   sizeof(mock->starts[mock->start_count]), "%s",
                   manifest->id);
    ++mock->start_count;
    if (mock->reenter_init_once && mock->reentry_runtime &&
        mock->reentry_manager && mock->reentry_ops) {
        mock->reenter_init_once = 0;
        mock->reentry_before = *mock->reentry_runtime;
        mock->reentry_init_result = pros_dml_runtime_init(
            mock->reentry_runtime, mock->reentry_manager,
            mock->reentry_ops, mock);
        mock->reentry_init_preserved =
            memcmp(&mock->reentry_before, mock->reentry_runtime,
                   sizeof(mock->reentry_before)) == 0;
    }
    if (mock->reenter_other_init_once && mock->reentry_other_runtime &&
        mock->reentry_manager && mock->reentry_ops) {
        struct pros_dml_runtime before = *mock->reentry_other_runtime;
        mock->reenter_other_init_once = 0;
        mock->reentry_other_init_result = pros_dml_runtime_init(
            mock->reentry_other_runtime, mock->reentry_manager,
            mock->reentry_ops, mock);
        mock->reentry_other_init_preserved =
            memcmp(&before, mock->reentry_other_runtime, sizeof(before)) == 0;
    }
    if (mock->reenter_active_once && mock->reentry_runtime) {
        const char *active = "unchanged";
        mock->reenter_active_once = 0;
        mock->reentry_active_result =
            pros_dml_runtime_active(mock->reentry_runtime, &active);
        mock->reentry_active_preserved = strcmp(active, "unchanged") == 0;
    }
    if (mock->reenter_start_once && mock->reentry_runtime) {
        mock->reenter_start_once = 0;
        mock->reentry_start_result =
            pros_dml_runtime_stop(mock->reentry_runtime);
    }
    if (mock->fail_start_once && mock->fail_start_id &&
        strcmp(mock->fail_start_id, manifest->id) == 0) {
        mock->fail_start_once = 0;
        if (mock->publish_handle_on_failed_start) {
            mock->publish_handle_on_failed_start = 0;
            *handle = ++mock->next_handle;
        }
        return -77;
    }
    if (mock->return_zero_handle_once) {
        mock->return_zero_handle_once = 0;
        return 0;
    }
    *handle = ++mock->next_handle;
    return 0;
}

static int mock_stop(const struct pros_dml_manifest *manifest,
                     uint64_t handle, void *opaque)
{
    struct mock_backend *mock = opaque;

    (void)handle;
    if (!manifest || !mock || mock->stop_count >= 32u)
        return -77;
    (void)snprintf(mock->stops[mock->stop_count],
                   sizeof(mock->stops[mock->stop_count]), "%s",
                   manifest->id);
    ++mock->stop_count;
    if (mock->reenter_stop_once && mock->reentry_runtime) {
        mock->reenter_stop_once = 0;
        mock->reentry_stop_result =
            pros_dml_runtime_start(mock->reentry_runtime, "session");
    }
    if (mock->fail_stop_once && mock->fail_stop_id &&
        strcmp(mock->fail_stop_id, manifest->id) == 0) {
        mock->fail_stop_once = 0;
        return -77;
    }
    return 0;
}

static int mock_poll(const struct pros_dml_manifest *manifest,
                     uint64_t handle, void *opaque)
{
    struct mock_backend *mock = opaque;
    if (!manifest || !mock || handle == 0u)
        return PROS_DML_EINVAL;
    ++mock->poll_count;
    if (mock->poll_crash_once) {
        mock->poll_crash_once = 0;
        return PROS_DML_ECHILD_EXITED;
    }
    return PROS_DML_OK;
}

static int mock_suspend(const struct pros_dml_manifest *manifest,
                         uint64_t handle, void *opaque)
{
    struct mock_backend *mock = opaque;
    if (!manifest || !mock || handle == 0u)
        return PROS_DML_EINVAL;
    ++mock->suspend_count;
    if (mock->fail_suspend_once) {
        mock->fail_suspend_once = 0;
        return PROS_DML_EAGAIN;
    }
    return PROS_DML_OK;
}

static int mock_resume(const struct pros_dml_manifest *manifest,
                       uint64_t handle, void *opaque)
{
    struct mock_backend *mock = opaque;
    if (!manifest || !mock || handle == 0u)
        return PROS_DML_EINVAL;
    ++mock->resume_count;
    if (mock->fail_resume_once) {
        mock->fail_resume_once = 0;
        return PROS_DML_EAGAIN;
    }
    return PROS_DML_OK;
}

static int expect_event(struct pros_dml_runtime *runtime,
                        uint32_t type, uint64_t sequence,
                        uint64_t generation, int status,
                        const char *desktop_id)
{
    struct pros_dml_runtime_event event;
    if (pros_dml_runtime_event_next(runtime, &event) != PROS_DML_OK)
        return 0;
    return event.runtime_cookie == runtime->instance_cookie &&
        event.type == type && event.sequence == sequence &&
        event.session_generation == generation &&
        event.status == status &&
        strcmp(event.desktop_id, desktop_id) == 0;
}

static void drain_events(struct pros_dml_runtime *runtime)
{
    struct pros_dml_runtime_event event;
    while (pros_dml_runtime_event_next(runtime, &event) == PROS_DML_OK) {
    }
}

static int drain_service_events(
    struct pros_dml_service *service,
    uint64_t session_handle)
{
    struct pros_dml_runtime_event event;
    int rc;
    do {
        rc = pros_dml_service_event_next(service, session_handle, &event);
    } while (rc == PROS_DML_OK);
    return rc == PROS_DML_ENOENT ? 0 : -1;
}

struct service_event_capture {
    struct pros_dml_service *service;
    uint32_t count;
    uint32_t types[16];
    uint32_t query_done;
    uint32_t active_count;
    int active_query_rc;
};

static void capture_service_event(
    const struct pros_dml_runtime_event *event, void *opaque)
{
    struct service_event_capture *capture =
        (struct service_event_capture *)opaque;
    if (!capture || !event)
        return;
    if (capture->count < sizeof(capture->types) / sizeof(capture->types[0]))
        capture->types[capture->count] = event->type;
    if (capture->count != UINT32_MAX)
        ++capture->count;

    /*
     * The event consumer is deliberately re-entrant: event callbacks must run
     * after the service gate has been released.
     */
    if (!capture->query_done && capture->service) {
        capture->active_query_rc = pros_dml_service_active_count(
            capture->service, &capture->active_count);
        capture->query_done = 1u;
    }
}

struct service_loop_probe {
    uint64_t ticks[4];
    uint32_t frequencies[4];
    uint32_t clock_count;
    uint32_t yield_count;
    uint32_t continue_count;
    uint32_t continue_limit;
};

static int service_loop_clock(
    void *opaque, uint64_t *ticks_out, uint32_t *frequency_hz_out)
{
    struct service_loop_probe *probe = opaque;
    if (!probe || !ticks_out || !frequency_hz_out ||
        probe->clock_count >= 4u)
        return PROS_DML_EBACKEND;
    *ticks_out = probe->ticks[probe->clock_count];
    *frequency_hz_out = probe->frequencies[probe->clock_count];
    ++probe->clock_count;
    return PROS_DML_OK;
}

static int service_loop_yield(void *opaque)
{
    struct service_loop_probe *probe = opaque;
    if (!probe || probe->yield_count == UINT32_MAX)
        return PROS_DML_EBACKEND;
    ++probe->yield_count;
    return PROS_DML_OK;
}

static int service_loop_continue(void *opaque)
{
    struct service_loop_probe *probe = opaque;
    if (!probe || probe->continue_count == UINT32_MAX)
        return -1;
    return probe->continue_count++ < probe->continue_limit ? 1 : 0;
}

static struct pros_dml_manifest make_manifest(const char *id,
                                               const char *dependency)
{
    struct pros_dml_manifest manifest = {0};

    manifest.struct_size = (uint32_t)sizeof(manifest);
    manifest.abi_version = PROS_DML_ABI_VERSION;
    (void)snprintf(manifest.id, sizeof(manifest.id), "%s", id);
    (void)snprintf(manifest.entry_point, sizeof(manifest.entry_point),
                   "bin/%s", id);
    if (dependency) {
        manifest.dependency_count = 1u;
        (void)snprintf(manifest.dependencies[0],
                       sizeof(manifest.dependencies[0]), "%s", dependency);
    }
    return manifest;
}

struct runtime_concurrency_probe {
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    int callback_entered;
    int release_callback;
    struct pros_dml_runtime *runtime;
    int start_result;
    int query_result;
};

static int concurrency_blocking_start(
    const struct pros_dml_manifest *manifest, uint64_t *handle, void *opaque)
{
    struct runtime_concurrency_probe *probe = opaque;
    if (!manifest || !handle || !probe)
        return PROS_DML_EINVAL;
    if (pthread_mutex_lock(&probe->mutex) != 0)
        return PROS_DML_EBACKEND;
    probe->callback_entered = 1;
    (void)pthread_cond_broadcast(&probe->condition);
    while (!probe->release_callback) {
        if (pthread_cond_wait(&probe->condition, &probe->mutex) != 0) {
            (void)pthread_mutex_unlock(&probe->mutex);
            return PROS_DML_EBACKEND;
        }
    }
    (void)pthread_mutex_unlock(&probe->mutex);
    *handle = 1u;
    return PROS_DML_OK;
}

static int concurrency_blocking_stop(
    const struct pros_dml_manifest *manifest, uint64_t handle, void *opaque)
{
    (void)opaque;
    return manifest && handle != 0u ? PROS_DML_OK : PROS_DML_EINVAL;
}

static void *concurrency_start_thread(void *opaque)
{
    struct runtime_concurrency_probe *probe = opaque;
    probe->start_result = pros_dml_runtime_start(probe->runtime, "session");
    return 0;
}

static void *concurrency_query_thread(void *opaque)
{
    struct runtime_concurrency_probe *probe = opaque;
    const char *active = 0;
    probe->query_result = pros_dml_runtime_active(probe->runtime, &active);
    return 0;
}

static struct pros_dml_session_ref preserved_ref_for_reinit;

static int run_runtime_concurrency_regression(void)
{
    struct pros_dml_manager manager;
    struct pros_dml_runtime runtime = {0};
    struct pros_dml_manifest manifest = make_manifest("session", 0);
    struct pros_dml_runtime_ops ops = {
        concurrency_blocking_start, concurrency_blocking_stop, 0, 0, 0
    };
    struct runtime_concurrency_probe probe = {
        PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER,
        0, 0, &runtime, PROS_DML_ESTATE, PROS_DML_OK
    };
    pthread_t starter, querier;

    if (pros_dml_init(&manager, 0u) != PROS_DML_OK ||
        pros_dml_register(&manager, &manifest) != PROS_DML_OK ||
        pros_dml_runtime_init(&runtime, &manager, &ops, &probe) != PROS_DML_OK)
        return 1;
    if (pthread_create(&starter, 0, concurrency_start_thread, &probe) != 0)
        return 2;

    if (pthread_mutex_lock(&probe.mutex) != 0)
        return 3;
    while (!probe.callback_entered) {
        if (pthread_cond_wait(&probe.condition, &probe.mutex) != 0) {
            (void)pthread_mutex_unlock(&probe.mutex);
            return 4;
        }
    }
    (void)pthread_mutex_unlock(&probe.mutex);

    if (pthread_create(&querier, 0, concurrency_query_thread, &probe) != 0) {
        (void)pthread_mutex_lock(&probe.mutex);
        probe.release_callback = 1;
        (void)pthread_cond_broadcast(&probe.condition);
        (void)pthread_mutex_unlock(&probe.mutex);
        (void)pthread_join(starter, 0);
        return 5;
    }
    (void)pthread_join(querier, 0);
    if (pthread_mutex_lock(&probe.mutex) != 0)
        return 6;
    probe.release_callback = 1;
    (void)pthread_cond_broadcast(&probe.condition);
    (void)pthread_mutex_unlock(&probe.mutex);
    (void)pthread_join(starter, 0);

    int result = (probe.start_result == PROS_DML_OK &&
                  probe.query_result == PROS_DML_ESTATE &&
                  pros_dml_runtime_stop(&runtime) == PROS_DML_OK) ? 0 : 7;
    (void)pthread_cond_destroy(&probe.condition);
    (void)pthread_mutex_destroy(&probe.mutex);
    return result;
}

int main(void)
{
    struct pros_dml_manager manager;
    struct pros_dml_runtime runtime = {0};
    struct pros_dml_runtime other_runtime = {0};
    struct pros_dml_runtime_ops ops = { mock_start, mock_stop, 0, 0, 0 };
    struct mock_backend mock = {0};
    struct pros_dml_manifest manifest;
    const char *active = 0;
    enum pros_dml_session_state state;

    CHECK(pros_dml_init(&manager, 0u) == PROS_DML_OK, 1);
    {
        struct pros_dml_manager malformed_manager = manager;
        struct pros_dml_runtime malformed_runtime = {0};

        /* A claimed registry slot must actually be registered. */
        malformed_manager.count = 1u;
        CHECK(pros_dml_runtime_init(&malformed_runtime, &malformed_manager,
                                    &ops, &mock) == PROS_DML_EINVAL, 1);

        /* No registration may exist beyond the published count. */
        malformed_manager = manager;
        malformed_manager.entries[PROS_DML_MAX_DESKTOPS - 1u].registered = 1u;
        CHECK(pros_dml_runtime_init(&malformed_runtime, &malformed_manager,
                                    &ops, &mock) == PROS_DML_EINVAL, 1);

        /* Count zero must not hide garbage in an unregistered manifest slot. */
        malformed_manager = manager;
        malformed_manager.entries[0].manifest.id[0] = 'x';
        CHECK(pros_dml_runtime_init(&malformed_runtime, &malformed_manager,
                                    &ops, &mock) == PROS_DML_EINVAL, 1);
    }
    manifest = make_manifest("session", "graphics");
    CHECK(pros_dml_register(&manager, &manifest) == PROS_DML_OK, 2);
    manifest = make_manifest("graphics", "base");
    CHECK(pros_dml_register(&manager, &manifest) == PROS_DML_OK, 3);
    manifest = make_manifest("base", 0);
    CHECK(pros_dml_register(&manager, &manifest) == PROS_DML_OK, 4);
    manifest = make_manifest("unused", 0);
    CHECK(pros_dml_register(&manager, &manifest) == PROS_DML_OK, 4);
    {
        struct pros_dml_manager failed_manager = manager;
        struct pros_dml_manager running_manager = manager;
        struct pros_dml_runtime untouched_runtime = {0};
        struct pros_dml_runtime before_runtime = untouched_runtime;

        CHECK(pros_dml_transition(&failed_manager, "unused",
                                  PROS_DML_SESSION_STARTING) == PROS_DML_OK, 5);
        CHECK(pros_dml_transition(&failed_manager, "unused",
                                  PROS_DML_SESSION_FAILED) == PROS_DML_OK, 5);
        CHECK(pros_dml_runtime_init(&untouched_runtime, &failed_manager,
                                    &ops, &mock) == PROS_DML_ESTATE, 5);
        CHECK(memcmp(&untouched_runtime, &before_runtime,
                     sizeof(untouched_runtime)) == 0, 5);

        CHECK(pros_dml_transition(&running_manager, "unused",
                                  PROS_DML_SESSION_STARTING) == PROS_DML_OK, 5);
        CHECK(pros_dml_transition(&running_manager, "unused",
                                  PROS_DML_SESSION_RUNNING) == PROS_DML_OK, 5);
        CHECK(pros_dml_runtime_init(&untouched_runtime, &running_manager,
                                    &ops, &mock) == PROS_DML_ESTATE, 5);
        CHECK(memcmp(&untouched_runtime, &before_runtime,
                     sizeof(untouched_runtime)) == 0, 5);
    }
    CHECK(pros_dml_runtime_init(&runtime, &manager, &ops, &mock) ==
          PROS_DML_OK, 5);
    {
        char unterminated_id[PROS_DML_ID_MAX];
        uint32_t starts_before = mock.start_count;
        memset(unterminated_id, 'x', sizeof(unterminated_id));
        CHECK(pros_dml_runtime_start(&runtime, unterminated_id) ==
              PROS_DML_EINVAL, 51);
        CHECK(mock.start_count == starts_before &&
              runtime.session_generation == 0u, 51);
    }

    /* A failed middle dependency must roll back already-started prerequisites. */
    mock.fail_start_id = "graphics";
    mock.fail_start_once = 1;
    /* A string literal is a valid NUL-terminated ID; do not read past it. */
    CHECK(pros_dml_runtime_start(&runtime, "session") == -77, 6);
    CHECK(mock.start_count == 2u, 6);
    CHECK(strcmp(mock.starts[0], "base") == 0, 6);
    CHECK(strcmp(mock.starts[1], "graphics") == 0, 6);
    CHECK(mock.stop_count == 1u &&
          strcmp(mock.stops[0], "base") == 0, 6);
    CHECK(pros_dml_get_state(&manager, "base", &state) == PROS_DML_OK &&
          state == PROS_DML_SESSION_STOPPED, 6);
    CHECK(pros_dml_get_state(&manager, "graphics", &state) == PROS_DML_OK &&
          state == PROS_DML_SESSION_FAILED, 6);
    CHECK(pros_dml_runtime_active(&runtime, &active) == PROS_DML_ENOENT, 6);
    CHECK(expect_event(&runtime, PROS_DML_EVENT_SESSION_STARTING,
                       1u, 1u, PROS_DML_OK, "session"), 6);
    CHECK(expect_event(&runtime, PROS_DML_EVENT_SESSION_START_FAILED,
                       2u, 1u, -77, "session"), 6);
    {
        struct pros_dml_runtime_event event;
        CHECK(pros_dml_runtime_event_next(&runtime, &event) == PROS_DML_ENOENT, 6);
    }

    /* A cleanly rolled-back launch can be retried. */
    mock.fail_start_id = 0;
    CHECK(pros_dml_runtime_start(&runtime, "session") == PROS_DML_OK, 7);
    CHECK(mock.start_count == 5u, 7);
    CHECK(strcmp(mock.starts[2], "base") == 0, 7);
    CHECK(strcmp(mock.starts[3], "graphics") == 0, 7);
    CHECK(strcmp(mock.starts[4], "session") == 0, 7);
    CHECK(pros_dml_runtime_active(&runtime, &active) == PROS_DML_OK &&
          strcmp(active, "session") == 0, 7);
    CHECK(expect_event(&runtime, PROS_DML_EVENT_SESSION_STARTING,
                       3u, 2u, PROS_DML_OK, "session"), 7);
    CHECK(expect_event(&runtime, PROS_DML_EVENT_SESSION_STARTED,
                       4u, 2u, PROS_DML_OK, "session"), 7);
    {
        struct pros_dml_manager saved_manager = manager;

        /* A manager mutated after runtime init must not be acted upon. */
        manager.count--;
        CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_EINVAL, 7);
        manager = saved_manager;
    }
    {
        struct pros_dml_runtime corrupt_runtime = runtime;
        corrupt_runtime.active_root = 3u; /* Registered, but not in this session. */
        CHECK(pros_dml_runtime_active(&corrupt_runtime, &active) ==
              PROS_DML_EINVAL, 7);
        corrupt_runtime = runtime;
        corrupt_runtime.active_root = runtime.active_order[0];
        /* A tracked dependency must never be reported as the desktop root. */
        CHECK(pros_dml_runtime_active(&corrupt_runtime, &active) ==
              PROS_DML_EINVAL, 7);
    }
    {
        struct pros_dml_manager corrupt_manager = manager;
        struct pros_dml_runtime corrupt_runtime = runtime;
        corrupt_runtime.manager = &corrupt_manager;
        CHECK(pros_dml_transition(&corrupt_manager, "base",
                                  PROS_DML_SESSION_FAILED) == PROS_DML_OK, 7);
        /* A failed dependency means the desktop is not a healthy active session. */
        CHECK(pros_dml_runtime_active(&corrupt_runtime, &active) ==
              PROS_DML_ESTATE, 7);
    }
    {
        struct pros_dml_runtime corrupt_runtime = runtime;
        uint32_t inactive = PROS_DML_MAX_DESKTOPS - 1u;
        uint32_t stops_before = mock.stop_count;
        corrupt_runtime.process_handles[inactive] = 0xBADu;
        CHECK(pros_dml_runtime_stop(&corrupt_runtime) == PROS_DML_EINVAL, 7);
        CHECK(mock.stop_count == stops_before, 7);
    }
    {
        struct pros_dml_runtime corrupt_runtime = runtime;
        corrupt_runtime.active_order[0] = PROS_DML_MAX_DESKTOPS;
        CHECK(pros_dml_runtime_stop(&corrupt_runtime) == PROS_DML_EINVAL, 7);
    }
    {
        struct pros_dml_runtime corrupt_runtime = runtime;
        uint32_t stops_before = mock.stop_count;
        corrupt_runtime.process_handles[corrupt_runtime.active_order[0]] =
            PROS_DML_INVALID_PROCESS_HANDLE;
        CHECK(pros_dml_runtime_stop(&corrupt_runtime) == PROS_DML_EINVAL, 7);
        CHECK(mock.stop_count == stops_before, 7);
    }
    {
        struct pros_dml_runtime second_runtime = {0};
        CHECK(pros_dml_runtime_init(&second_runtime, &manager, &ops, &mock) ==
              PROS_DML_ESTATE, 7);
    }

    /* Failed shutdown keeps the remaining session tracked for a safe retry. */
    mock.fail_stop_id = "session";
    mock.fail_stop_once = 1;
    CHECK(pros_dml_runtime_stop(&runtime) == -77, 8);
    CHECK(expect_event(&runtime, PROS_DML_EVENT_SESSION_STOPPING,
                       5u, 2u, PROS_DML_OK, "session"), 8);
    CHECK(expect_event(&runtime, PROS_DML_EVENT_SESSION_STOP_FAILED,
                       6u, 2u, -77, "session"), 8);
    CHECK(pros_dml_get_state(&manager, "session", &state) == PROS_DML_OK &&
          state == PROS_DML_SESSION_FAILED, 8);
    CHECK(pros_dml_runtime_active(&runtime, &active) == PROS_DML_ESTATE, 8);
    CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 9);
    CHECK(expect_event(&runtime, PROS_DML_EVENT_SESSION_STOPPING,
                       7u, 2u, PROS_DML_OK, "session"), 9);
    CHECK(expect_event(&runtime, PROS_DML_EVENT_SESSION_STOPPED,
                       8u, 2u, PROS_DML_OK, "session"), 9);
    CHECK(pros_dml_runtime_active(&runtime, &active) == PROS_DML_ENOENT, 9);
    CHECK(pros_dml_get_state(&manager, "session", &state) == PROS_DML_OK &&
          state == PROS_DML_SESSION_STOPPED, 9);
    CHECK(pros_dml_get_state(&manager, "graphics", &state) == PROS_DML_OK &&
          state == PROS_DML_SESSION_STOPPED, 9);
    CHECK(pros_dml_get_state(&manager, "base", &state) == PROS_DML_OK &&
          state == PROS_DML_SESSION_STOPPED, 9);
    CHECK(mock.stop_count == 5u, 9);
    CHECK(strcmp(mock.stops[1], "session") == 0, 9);
    CHECK(strcmp(mock.stops[2], "session") == 0, 9);
    CHECK(strcmp(mock.stops[3], "graphics") == 0, 9);
    CHECK(strcmp(mock.stops[4], "base") == 0, 9);

    /* A rollback-stop failure must retain the live prerequisite for retry. */
    mock.fail_start_id = "graphics";
    mock.fail_start_once = 1;
    mock.fail_stop_id = "base";
    mock.fail_stop_once = 1;
    CHECK(pros_dml_runtime_start(&runtime, "session") == PROS_DML_EROLLBACK, 10);
    CHECK(pros_dml_runtime_active(&runtime, &active) == PROS_DML_ESTATE, 10);
    CHECK(pros_dml_get_state(&manager, "base", &state) == PROS_DML_OK &&
          state == PROS_DML_SESSION_FAILED, 10);
    CHECK(pros_dml_get_state(&manager, "graphics", &state) == PROS_DML_OK &&
          state == PROS_DML_SESSION_FAILED, 10);

    /* Cleanup retries the retained handle; a subsequent full launch is safe. */
    CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 11);
    drain_events(&runtime);
    CHECK(pros_dml_runtime_active(&runtime, &active) == PROS_DML_ENOENT, 11);
    mock.fail_start_id = 0;
    mock.fail_stop_id = 0;
    CHECK(pros_dml_runtime_start(&runtime, "session") == PROS_DML_OK, 12);
    CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 12);
    drain_events(&runtime);
    CHECK(pros_dml_get_state(&manager, "base", &state) == PROS_DML_OK &&
          state == PROS_DML_SESSION_STOPPED, 12);
    CHECK(pros_dml_get_state(&manager, "graphics", &state) == PROS_DML_OK &&
          state == PROS_DML_SESSION_STOPPED, 12);
    CHECK(pros_dml_get_state(&manager, "session", &state) == PROS_DML_OK &&
          state == PROS_DML_SESSION_STOPPED, 12);

    /* A backend must not report success without publishing a valid handle. */
    mock.return_zero_handle_once = 1;
    CHECK(pros_dml_runtime_start(&runtime, "session") == PROS_DML_EBACKEND, 13);
    CHECK(pros_dml_runtime_active(&runtime, &active) == PROS_DML_ENOENT, 13);
    drain_events(&runtime);
    CHECK(pros_dml_get_state(&manager, "base", &state) == PROS_DML_OK &&
          state == PROS_DML_SESSION_FAILED, 13);
    CHECK(pros_dml_runtime_start(&runtime, "session") == PROS_DML_OK, 14);
    CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 14);
    drain_events(&runtime);
    {
        struct pros_dml_runtime corrupt_runtime = runtime;
        corrupt_runtime.active_root = 0u; /* Root must clear with the last handle. */
        CHECK(pros_dml_runtime_active(&corrupt_runtime, &active) ==
              PROS_DML_EINVAL, 14);
    }
    CHECK(pros_dml_get_state(&manager, "base", &state) == PROS_DML_OK &&
          state == PROS_DML_SESSION_STOPPED, 14);

    /*
     * If a backend publishes a child handle and then reports a later launch
     * failure, the runtime must not orphan that child. Roll back the partial
     * child first, then its already-started prerequisites.
     */
    {
        uint32_t stops_before = mock.stop_count;
        mock.fail_start_id = "graphics";
        mock.fail_start_once = 1;
        mock.publish_handle_on_failed_start = 1;
        CHECK(pros_dml_runtime_start(&runtime, "session") == -77, 16);
        CHECK(mock.stop_count == stops_before + 2u, 16);
        CHECK(strcmp(mock.stops[stops_before], "graphics") == 0, 16);
        CHECK(strcmp(mock.stops[stops_before + 1u], "base") == 0, 16);
        CHECK(pros_dml_runtime_active(&runtime, &active) == PROS_DML_ENOENT, 16);
        CHECK(pros_dml_get_state(&manager, "graphics", &state) == PROS_DML_OK &&
              state == PROS_DML_SESSION_STOPPED, 16);
        CHECK(pros_dml_get_state(&manager, "base", &state) == PROS_DML_OK &&
              state == PROS_DML_SESSION_STOPPED, 16);
        mock.fail_start_id = 0;
        drain_events(&runtime);
    }

    /*
     * If cleanup of a partially launched child itself fails, retain that
     * handle and every still-live prerequisite. A later stop must retry the
     * failed child first, then clean up the prerequisite.
     */
    {
        uint32_t stops_before = mock.stop_count;
        mock.fail_start_id = "graphics";
        mock.fail_start_once = 1;
        mock.publish_handle_on_failed_start = 1;
        mock.fail_stop_id = "graphics";
        mock.fail_stop_once = 1;
        CHECK(pros_dml_runtime_start(&runtime, "session") ==
              PROS_DML_EROLLBACK, 17);
        CHECK(mock.stop_count == stops_before + 1u, 17);
        CHECK(strcmp(mock.stops[stops_before], "graphics") == 0, 17);
        CHECK(pros_dml_runtime_active(&runtime, &active) == PROS_DML_ESTATE, 17);
        CHECK(pros_dml_get_state(&manager, "graphics", &state) == PROS_DML_OK &&
              state == PROS_DML_SESSION_FAILED, 17);
        CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 17);
        CHECK(mock.stop_count == stops_before + 3u, 17);
        CHECK(strcmp(mock.stops[stops_before + 1u], "graphics") == 0, 17);
        CHECK(strcmp(mock.stops[stops_before + 2u], "base") == 0, 17);
        CHECK(pros_dml_runtime_active(&runtime, &active) == PROS_DML_ENOENT, 17);
        CHECK(pros_dml_get_state(&manager, "graphics", &state) == PROS_DML_OK &&
              state == PROS_DML_SESSION_STOPPED, 17);
        CHECK(pros_dml_get_state(&manager, "base", &state) == PROS_DML_OK &&
              state == PROS_DML_SESSION_STOPPED, 17);
        mock.fail_start_id = 0;
        mock.fail_stop_id = 0;
        drain_events(&runtime);
    }

    /*
     * The backend contract is synchronous and non-reentrant, Verify a backend
     * that accidentally calls back into the orchestrator cannot corrupt the
     * active order or reset the runtime while a callback is in flight.
     */
    mock.reentry_runtime = &runtime;
    mock.reentry_other_runtime = &other_runtime;
    mock.reentry_manager = &manager;
    mock.reentry_ops = &ops;
    mock.reenter_init_once = 1;
    mock.reenter_other_init_once = 1;
    mock.reenter_active_once = 1;
    mock.reenter_start_once = 1;
    CHECK(pros_dml_runtime_start(&runtime, "session") == PROS_DML_OK, 15);
    CHECK(mock.reentry_init_result == PROS_DML_ESTATE, 15);
    CHECK(mock.reentry_init_preserved == 1, 15);
    CHECK(mock.reentry_other_init_result == PROS_DML_ESTATE, 15);
    CHECK(mock.reentry_other_init_preserved == 1, 15);
    CHECK(mock.reentry_active_result == PROS_DML_ESTATE, 15);
    CHECK(mock.reentry_active_preserved == 1, 15);
    CHECK(mock.reentry_start_result == PROS_DML_ESTATE, 15);
    CHECK(mock.reenter_init_once == 0, 15);
    mock.reenter_stop_once = 1;
    CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 15);
    CHECK(mock.reentry_stop_result == PROS_DML_ESTATE, 15);
    CHECK(pros_dml_runtime_active(&runtime, &active) == PROS_DML_ENOENT, 15);
    drain_events(&runtime);

    /* A full event queue backpressures new sessions without side effects. */
    {
        struct pros_dml_runtime event_runtime = {0};
        struct mock_backend event_mock = {0};
        const uint32_t expected_types[4] = {
            PROS_DML_EVENT_SESSION_STARTING,
            PROS_DML_EVENT_SESSION_STARTED,
            PROS_DML_EVENT_SESSION_STOPPING,
            PROS_DML_EVENT_SESSION_STOPPED
        };
        CHECK(pros_dml_runtime_init(&event_runtime, &manager, &ops,
                                    &event_mock) == PROS_DML_OK, 18);
        for (uint64_t generation = 1u; generation <= 4u; ++generation) {
            CHECK(pros_dml_runtime_start(&event_runtime, "session") ==
                  PROS_DML_OK, 18);
            CHECK(pros_dml_runtime_stop(&event_runtime) == PROS_DML_OK, 18);
        }
        CHECK(event_runtime.event_count == PROS_DML_RUNTIME_EVENT_CAPACITY, 18);
        uint32_t starts_before = event_mock.start_count;
        CHECK(pros_dml_runtime_start(&event_runtime, "session") ==
              PROS_DML_ENOSPC, 18);
        CHECK(event_mock.start_count == starts_before &&
              event_runtime.active_count == 0u &&
              event_runtime.session_generation == 4u, 18);
        for (uint32_t i = 0u; i < PROS_DML_RUNTIME_EVENT_CAPACITY; ++i) {
            struct pros_dml_runtime_event event;
            CHECK(pros_dml_runtime_event_next(&event_runtime, &event) ==
                  PROS_DML_OK, 18);
            CHECK(event.runtime_cookie == event_runtime.instance_cookie &&
                  event.sequence == (uint64_t)i + 1u &&
                  event.session_generation == (uint64_t)(i / 4u) + 1u &&
                  event.type == expected_types[i % 4u] &&
                  event.status == PROS_DML_OK &&
                  strcmp(event.desktop_id, "session") == 0, 18);
        }
        {
            struct pros_dml_runtime_event event;
            CHECK(pros_dml_runtime_event_next(&event_runtime, &event) ==
                  PROS_DML_ENOENT, 18);
        }
        CHECK(pros_dml_runtime_start(&event_runtime, "session") ==
              PROS_DML_OK, 18);
        CHECK(pros_dml_runtime_stop(&event_runtime) == PROS_DML_OK, 18);
        drain_events(&event_runtime);
        {
            uint64_t previous_cookie = event_runtime.instance_cookie;
            memset(&event_runtime, 0, sizeof(event_runtime));
            CHECK(pros_dml_runtime_init(&event_runtime, &manager, &ops,
                                        &event_mock) == PROS_DML_OK, 18);
            CHECK(event_runtime.instance_cookie != previous_cookie &&
                  event_runtime.session_generation == 0u &&
                  event_runtime.next_event_sequence == 1u, 18);
        }
    }

    /*
     * Session references bind a live root to its runtime lifetime and
     * monotonically increasing generation; stop/restart invalidates old refs.
     */
    {
        struct pros_dml_session_ref first_ref;
        struct pros_dml_session_ref second_ref;
        struct pros_dml_session_ref untouched = {
            0xA5u, 0x5Au, 0x1234u, 0x5678u, 0x9ABCu
        };
        const struct pros_dml_session_ref untouched_before = untouched;

        CHECK(pros_dml_runtime_get_session_ref(&runtime, &untouched) ==
              PROS_DML_ENOENT, 24);
        CHECK(memcmp(&untouched, &untouched_before, sizeof(untouched)) == 0, 24);
        CHECK(pros_dml_runtime_start(&runtime, "session") == PROS_DML_OK, 24);
        CHECK(pros_dml_runtime_get_session_ref(&runtime, &first_ref) ==
              PROS_DML_OK, 24);
        CHECK(first_ref.session_id == runtime.active_root + 1u &&
              first_ref.session_id <= manager.count && first_ref.reserved == 0u &&
              first_ref.generation != 0u &&
              first_ref.runtime_cookie == runtime.instance_cookie &&
              first_ref.runtime_address == (uintptr_t)&runtime, 24);
        CHECK(pros_dml_runtime_validate_session_ref(&runtime, &first_ref) ==
              PROS_DML_OK, 24);
        {
            struct pros_dml_session_ref preserved = {
                0xA5u, 0x5Au, 0x1234u, 0x5678u, 0x9ABCu
            };
            const struct pros_dml_session_ref before = preserved;
            uint32_t saved_root = runtime.active_root;
            runtime.active_root = PROS_DML_NO_SELECTION;
            CHECK(pros_dml_runtime_get_session_ref(&runtime, &preserved) ==
                  PROS_DML_ESTATE, 24);
            CHECK(memcmp(&preserved, &before, sizeof(preserved)) == 0, 24);
            runtime.active_root = saved_root;
        }
        {
            struct pros_dml_session_ref malformed = first_ref;
            malformed.reserved = 1u;
            CHECK(pros_dml_runtime_validate_session_ref(&runtime, &malformed) ==
                  PROS_DML_EINVAL, 24);
            malformed = first_ref;
            malformed.generation = 0u;
            CHECK(pros_dml_runtime_validate_session_ref(&runtime, &malformed) ==
                  PROS_DML_EINVAL, 24);
            malformed = first_ref;
            malformed.session_id = first_ref.session_id == manager.count
                                      ? 1u : first_ref.session_id + 1u;
            CHECK(pros_dml_runtime_validate_session_ref(&runtime, &malformed) ==
                  PROS_DML_ESTALE, 24);
            malformed = first_ref;
            malformed.runtime_cookie ^= 1u;
            CHECK(pros_dml_runtime_validate_session_ref(&runtime, &malformed) ==
                  PROS_DML_ESTALE, 24);
            malformed = first_ref;
            malformed.runtime_address += 1u;
            CHECK(pros_dml_runtime_validate_session_ref(&runtime, &malformed) ==
                  PROS_DML_ESTALE, 24);
            malformed = first_ref;
            malformed.session_id = manager.count + 1u;
            CHECK(pros_dml_runtime_validate_session_ref(&runtime, &malformed) ==
                  PROS_DML_EINVAL, 24);
        }
        CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 24);
        CHECK(pros_dml_runtime_validate_session_ref(&runtime, &first_ref) ==
              PROS_DML_ESTALE, 24);
        CHECK(pros_dml_runtime_start(&runtime, "session") == PROS_DML_OK, 24);
        CHECK(pros_dml_runtime_get_session_ref(&runtime, &second_ref) ==
              PROS_DML_OK, 24);
        CHECK(second_ref.session_id == first_ref.session_id &&
              second_ref.generation > first_ref.generation, 24);
        CHECK(pros_dml_runtime_validate_session_ref(&runtime, &first_ref) ==
              PROS_DML_ESTALE, 24);
        CHECK(pros_dml_runtime_validate_session_ref(&runtime, &second_ref) ==
              PROS_DML_OK, 24);
        preserved_ref_for_reinit = second_ref;
        CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 24);
        CHECK(pros_dml_runtime_validate_session_ref(&runtime, &second_ref) ==
              PROS_DML_ESTALE, 24);
    }
    {
        struct pros_dml_manager foreign_manager = manager;
        struct pros_dml_runtime foreign_runtime = {0};
        struct mock_backend foreign_mock = {0};
        struct pros_dml_runtime_ops foreign_ops = { mock_start, mock_stop, 0, 0, 0 };
        struct pros_dml_session_ref local_ref, foreign_ref;

        CHECK(pros_dml_runtime_init(&foreign_runtime, &foreign_manager,
                                    &foreign_ops, &foreign_mock) ==
              PROS_DML_OK, 25);
        CHECK(pros_dml_runtime_start(&runtime, "session") == PROS_DML_OK, 25);
        CHECK(pros_dml_runtime_get_session_ref(&runtime, &local_ref) ==
              PROS_DML_OK, 25);
        CHECK(pros_dml_runtime_start(&foreign_runtime, "session") ==
              PROS_DML_OK, 25);
        CHECK(pros_dml_runtime_get_session_ref(&foreign_runtime, &foreign_ref) ==
              PROS_DML_OK, 25);
        CHECK(pros_dml_runtime_validate_session_ref(&runtime, &foreign_ref) ==
              PROS_DML_ESTALE, 25);
        CHECK(pros_dml_runtime_validate_session_ref(&foreign_runtime,
                                                    &foreign_ref) ==
              PROS_DML_OK, 25);
        CHECK(pros_dml_runtime_stop(&foreign_runtime) == PROS_DML_OK, 25);
        CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 25);
    }
    {
        uint32_t starts_before = mock.start_count;
        runtime.session_generation = UINT64_MAX;
        CHECK(pros_dml_runtime_start(&runtime, "session") == PROS_DML_ENOSPC, 26);
        CHECK(mock.start_count == starts_before && runtime.active_count == 0u, 26);
    }
    {
        struct pros_dml_runtime before_reinit = runtime;
        CHECK(pros_dml_runtime_init(&runtime, &manager, &ops, &mock) ==
              PROS_DML_ESTATE, 27);
        CHECK(memcmp(&runtime, &before_reinit, sizeof(runtime)) == 0, 27);
    }
    /*
     * Reusing zeroed storage at the same address must not revive a reference
     * from the previous runtime lifetime, even though generation restarts.
     */
    {
        struct pros_dml_session_ref old_lifetime_ref = preserved_ref_for_reinit;
        struct pros_dml_session_ref new_lifetime_ref;
        struct mock_backend reinit_mock = {0};
        memset(&runtime, 0, sizeof(runtime));
        CHECK(pros_dml_runtime_init(&runtime, &manager, &ops, &reinit_mock) ==
              PROS_DML_OK, 27);
        CHECK(pros_dml_runtime_start(&runtime, "session") == PROS_DML_OK, 27);
        CHECK(pros_dml_runtime_get_session_ref(&runtime, &new_lifetime_ref) ==
              PROS_DML_OK, 27);
        CHECK(new_lifetime_ref.generation == 1u &&
              new_lifetime_ref.runtime_cookie != old_lifetime_ref.runtime_cookie &&
              new_lifetime_ref.runtime_address == (uintptr_t)&runtime, 27);
        CHECK(pros_dml_runtime_validate_session_ref(&runtime,
                                                    &old_lifetime_ref) ==
              PROS_DML_ESTALE, 27);
        CHECK(pros_dml_runtime_validate_session_ref(&runtime,
                                                    &new_lifetime_ref) ==
              PROS_DML_OK, 27);
        CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 27);
    }
    /*
     * Two independent roots may run the same desktop concurrently. Each has
     * a cloned manager/runtime and distinct control handle; stopping one must
     * not mutate the other's state or backend ownership.
     */
    {
        struct pros_dml_session_group group = {0};
        struct mock_backend group_mock = {0};
        uint64_t first_handle = 0u, second_handle = 0u, third_handle = 0u;
        uint32_t active = 0u;
        enum pros_dml_group_session_state first_state;
        enum pros_dml_group_session_state second_state;
        struct pros_dml_runtime_event event;

        CHECK(pros_dml_session_group_init(&group, &manager, &ops,
                                          &group_mock) == PROS_DML_OK, 29);
        CHECK(pros_dml_session_group_start(&group, "session",
                                           &first_handle) == PROS_DML_OK, 29);
        CHECK(pros_dml_session_group_start(&group, "session",
                                           &second_handle) == PROS_DML_OK, 29);
        CHECK(first_handle != 0u && second_handle != 0u &&
              first_handle != second_handle, 29);
        CHECK(pros_dml_session_group_active_count(&group, &active) ==
              PROS_DML_OK && active == 2u, 29);
        CHECK(pros_dml_session_group_get_state(&group, first_handle,
                                               &first_state) == PROS_DML_OK &&
              first_state == PROS_DML_GROUP_SESSION_RUNNING, 29);
        CHECK(pros_dml_session_group_get_state(&group, second_handle,
                                               &second_state) == PROS_DML_OK &&
              second_state == PROS_DML_GROUP_SESSION_RUNNING, 29);
        CHECK(group.slots[0].manager.entries[
                  group.slots[0].runtime.active_root].session_state ==
                  PROS_DML_SESSION_RUNNING &&
              group.slots[1].manager.entries[
                  group.slots[1].runtime.active_root].session_state ==
                  PROS_DML_SESSION_RUNNING &&
              &group.slots[0].manager != &group.slots[1].manager, 29);

        CHECK(pros_dml_session_group_stop(&group, first_handle) ==
              PROS_DML_OK, 29);
        CHECK(pros_dml_session_group_active_count(&group, &active) ==
              PROS_DML_OK && active == 1u, 29);
        CHECK(pros_dml_session_group_get_state(&group, first_handle,
                                               &first_state) == PROS_DML_OK &&
              first_state == PROS_DML_GROUP_SESSION_STOPPED, 29);
        CHECK(pros_dml_session_group_get_state(&group, second_handle,
                                               &second_state) == PROS_DML_OK &&
              second_state == PROS_DML_GROUP_SESSION_RUNNING, 29);
        CHECK(pros_dml_session_group_event_next(&group, first_handle,
                                                &event) == PROS_DML_OK &&
              event.type == PROS_DML_EVENT_SESSION_STARTING, 29);
        CHECK(pros_dml_session_group_stop(&group, first_handle) ==
              PROS_DML_ESTATE, 29);

        CHECK(pros_dml_session_group_stop(&group, second_handle) ==
              PROS_DML_OK, 29);
        CHECK(pros_dml_session_group_active_count(&group, &active) ==
              PROS_DML_OK && active == 0u, 29);
        CHECK(pros_dml_session_group_start(&group, "session",
                                           &third_handle) == PROS_DML_OK, 29);
        CHECK(third_handle > second_handle, 29);
        CHECK(pros_dml_session_group_stop(&group, third_handle) ==
              PROS_DML_OK, 29);
        CHECK(pros_dml_session_group_get_state(&group, first_handle,
                                               &first_state) ==
              PROS_DML_ESTALE, 29);
        CHECK(pros_dml_session_group_active_count(&group, &active) ==
              PROS_DML_OK && active == 0u, 29);
    }

    /*
     * Crash monitoring and bounded restart policy must preserve ownership,
     * enforce cooldown, invalidate the old handle, and stop at the restart
     * budget instead of entering an unbounded restart loop.
     */
    {
        struct pros_dml_session_group group = {0};
        struct mock_backend mock = {0};
        struct pros_dml_runtime_ops monitor_ops = {
            mock_start, mock_stop, mock_poll, 0, 0
        };
        uint64_t first_handle = 0u, restarted_handle = 0u;
        uint32_t crashed = 0u, active = 0u;
        enum pros_dml_group_session_state state;

        CHECK(pros_dml_session_group_init(&group, &manager, &monitor_ops,
                                          &mock) == PROS_DML_OK, 30);
        CHECK(pros_dml_session_group_set_restart_policy(&group, 1u, 10u) ==
              PROS_DML_OK, 30);
        CHECK(pros_dml_session_group_start(&group, "session",
                                           &first_handle) == PROS_DML_OK &&
              first_handle != 0u, 30);
        CHECK(pros_dml_session_group_monitor(&group, 100u, &crashed) ==
              PROS_DML_OK && crashed == 0u, 30);
        CHECK(pros_dml_session_group_monitor(&group, 99u, &crashed) ==
              PROS_DML_EBACKEND && crashed == 0u &&
              mock.poll_count == 3u, 30);
        mock.poll_crash_once = 1;
        CHECK(pros_dml_session_group_monitor(&group, 100u, &crashed) ==
              PROS_DML_ECHILD_EXITED && crashed == 1u, 30);
        CHECK(pros_dml_session_group_get_state(&group, first_handle, &state) ==
              PROS_DML_OK && state == PROS_DML_GROUP_SESSION_FAILED, 30);
        CHECK(pros_dml_session_group_active_count(&group, &active) ==
              PROS_DML_OK && active == 1u, 30);
        CHECK(pros_dml_session_group_restart_failed(
                  &group, first_handle, 99u, &restarted_handle) ==
                  PROS_DML_EBACKEND && restarted_handle == 0u, 30);
        CHECK(pros_dml_session_group_restart_failed(
                  &group, first_handle, 109u, &restarted_handle) ==
                  PROS_DML_EAGAIN && restarted_handle == 0u, 30);
        CHECK(pros_dml_session_group_restart_failed(
                  &group, first_handle, 110u, &restarted_handle) ==
                  PROS_DML_OK && restarted_handle > first_handle, 30);
        CHECK(pros_dml_session_group_get_state(&group, first_handle, &state) ==
              PROS_DML_ESTALE, 30);
        CHECK(pros_dml_session_group_get_state(
                  &group, restarted_handle, &state) == PROS_DML_OK &&
              state == PROS_DML_GROUP_SESSION_RUNNING, 30);
        mock.poll_crash_once = 1;
        CHECK(pros_dml_session_group_monitor(&group, 200u, &crashed) ==
              PROS_DML_ECHILD_EXITED && crashed == 1u, 30);
        CHECK(pros_dml_session_group_restart_failed(
                  &group, restarted_handle, 210u, &first_handle) ==
                  PROS_DML_ENOSPC && first_handle == 0u, 30);
        CHECK(pros_dml_session_group_stop(&group, restarted_handle) ==
              PROS_DML_OK, 30);
        CHECK(pros_dml_session_group_active_count(&group, &active) ==
              PROS_DML_OK && active == 0u, 30);
        /*
         * The "session" manifest has two dependencies. A healthy poll checks
         * all three active entries; each simulated crash stops at the first
         * failed entry. Start/stop therefore cover all three entries twice.
         */
        CHECK(mock.poll_count == 5u && mock.start_count == 6u &&
              mock.stop_count == 6u, 30);
    }

    /*
     * The supervisor tick owns polling and cooldown-gated restart under one
     * session-group operation gate. It must not spin-restart a failed app or
     * exceed the configured budget.
     */
    {
        struct pros_dml_session_group group = {0};
        struct mock_backend mock = {0};
        struct pros_dml_runtime_ops supervisor_ops = {
            mock_start, mock_stop, mock_poll, 0, 0
        };
        struct pros_dml_session_group_report report;
        uint64_t old_handle = 0u, current_handle = 0u;
        uint32_t active = 0u;
        enum pros_dml_group_session_state state;

        CHECK(pros_dml_session_group_supervise(
                  &group, 0u,
                  (struct pros_dml_session_group_report *)(void *)&group) ==
                  PROS_DML_EINVAL &&
              group.magic == 0u && group.active_count == 0u &&
              group.next_session_handle == 0u, 33);
        CHECK(pros_dml_session_group_init(&group, &manager,
                                          &supervisor_ops, &mock) ==
              PROS_DML_OK, 33);
        CHECK(pros_dml_session_group_set_restart_policy(&group, 1u, 10u) ==
              PROS_DML_OK, 33);
        CHECK(pros_dml_session_group_start(&group, "session", &old_handle) ==
              PROS_DML_OK && old_handle != 0u, 33);

        mock.poll_crash_once = 1;
        CHECK(pros_dml_session_group_supervise(&group, 100u, &report) ==
              PROS_DML_OK && report.crashed_count == 1u &&
              report.restarted_count == 0u &&
              report.cooldown_pending_count == 1u &&
              report.restart_budget_exhausted_count == 0u, 33);
        CHECK(pros_dml_session_group_supervise(&group, 99u, &report) ==
              PROS_DML_EBACKEND && report.crashed_count == 0u &&
              report.restarted_count == 0u &&
              report.cooldown_pending_count == 0u &&
              report.restart_result_count == 0u, 33);
        CHECK(pros_dml_session_group_supervise(&group, 109u, &report) ==
              PROS_DML_OK && report.crashed_count == 0u &&
              report.restarted_count == 0u &&
              report.cooldown_pending_count == 1u, 33);
        CHECK(pros_dml_session_group_supervise(&group, 110u, &report) ==
              PROS_DML_OK && report.crashed_count == 0u &&
              report.restarted_count == 1u &&
              report.cooldown_pending_count == 0u &&
              report.restart_result_count == 1u &&
              report.restart_results[0].previous_session_handle ==
                  old_handle &&
              report.restart_results[0].current_session_handle > old_handle &&
              report.restart_results[0].status == PROS_DML_OK, 33);

        current_handle = report.restart_results[0].current_session_handle;
        CHECK(current_handle > old_handle &&
              pros_dml_session_group_get_state(&group, old_handle, &state) ==
                  PROS_DML_ESTALE &&
              pros_dml_session_group_get_state(&group, current_handle, &state) ==
                  PROS_DML_OK &&
              state == PROS_DML_GROUP_SESSION_RUNNING, 33);

        mock.poll_crash_once = 1;
        CHECK(pros_dml_session_group_supervise(&group, 200u, &report) ==
              PROS_DML_OK && report.crashed_count == 1u &&
              report.restarted_count == 0u &&
              report.restart_budget_exhausted_count == 1u, 33);
        CHECK(pros_dml_session_group_active_count(&group, &active) ==
              PROS_DML_OK && active == 1u, 33);
        CHECK(pros_dml_session_group_stop(&group, current_handle) ==
              PROS_DML_OK, 33);
        CHECK(pros_dml_session_group_active_count(&group, &active) ==
              PROS_DML_OK && active == 0u, 33);
    }

    /*
     * Platform suspend is fail-closed: all active sessions must stop before
     * the group enters SUSPENDED; starts/monitoring stay gated until resume.
     */
    {
        struct pros_dml_session_group group = {0};
        struct mock_backend mock = {0};
        uint64_t first = 0u, second = 0u, rejected = 99u;
        uint32_t active = 0u, crashed = 99u;
        struct pros_dml_runtime_ops suspend_ops = {
            mock_start, mock_stop, 0, 0, 0
        };

        CHECK(pros_dml_session_group_init(&group, &manager, &suspend_ops,
                                          &mock) == PROS_DML_OK, 31);
        CHECK(pros_dml_session_group_start(&group, "session", &first) ==
                  PROS_DML_OK &&
              pros_dml_session_group_start(&group, "unused", &second) ==
                  PROS_DML_OK, 31);
        CHECK(pros_dml_session_group_prepare_suspend(&group) == PROS_DML_OK &&
              group.power_state == PROS_DML_GROUP_POWER_SUSPENDED, 31);
        CHECK(pros_dml_session_group_active_count(&group, &active) ==
                  PROS_DML_OK && active == 0u, 31);
        CHECK(pros_dml_session_group_prepare_suspend(&group) ==
                  PROS_DML_ESTATE &&
              group.power_state == PROS_DML_GROUP_POWER_SUSPENDED, 31);
        CHECK(pros_dml_session_group_start(&group, "session", &rejected) ==
                  PROS_DML_ESTATE && rejected == 0u, 31);
        CHECK(pros_dml_session_group_monitor(&group, 100u, &crashed) ==
                  PROS_DML_ESTATE && crashed == 0u, 31);
        CHECK(pros_dml_session_group_resume(&group) == PROS_DML_OK &&
              group.power_state == PROS_DML_GROUP_POWER_ACTIVE, 31);
        CHECK(pros_dml_session_group_start(&group, "unused", &rejected) ==
                  PROS_DML_OK && rejected != 0u, 31);
        CHECK(pros_dml_session_group_stop(&group, rejected) == PROS_DML_OK,
              31);
        CHECK(pros_dml_session_group_active_count(&group, &active) ==
                  PROS_DML_OK && active == 0u, 31);
    }

    /*
     * A failed stop vetoes suspend and restores the ACTIVE gate so the caller
     * can retry cleanup while the platform remains awake.
     */
    {
        struct pros_dml_session_group group = {0};
        struct mock_backend mock = {0};
        struct pros_dml_runtime_ops suspend_ops = {
            mock_start, mock_stop, 0, 0, 0
        };
        uint64_t handle = 0u;
        uint32_t active = 0u;
        enum pros_dml_group_session_state state;

        CHECK(pros_dml_session_group_init(&group, &manager, &suspend_ops,
                                          &mock) == PROS_DML_OK, 32);
        CHECK(pros_dml_session_group_start(&group, "session", &handle) ==
                  PROS_DML_OK && handle != 0u, 32);
        mock.fail_stop_once = 1;
        mock.fail_stop_id = "base";
        CHECK(pros_dml_session_group_prepare_suspend(&group) == -77 &&
              group.power_state == PROS_DML_GROUP_POWER_ACTIVE, 32);
        CHECK(pros_dml_session_group_get_state(&group, handle, &state) ==
                  PROS_DML_OK &&
              state == PROS_DML_GROUP_SESSION_FAILED, 32);
        CHECK(pros_dml_session_group_active_count(&group, &active) ==
                  PROS_DML_OK && active == 1u, 32);
        CHECK(pros_dml_session_group_stop(&group, handle) == PROS_DML_OK,
              32);
        CHECK(pros_dml_session_group_active_count(&group, &active) ==
                  PROS_DML_OK && active == 0u, 32);
        CHECK(pros_dml_session_group_prepare_suspend(&group) == PROS_DML_OK &&
              pros_dml_session_group_resume(&group) == PROS_DML_OK, 32);
    }

    /*
     * Cooperative session suspend keeps the child process handles alive.
     * An interrupted SUSPEND/RESUME remains in a retryable state and must not
     * allocate a new session handle or lose the group slot.
     */
    {
        struct pros_dml_session_group group = {0};
        struct mock_backend mock = {0};
        struct pros_dml_runtime_ops cooperative_ops = {
            mock_start, mock_stop, mock_poll, mock_suspend, mock_resume
        };
        uint64_t handle = 0u, rejected = 99u;
        uint32_t active = 0u;
        enum pros_dml_group_session_state group_state;

        CHECK(pros_dml_session_group_init(&group, &manager,
                                          &cooperative_ops, &mock) ==
                  PROS_DML_OK, 34);
        CHECK(pros_dml_session_group_start(&group, "session", &handle) ==
                  PROS_DML_OK && handle != 0u, 34);
        CHECK(pros_dml_session_group_active_count(&group, &active) ==
                  PROS_DML_OK && active == 1u, 34);

        mock.fail_suspend_once = 1;
        CHECK(pros_dml_session_group_prepare_suspend(&group) ==
                  PROS_DML_EAGAIN &&
              group.power_state == PROS_DML_GROUP_POWER_SUSPENDING &&
              group.slots[0].state == PROS_DML_GROUP_SESSION_SUSPENDING,
              34);
        CHECK(pros_dml_session_group_active_count(&group, &active) ==
                  PROS_DML_OK && active == 1u, 34);
        CHECK(pros_dml_session_group_prepare_suspend(&group) ==
                  PROS_DML_OK &&
              group.power_state == PROS_DML_GROUP_POWER_SUSPENDED &&
              mock.suspend_count >= 2u, 34);
        CHECK(pros_dml_session_group_active_count(&group, &active) ==
                  PROS_DML_OK && active == 1u, 34);
        CHECK(pros_dml_session_group_get_state(&group, handle, &group_state) ==
                  PROS_DML_OK &&
              group_state == PROS_DML_GROUP_SESSION_SUSPENDED, 34);
        CHECK(pros_dml_session_group_start(&group, "unused", &rejected) ==
                  PROS_DML_ESTATE && rejected == 0u, 34);

        mock.fail_resume_once = 1;
        CHECK(pros_dml_session_group_resume(&group) == PROS_DML_EAGAIN &&
              group.power_state == PROS_DML_GROUP_POWER_RESUMING &&
              group.slots[0].state == PROS_DML_GROUP_SESSION_RESUMING,
              34);
        CHECK(pros_dml_session_group_resume(&group) == PROS_DML_OK &&
              group.power_state == PROS_DML_GROUP_POWER_ACTIVE &&
              mock.resume_count >= 2u, 34);
        CHECK(pros_dml_session_group_active_count(&group, &active) ==
                  PROS_DML_OK && active == 1u, 34);
        CHECK(pros_dml_session_group_get_state(&group, handle, &group_state) ==
                  PROS_DML_OK &&
              group_state == PROS_DML_GROUP_SESSION_RUNNING, 34);
        CHECK(pros_dml_session_group_prepare_suspend(&group) == PROS_DML_OK &&
              group.power_state == PROS_DML_GROUP_POWER_SUSPENDED &&
              group.active_count == 1u, 34);
        CHECK(pros_dml_session_group_stop_all(&group) == PROS_DML_OK &&
              group.active_count == 0u &&
              group.power_state == PROS_DML_GROUP_POWER_ACTIVE, 34);
        CHECK(pros_dml_session_group_get_state(&group, handle, &group_state) ==
                  PROS_DML_OK &&
              group_state == PROS_DML_GROUP_SESSION_STOPPED, 34);
    }

    /*
     * A failed explicit STOP from cooperative SUSPENDED must revoke the
     * suspended group claim. The failed slot stays owned and retryable; only
     * after it is reaped may the group return to a stable power state.
     */
    {
        struct pros_dml_session_group group = {0};
        struct mock_backend mock = {0};
        struct pros_dml_runtime_ops cooperative_ops = {
            mock_start, mock_stop, mock_poll, mock_suspend, mock_resume
        };
        uint64_t handle = 0u;
        uint32_t active = 0u;
        enum pros_dml_group_session_state state;

        CHECK(pros_dml_session_group_init(&group, &manager,
                                          &cooperative_ops, &mock) ==
                  PROS_DML_OK, 35);
        CHECK(pros_dml_session_group_start(&group, "session", &handle) ==
                  PROS_DML_OK && handle != 0u, 35);
        CHECK(pros_dml_session_group_prepare_suspend(&group) == PROS_DML_OK &&
              group.power_state == PROS_DML_GROUP_POWER_SUSPENDED &&
              group.active_count == 1u, 35);
        mock.fail_stop_once = 1;
        mock.fail_stop_id = "base";
        CHECK(pros_dml_session_group_stop(&group, handle) == -77 &&
              group.power_state == PROS_DML_GROUP_POWER_RESUMING, 35);
        CHECK(pros_dml_session_group_get_state(&group, handle, &state) ==
                  PROS_DML_OK &&
              state == PROS_DML_GROUP_SESSION_FAILED, 35);
        CHECK(pros_dml_session_group_active_count(&group, &active) ==
                  PROS_DML_OK && active == 1u, 35);
        CHECK(pros_dml_session_group_stop(&group, handle) == PROS_DML_OK &&
              group.active_count == 0u, 35);
        CHECK(pros_dml_session_group_prepare_suspend(&group) == PROS_DML_OK &&
              group.power_state == PROS_DML_GROUP_POWER_SUSPENDED, 35);
        CHECK(pros_dml_session_group_resume(&group) == PROS_DML_OK &&
              group.power_state == PROS_DML_GROUP_POWER_ACTIVE, 35);
    }

    /*
     * The service owns an immutable catalog snapshot and is the control-plane
     * entry point for start/stop, periodic supervision, and power transitions.
     */
    {
        struct pros_dml_service service = {0};
        struct mock_backend mock = {0};
        struct pros_dml_runtime_ops service_ops = {
            mock_start, mock_stop, mock_poll, 0, 0
        };
        struct pros_dml_session_group_report report;
        struct service_event_capture capture = {0};
        uint64_t old_handle = 0u, current_handle = 0u, suspended_handle = 0u;
        uint32_t active = 0u, events_delivered = 0u;
        char saved_entry_byte = manager.entries[0].manifest.entry_point[0];

        CHECK(pros_dml_service_init(
                  &service,
                  (const struct pros_dml_manager *)(const void *)&service,
                  &service_ops, &mock) == PROS_DML_EINVAL &&
              service.magic == 0u, 34);
        CHECK(pros_dml_service_init(&service, &manager, &service_ops, &mock) ==
              PROS_DML_OK &&
              pros_dml_service_init(&service, &manager, &service_ops, &mock) ==
                  PROS_DML_ESTATE, 34);
        CHECK(pros_dml_service_set_restart_policy(&service, 1u, 10u) ==
              PROS_DML_OK, 34);

        /* The caller's catalog can change after init; service uses its copy. */
        manager.entries[0].manifest.entry_point[0] = '!';
        CHECK(pros_dml_service_start(&service, "session", &old_handle) ==
              PROS_DML_OK && old_handle != 0u, 34);
        manager.entries[0].manifest.entry_point[0] = saved_entry_byte;
        CHECK(drain_service_events(&service, old_handle) == 0, 34);

        capture.service = &service;
        capture.active_query_rc = PROS_DML_ESTATE;
        mock.poll_crash_once = 1;
        CHECK(pros_dml_service_pump(
                  &service, 100u, capture_service_event, &capture,
                  &report, &events_delivered) == PROS_DML_OK &&
              report.crashed_count == 1u &&
              report.cooldown_pending_count == 1u &&
              events_delivered == 1u && capture.count == 1u &&
              capture.types[0] == PROS_DML_EVENT_SESSION_CRASHED &&
              capture.query_done == 1u &&
              capture.active_query_rc == PROS_DML_OK, 34);
        uint32_t captured_before_cooldown = capture.count;
        CHECK(pros_dml_service_pump(
                  &service, 109u, capture_service_event, &capture,
                  &report, &events_delivered) == PROS_DML_OK &&
              report.restarted_count == 0u &&
              report.cooldown_pending_count == 1u &&
              events_delivered == 0u &&
              capture.count == captured_before_cooldown, 34);
        CHECK(pros_dml_service_pump(
                  &service, 110u, capture_service_event, &capture,
                  &report, &events_delivered) == PROS_DML_OK &&
              report.restarted_count == 1u &&
              report.restart_result_count == 1u &&
              report.restart_results[0].previous_session_handle == old_handle &&
              report.restart_results[0].status == PROS_DML_OK &&
              events_delivered <= PROS_DML_SERVICE_MAX_EVENTS_PER_PUMP, 34);
        current_handle = report.restart_results[0].current_session_handle;
        CHECK(current_handle > old_handle &&
              pros_dml_service_active_count(&service, &active) ==
                  PROS_DML_OK && active == 1u, 34);
        CHECK(drain_service_events(&service, current_handle) == 0, 34);

        CHECK(pros_dml_service_pump(
                  &service, 120u, capture_service_event, &capture,
                  &report, (uint32_t *)(void *)&report) == PROS_DML_EINVAL &&
              service.magic == PROS_DML_SERVICE_MAGIC, 34);
        CHECK(pros_dml_service_pump(
                  &service, 120u, capture_service_event, &capture,
                  &report, (uint32_t *)(void *)&service) == PROS_DML_EINVAL &&
              service.magic == PROS_DML_SERVICE_MAGIC, 34);
        CHECK(pros_dml_service_start(
                  &service, "session", (uint64_t *)(void *)&service) ==
                  PROS_DML_EINVAL &&
              service.magic == PROS_DML_SERVICE_MAGIC, 34);
        CHECK(pros_dml_service_active_count(
                  &service, (uint32_t *)(void *)&service) ==
                  PROS_DML_EINVAL &&
              service.magic == PROS_DML_SERVICE_MAGIC, 34);
        CHECK(pros_dml_service_event_next(
                  &service, current_handle,
                  (struct pros_dml_runtime_event *)(void *)&service) ==
                  PROS_DML_EINVAL &&
              service.magic == PROS_DML_SERVICE_MAGIC, 34);

        CHECK(pros_dml_service_stop(&service, current_handle) == PROS_DML_OK &&
              pros_dml_service_active_count(&service, &active) ==
                  PROS_DML_OK && active == 0u, 34);
        CHECK(drain_service_events(&service, current_handle) == 0, 34);
        CHECK(pros_dml_service_start(&service, "session",
                                     &suspended_handle) == PROS_DML_OK &&
              suspended_handle != 0u, 34);
        CHECK(drain_service_events(&service, suspended_handle) == 0, 34);
        CHECK(pros_dml_service_suspend(&service) == PROS_DML_OK &&
              pros_dml_service_active_count(&service, &active) ==
                  PROS_DML_OK && active == 0u, 34);
        CHECK(drain_service_events(&service, suspended_handle) == 0, 34);
        CHECK(pros_dml_service_pump(
                  &service, 200u, capture_service_event, &capture,
                  &report, &events_delivered) == PROS_DML_ESTATE &&
              report.crashed_count == 0u && events_delivered == 0u, 34);
        CHECK(pros_dml_service_resume(&service) == PROS_DML_OK, 34);
        CHECK(pros_dml_service_start(&service, "session",
                                     &suspended_handle) == PROS_DML_OK &&
              suspended_handle != 0u, 34);
        CHECK(drain_service_events(&service, suspended_handle) == 0, 34);
        int service_stop_rc =
            pros_dml_service_stop(&service, suspended_handle);
        (void)fprintf(stderr,
            "DML service post-resume stop rc=%d power=%u active=%u handle=%llu\\n",
            service_stop_rc, service.sessions.power_state,
            service.sessions.active_count,
            (unsigned long long)suspended_handle);
        CHECK(service_stop_rc == PROS_DML_OK, 34);
        CHECK(drain_service_events(&service, suspended_handle) == 0, 35);
        int service_suspend_rc = pros_dml_service_suspend(&service);
        (void)fprintf(stderr,
            "DML service post-stop suspend rc=%d power=%u active=%u\\n",
            service_suspend_rc, service.sessions.power_state,
            service.sessions.active_count);
        CHECK(service_suspend_rc == PROS_DML_OK, 35);
    }


    /*
     * The persistent supervisor loop consumes an injected monotonic clock,
     * runs one bounded pump per iteration, and yields between iterations.
     * Cooldown decisions must therefore be driven by the real clock source.
     */
    {
        struct pros_dml_service service = {0};
        struct mock_backend mock = {0};
        struct pros_dml_runtime_ops service_ops = {
            mock_start, mock_stop, mock_poll, 0, 0
        };
        struct pros_dml_service_loop_ops loop_ops = {
            service_loop_clock, service_loop_yield, service_loop_continue
        };
        struct service_loop_probe probe = {
            .ticks = {100u, 109u, 110u, 0u},
            .frequencies = {100u, 100u, 100u, 0u},
            .continue_limit = 3u
        };
        struct service_event_capture capture = {0};
        uint64_t session_handle = 0u;
        uint32_t active = 0u;

        CHECK(pros_dml_service_init(&service, &manager, &service_ops,
                                    &mock) == PROS_DML_OK, 36);
        CHECK(pros_dml_service_set_restart_policy(&service, 1u, 10u) ==
              PROS_DML_OK, 36);
        CHECK(pros_dml_service_start(&service, "session",
                                     &session_handle) == PROS_DML_OK &&
              session_handle != 0u, 36);
        CHECK(drain_service_events(&service, session_handle) == 0, 36);
        capture.service = &service;
        mock.poll_crash_once = 1u;

        CHECK(pros_dml_service_run(&service, &loop_ops, &probe,
                                   capture_service_event, &capture) ==
                  PROS_DML_OK, 36);
        CHECK(probe.clock_count == 3u && probe.yield_count == 3u &&
              probe.continue_count == 4u, 36);
        CHECK(capture.count >= 1u &&
              capture.types[0] == PROS_DML_EVENT_SESSION_CRASHED, 36);
        CHECK(pros_dml_service_active_count(&service, &active) ==
                  PROS_DML_OK && active == 0u &&
              service.sessions.power_state ==
                  PROS_DML_GROUP_POWER_ACTIVE &&
              mock.stop_count != 0u, 36);
        /* Loop exit reaped the child; a later session starts from ACTIVE. */
        CHECK(pros_dml_service_start(&service, "session",
                                     &session_handle) == PROS_DML_OK &&
              session_handle != 0u, 36);
        CHECK(pros_dml_service_stop(&service, session_handle) == PROS_DML_OK &&
              pros_dml_service_active_count(&service, &active) ==
                  PROS_DML_OK && active == 0u, 36);
    }

    /*
     * If a session refuses shutdown, the service loop must preserve its
     * ACTIVE state and retryable session ownership rather than returning as
     * though all children had stopped.
     */
    {
        struct pros_dml_service service = {0};
        struct mock_backend mock = {0};
        struct pros_dml_runtime_ops service_ops = {
            mock_start, mock_stop, mock_poll, 0, 0
        };
        struct pros_dml_service_loop_ops loop_ops = {
            service_loop_clock, service_loop_yield, service_loop_continue
        };
        struct service_loop_probe probe = {
            .continue_limit = 0u
        };
        struct service_event_capture capture = {0};
        uint64_t session_handle = 0u;
        uint32_t active = 0u;

        CHECK(pros_dml_service_init(&service, &manager, &service_ops,
                                    &mock) == PROS_DML_OK, 39);
        CHECK(pros_dml_service_start(&service, "session",
                                     &session_handle) == PROS_DML_OK &&
              session_handle != 0u, 39);
        CHECK(drain_service_events(&service, session_handle) == 0, 39);
        mock.fail_stop_once = 1u;
        mock.fail_stop_id = "base";
        capture.service = &service;
        CHECK(pros_dml_service_run(&service, &loop_ops, &probe,
                                   capture_service_event, &capture) == -77, 39);
        CHECK(service.sessions.power_state == PROS_DML_GROUP_POWER_ACTIVE &&
              pros_dml_service_active_count(&service, &active) ==
                  PROS_DML_OK && active == 1u &&
              probe.clock_count == 0u && probe.yield_count == 0u, 39);
        CHECK(pros_dml_service_stop(&service, session_handle) == PROS_DML_OK &&
              pros_dml_service_active_count(&service, &active) ==
                  PROS_DML_OK && active == 0u, 39);
    }

    /* A changing clock frequency invalidates the cooldown timebase. */
    {
        struct pros_dml_service service = {0};
        struct mock_backend mock = {0};
        struct pros_dml_runtime_ops service_ops = {
            mock_start, mock_stop, mock_poll, 0, 0
        };
        struct pros_dml_service_loop_ops loop_ops = {
            service_loop_clock, service_loop_yield, service_loop_continue
        };
        struct service_loop_probe probe = {
            .ticks = {1u, 2u, 3u, 0u},
            .frequencies = {100u, 200u, 0u, 0u},
            .continue_limit = 2u
        };
        struct service_event_capture capture = {0};
        CHECK(pros_dml_service_init(&service, &manager, &service_ops,
                                    &mock) == PROS_DML_OK, 37);
        capture.service = &service;
        CHECK(pros_dml_service_run(&service, &loop_ops, &probe,
                                   capture_service_event, &capture) ==
                  PROS_DML_EBACKEND &&
              probe.clock_count == 2u && probe.yield_count == 1u, 37);
    }

    /* A regressing monotonic counter invalidates restart cooldown timing. */
    {
        struct pros_dml_service service = {0};
        struct mock_backend mock = {0};
        struct pros_dml_runtime_ops service_ops = {
            mock_start, mock_stop, mock_poll, 0, 0
        };
        struct pros_dml_service_loop_ops loop_ops = {
            service_loop_clock, service_loop_yield, service_loop_continue
        };
        struct service_loop_probe probe = {
            .ticks = {10u, 9u, 0u, 0u},
            .frequencies = {100u, 100u, 0u, 0u},
            .continue_limit = 2u
        };
        struct service_event_capture capture = {0};
        uint64_t session_handle = 0u;
        uint32_t active = 0u;

        CHECK(pros_dml_service_init(&service, &manager, &service_ops,
                                    &mock) == PROS_DML_OK, 41);
        CHECK(pros_dml_service_start(&service, "session",
                                     &session_handle) == PROS_DML_OK &&
              session_handle != 0u, 41);
        CHECK(drain_service_events(&service, session_handle) == 0, 41);
        capture.service = &service;
        CHECK(pros_dml_service_run(&service, &loop_ops, &probe,
                                   capture_service_event, &capture) ==
                  PROS_DML_EBACKEND, 41);
        CHECK(probe.clock_count == 2u && probe.yield_count == 1u &&
              probe.continue_count == 2u, 41);
        CHECK(pros_dml_service_active_count(&service, &active) ==
                  PROS_DML_OK && active == 0u &&
              service.sessions.power_state == PROS_DML_GROUP_POWER_ACTIVE &&
              mock.stop_count != 0u, 41);
    }

    /* Missing loop callbacks must fail before touching service state. */
    {
        struct pros_dml_service service = {0};
        struct pros_dml_service_loop_ops empty_ops = {0};
        struct pros_dml_service_loop_ops native_ops = {0};
        struct service_loop_probe probe = {.continue_limit = 1u};
        struct service_event_capture capture = {0};
        CHECK(pros_dml_service_run(&service, &empty_ops, 0,
                                   capture_service_event, &capture) ==
                  PROS_DML_EINVAL && service.magic == 0u, 38);
        CHECK(pros_dml_service_native_loop_ops(&native_ops, 0) ==
                  PROS_DML_EINVAL, 38);
        CHECK(pros_dml_service_native_loop_ops(
                  &native_ops, service_loop_continue) == PROS_DML_OK &&
              native_ops.read_clock != 0 && native_ops.yield != 0 &&
              native_ops.should_continue == service_loop_continue &&
              native_ops.should_continue(&probe) == 1, 38);
    }

    /*
     * Exiting the long-running supervisor is a real shutdown: even when the
     * backend supports cooperative power controls, quiesce must STOP/reap
     * children rather than suspend and leave them alive.
     */
    {
        struct pros_dml_service service = {0};
        struct mock_backend mock = {0};
        struct pros_dml_runtime_ops service_ops = {
            mock_start, mock_stop, mock_poll, mock_suspend, mock_resume
        };
        struct pros_dml_service_loop_ops loop_ops = {
            service_loop_clock, service_loop_yield, service_loop_continue
        };
        struct service_loop_probe probe = {.continue_limit = 0u};
        struct service_event_capture capture = {0};
        uint64_t session_handle = 0u;
        uint32_t active = 0u;

        CHECK(pros_dml_service_init(&service, &manager, &service_ops,
                                    &mock) == PROS_DML_OK, 40);
        CHECK(pros_dml_service_start(&service, "session",
                                     &session_handle) == PROS_DML_OK &&
              session_handle != 0u, 40);
        CHECK(pros_dml_service_run(&service, &loop_ops, &probe,
                                   capture_service_event, &capture) ==
                  PROS_DML_OK, 40);
        CHECK(mock.suspend_count == 0u && mock.resume_count == 0u &&
              mock.stop_count != 0u, 40);
        CHECK(pros_dml_service_active_count(&service, &active) ==
                  PROS_DML_OK && active == 0u &&
              service.sessions.power_state == PROS_DML_GROUP_POWER_ACTIVE,
              40);
        CHECK(pros_dml_service_stop_all(&service) == PROS_DML_OK, 40);
    }

    CHECK(run_runtime_concurrency_regression() == 0, 28);

    (void)puts("desktop runtime tests passed");
    return 0;
}
