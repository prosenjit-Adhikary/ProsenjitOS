#include "dml_runtime.h"

#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
/*
 * The OfficeWindows runner uses the native Windows threading primitives.
 * Keep the existing pthread-shaped test calls so the exact same concurrency
 * interleaving is exercised on Linux and Windows.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef HANDLE pthread_t;
typedef SRWLOCK pthread_mutex_t;
typedef CONDITION_VARIABLE pthread_cond_t;
#define PTHREAD_MUTEX_INITIALIZER {0}
#define PTHREAD_COND_INITIALIZER {0}

struct test_thread_start {
    void *(*entry)(void *);
    void *argument;
};

static DWORD WINAPI test_thread_trampoline(LPVOID opaque)
{
    struct test_thread_start *start = (struct test_thread_start *)opaque;
    void *(*entry)(void *) = start->entry;
    void *argument = start->argument;
    (void)HeapFree(GetProcessHeap(), 0u, start);
    (void)entry(argument);
    return 0u;
}

static int pthread_create(pthread_t *thread, const void *attributes,
                          void *(*entry)(void *), void *argument)
{
    struct test_thread_start *start;
    HANDLE handle;
    (void)attributes;
    if (!thread || !entry)
        return -1;
    start = (struct test_thread_start *)HeapAlloc(
        GetProcessHeap(), 0u, sizeof(*start));
    if (!start)
        return -1;
    start->entry = entry;
    start->argument = argument;
    handle = CreateThread(0, 0u, test_thread_trampoline, start, 0u, 0);
    if (!handle) {
        (void)HeapFree(GetProcessHeap(), 0u, start);
        return -1;
    }
    *thread = handle;
    return 0;
}

static int pthread_join(pthread_t thread, void **result)
{
    DWORD wait_result;
    (void)result;
    if (!thread)
        return -1;
    wait_result = WaitForSingleObject(thread, INFINITE);
    (void)CloseHandle(thread);
    return wait_result == WAIT_OBJECT_0 ? 0 : -1;
}

static int pthread_mutex_lock(pthread_mutex_t *mutex)
{
    if (!mutex)
        return -1;
    AcquireSRWLockExclusive(mutex);
    return 0;
}

static int pthread_mutex_unlock(pthread_mutex_t *mutex)
{
    if (!mutex)
        return -1;
    ReleaseSRWLockExclusive(mutex);
    return 0;
}

static int pthread_mutex_destroy(pthread_mutex_t *mutex)
{
    return mutex ? 0 : -1;
}

static int pthread_cond_wait(pthread_cond_t *condition,
                             pthread_mutex_t *mutex)
{
    if (!condition || !mutex)
        return -1;
    return SleepConditionVariableSRW(condition, mutex, INFINITE, 0u) ? 0 : -1;
}

static int pthread_cond_broadcast(pthread_cond_t *condition)
{
    if (!condition)
        return -1;
    WakeAllConditionVariable(condition);
    return 0;
}

static int pthread_cond_destroy(pthread_cond_t *condition)
{
    return condition ? 0 : -1;
}
#else
#include <pthread.h>
#endif

#define CHECK(condition, code) do { \
    if (!(condition)) { \
        (void)fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); \
        return (code); \
    } \
} while (0)

struct mock_backend {
    char starts[64][PROS_DML_ID_MAX];
    char stops[64][PROS_DML_ID_MAX];
    uint32_t start_count;
    uint32_t stop_count;
    uint64_t next_handle;
    const char *fail_start_id;
    const char *fail_stop_id;
    int fail_start_once;
    int fail_stop_once;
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
        mock->start_count >= 64u)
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
    if (!manifest || !mock || mock->stop_count >= 64u)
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

static int run_runtime_concurrency_regression(void)
{
    struct pros_dml_manager manager;
    struct pros_dml_runtime runtime = {0};
    struct pros_dml_manifest manifest = make_manifest("session", 0);
    struct pros_dml_runtime_ops ops = {
        concurrency_blocking_start, concurrency_blocking_stop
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
    struct pros_dml_manager other_manager;
    struct pros_dml_runtime runtime = {0};
    struct pros_dml_runtime other_runtime = {0};
    struct pros_dml_runtime_ops ops = { mock_start, mock_stop };
    struct pros_dml_session_ref first_session_ref;
    struct pros_dml_session_ref second_session_ref;
    struct pros_dml_session_ref untouched_session_ref = {
        0xA5u, 0x5Au, 0x1234u, 0u, 0u
    };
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

    /* A failed middle dependency must roll back already-started prerequisites. */
    mock.fail_start_id = "graphics";
    mock.fail_start_once = 1;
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

    /* A cleanly rolled-back launch can be retried. */
    mock.fail_start_id = 0;
    CHECK(pros_dml_runtime_start(&runtime, "session") == PROS_DML_OK, 7);
    CHECK(mock.start_count == 5u, 7);
    CHECK(strcmp(mock.starts[2], "base") == 0, 7);
    CHECK(strcmp(mock.starts[3], "graphics") == 0, 7);
    CHECK(strcmp(mock.starts[4], "session") == 0, 7);
    CHECK(pros_dml_runtime_active(&runtime, &active) == PROS_DML_OK &&
          strcmp(active, "session") == 0, 7);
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
    CHECK(pros_dml_get_state(&manager, "session", &state) == PROS_DML_OK &&
          state == PROS_DML_SESSION_FAILED, 8);
    CHECK(pros_dml_runtime_active(&runtime, &active) == PROS_DML_ESTATE, 8);
    CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 9);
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
    CHECK(pros_dml_runtime_active(&runtime, &active) == PROS_DML_ENOENT, 11);
    mock.fail_start_id = 0;
    mock.fail_stop_id = 0;
    CHECK(pros_dml_runtime_start(&runtime, "session") == PROS_DML_OK, 12);
    CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 12);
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
    CHECK(pros_dml_get_state(&manager, "base", &state) == PROS_DML_OK &&
          state == PROS_DML_SESSION_FAILED, 13);
    CHECK(pros_dml_runtime_start(&runtime, "session") == PROS_DML_OK, 14);
    CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 14);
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
    }

    /*
     * The backend contract is synchronous and non-reentrant. Verify a backend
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

    /* Runtime-local identity is generation-bound and invalidated by stop. */
    CHECK(pros_dml_runtime_get_session_ref(&runtime,
                                           &untouched_session_ref) ==
          PROS_DML_ENOENT, 18);
    {
        const struct pros_dml_session_ref expected = {
            0xA5u, 0x5Au, 0x1234u, 0u, 0u
        };
        CHECK(memcmp(&untouched_session_ref, &expected,
                     sizeof(expected)) == 0, 18);
    }
    CHECK(pros_dml_runtime_start(&runtime, "session") == PROS_DML_OK, 18);
    CHECK(pros_dml_runtime_get_session_ref(&runtime,
                                           &first_session_ref) ==
          PROS_DML_OK, 18);
    CHECK(first_session_ref.session_id == 1u &&
          first_session_ref.reserved == 0u &&
          first_session_ref.generation != 0u, 18);
    CHECK(pros_dml_runtime_validate_session_ref(&runtime,
                                                &first_session_ref) ==
          PROS_DML_OK, 18);
    {
        struct pros_dml_session_ref preserved_output = {
            0xA5u, 0x5Au, 0x1234u, 0x5678u, 0x9ABCu
        };
        const struct pros_dml_session_ref expected_output = preserved_output;
        uint32_t saved_root = runtime.active_root;

        /* An unhealthy/incomplete runtime must not publish a partial token. */
        runtime.active_root = PROS_DML_NO_SELECTION;
        CHECK(pros_dml_runtime_get_session_ref(&runtime,
                                               &preserved_output) ==
              PROS_DML_ESTATE, 18);
        CHECK(memcmp(&preserved_output, &expected_output,
                     sizeof(expected_output)) == 0, 18);
        runtime.active_root = saved_root;
    }
    {
        struct pros_dml_session_ref malformed = first_session_ref;
        malformed.reserved = 1u;
        CHECK(pros_dml_runtime_validate_session_ref(&runtime, &malformed) ==
              PROS_DML_EINVAL, 18);
        malformed = first_session_ref;
        malformed.generation = 0u;
        CHECK(pros_dml_runtime_validate_session_ref(&runtime, &malformed) ==
              PROS_DML_EINVAL, 18);
        malformed = first_session_ref;
        malformed.session_id = first_session_ref.session_id == manager.count
                                   ? 1u : first_session_ref.session_id + 1u;
        /* A different but in-range catalog slot must be stale. */
        CHECK(pros_dml_runtime_validate_session_ref(&runtime, &malformed) ==
              PROS_DML_ESTALE, 18);
        malformed = first_session_ref;
        malformed.runtime_cookie ^= 1u;
        CHECK(pros_dml_runtime_validate_session_ref(&runtime, &malformed) ==
              PROS_DML_ESTALE, 18);
        malformed = first_session_ref;
        malformed.runtime_address += 1u;
        CHECK(pros_dml_runtime_validate_session_ref(&runtime, &malformed) ==
              PROS_DML_ESTALE, 18);
        malformed = first_session_ref;
        malformed.session_id = manager.count + 1u;
        CHECK(pros_dml_runtime_validate_session_ref(&runtime, &malformed) ==
              PROS_DML_EINVAL, 18);
    }
    CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 18);
    CHECK(pros_dml_runtime_validate_session_ref(&runtime,
                                                &first_session_ref) ==
          PROS_DML_ESTALE, 18);

    CHECK(pros_dml_runtime_start(&runtime, "session") == PROS_DML_OK, 19);
    CHECK(pros_dml_runtime_get_session_ref(&runtime,
                                           &second_session_ref) ==
          PROS_DML_OK, 19);
    CHECK(second_session_ref.session_id == first_session_ref.session_id &&
          second_session_ref.generation > first_session_ref.generation, 19);
    CHECK(pros_dml_runtime_validate_session_ref(&runtime,
                                                &first_session_ref) ==
          PROS_DML_ESTALE, 19);
    CHECK(pros_dml_runtime_validate_session_ref(&runtime,
                                                &second_session_ref) ==
          PROS_DML_OK, 19);
    CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 19);
    CHECK(pros_dml_runtime_validate_session_ref(&runtime,
                                                &second_session_ref) ==
          PROS_DML_ESTALE, 19);
    {
        struct pros_dml_session_ref foreign_session_ref;
        other_manager = manager;
        CHECK(pros_dml_runtime_init(&other_runtime, &other_manager,
                                    &ops, &mock) == PROS_DML_OK, 20);
        CHECK(pros_dml_runtime_start(&runtime, "session") == PROS_DML_OK, 20);
        CHECK(pros_dml_runtime_get_session_ref(&runtime,
                                               &first_session_ref) ==
              PROS_DML_OK, 20);
        CHECK(pros_dml_runtime_start(&other_runtime, "session") ==
              PROS_DML_OK, 20);
        CHECK(pros_dml_runtime_get_session_ref(&other_runtime,
                                               &foreign_session_ref) ==
              PROS_DML_OK, 20);
        CHECK(pros_dml_runtime_validate_session_ref(&runtime,
                                                    &foreign_session_ref) ==
              PROS_DML_ESTALE, 20);
        CHECK(pros_dml_runtime_validate_session_ref(&other_runtime,
                                                    &foreign_session_ref) ==
              PROS_DML_OK, 20);
        CHECK(pros_dml_runtime_stop(&other_runtime) == PROS_DML_OK, 20);
        CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 20);
    }
    {
        struct pros_dml_session_ref exhausted_ref;
        runtime.next_session_generation = UINT64_MAX;
        CHECK(pros_dml_runtime_start(&runtime, "session") == PROS_DML_OK, 21);
        CHECK(pros_dml_runtime_get_session_ref(&runtime, &exhausted_ref) ==
              PROS_DML_OK, 21);
        CHECK(exhausted_ref.generation == UINT64_MAX, 21);
        CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 21);
        CHECK(pros_dml_runtime_start(&runtime, "session") ==
              PROS_DML_ENOSPC, 21);
    }
    {
        struct pros_dml_runtime before_reinit = runtime;
        CHECK(pros_dml_runtime_init(&runtime, &manager, &ops, &mock) ==
              PROS_DML_ESTATE, 19);
        CHECK(memcmp(&runtime, &before_reinit, sizeof(runtime)) == 0, 19);
    }

    /*
     * Reusing the same zeroed storage must not revive a token from the prior
     * runtime lifetime, even when the per-runtime generation restarts at one.
     */
    {
        struct pros_dml_session_ref old_lifetime_ref = second_session_ref;
        struct pros_dml_session_ref new_lifetime_ref;

        memset(&runtime, 0, sizeof(runtime));
        CHECK(pros_dml_runtime_init(&runtime, &manager, &ops, &mock) ==
              PROS_DML_OK, 22);
        CHECK(pros_dml_runtime_start(&runtime, "session") == PROS_DML_OK, 22);
        CHECK(pros_dml_runtime_get_session_ref(&runtime,
                                               &new_lifetime_ref) ==
              PROS_DML_OK, 22);
        CHECK(new_lifetime_ref.generation == 1u, 22);
        CHECK(new_lifetime_ref.runtime_cookie !=
              old_lifetime_ref.runtime_cookie, 22);
        CHECK(new_lifetime_ref.runtime_address == (uintptr_t)&runtime, 22);
        CHECK(pros_dml_runtime_validate_session_ref(&runtime,
                                                    &old_lifetime_ref) ==
              PROS_DML_ESTALE, 22);
        CHECK(pros_dml_runtime_validate_session_ref(&runtime,
                                                    &new_lifetime_ref) ==
              PROS_DML_OK, 22);
        CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 22);
    }

    CHECK(run_runtime_concurrency_regression() == 0, 23);

    (void)puts("desktop runtime tests passed");
    return 0;
}
