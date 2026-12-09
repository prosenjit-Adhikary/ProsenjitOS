#include "dml_native_backend.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition, code) do { \
    if (!(condition)) { \
        (void)fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); \
        return (code); \
    } \
} while (0)

struct mock_syscalls {
    uint64_t numbers[64];
    uint32_t count;
    uint64_t spawn_result;
    uint64_t spawn_cleanup_token;
    uint32_t cleanup_failures;
    uint32_t wait_eagain_count;
    uint32_t terminate_failures;
    uint64_t terminate_error;
    int32_t wait_exit_code;
    char observed_path[PROS_DML_NATIVE_PATH_MAX];
    char observed_argv0[PROS_DML_NATIVE_PATH_MAX];
    uint32_t request_valid;
};

static uint64_t mock_invoke(uint64_t number, uint64_t arg1, uint64_t arg2,
                            uint64_t *rdx_out, void *opaque)
{
    struct mock_syscalls *mock = opaque;
    if (!mock || mock->count >= 64u)
        return PROSENJIT_SYSCALL_EPERM;
    mock->numbers[mock->count++] = number;

    switch (number) {
    case PROSENJIT_SYS_PROCESS_SPAWN: {
        const uint8_t *blob = (const uint8_t *)(uintptr_t)arg1;
        const struct prosenjit_process_spawn_request_v1 *request =
            (const struct prosenjit_process_spawn_request_v1 *)(const void *)blob;
        uint32_t size = request->struct_size;
        if (size < sizeof(*request) ||
            size > PROSENJIT_PROCESS_SPAWN_MAX_REQUEST_BYTES ||
            request->abi_version != PROSENJIT_PROCESS_SPAWN_ABI_VERSION ||
            request->argc != 1u || request->envc != 0u ||
            request->path_offset < sizeof(*request) ||
            request->argv_offsets[0] < sizeof(*request) ||
            request->path_offset >= size || request->argv_offsets[0] >= size)
            return PROSENJIT_SYSCALL_EINVAL;
        const char *path = (const char *)(const void *)(blob + request->path_offset);
        const char *argv0 = (const char *)(const void *)(blob + request->argv_offsets[0]);
        size_t path_max = size - request->path_offset;
        size_t argv_max = size - request->argv_offsets[0];
        if (!memchr(path, '\0', path_max) || !memchr(argv0, '\0', argv_max))
            return PROSENJIT_SYSCALL_EINVAL;
        (void)snprintf(mock->observed_path, sizeof(mock->observed_path),
                       "%s", path);
        (void)snprintf(mock->observed_argv0, sizeof(mock->observed_argv0),
                       "%s", argv0);
        mock->request_valid = 1u;
        if (rdx_out)
            *rdx_out = mock->spawn_cleanup_token;
        return mock->spawn_result;
    }
    case PROSENJIT_SYS_PROCESS_SPAWN_CLEANUP_RETRY:
        if (arg1 == 0u)
            return PROSENJIT_SYSCALL_EINVAL;
        if (mock->cleanup_failures != 0u) {
            --mock->cleanup_failures;
            return PROSENJIT_SYSCALL_EBUSY;
        }
        return PROSENJIT_SYSCALL_OK;
    case PROSENJIT_SYS_PROCESS_WAIT:
        if (arg1 == 0u || arg2 == 0u)
            return PROSENJIT_SYSCALL_EINVAL;
        if (mock->wait_eagain_count != 0u) {
            --mock->wait_eagain_count;
            return PROSENJIT_SYSCALL_EAGAIN;
        }
        *(int32_t *)(uintptr_t)arg2 = mock->wait_exit_code;
        return PROSENJIT_SYSCALL_OK;
    case PROSENJIT_SYS_PROCESS_TERMINATE:
        if (arg1 == 0u)
            return PROSENJIT_SYSCALL_EINVAL;
        if (mock->terminate_failures != 0u) {
            --mock->terminate_failures;
            return mock->terminate_error;
        }
        return PROSENJIT_SYSCALL_OK;
    default:
        return PROSENJIT_SYSCALL_ENOSYS;
    }
}

static struct pros_dml_manifest make_manifest(const char *id,
                                              const char *entry_point)
{
    struct pros_dml_manifest manifest = {0};
    manifest.struct_size = (uint32_t)sizeof(manifest);
    manifest.abi_version = PROS_DML_ABI_VERSION;
    (void)snprintf(manifest.id, sizeof(manifest.id), "%s", id);
    (void)snprintf(manifest.entry_point, sizeof(manifest.entry_point),
                   "%s", entry_point);
    return manifest;
}

int main(void)
{
    struct pros_dml_native_backend backend;
    struct pros_dml_runtime_ops ops = pros_dml_native_backend_runtime_ops();
    struct pros_dml_manager manager;
    struct pros_dml_runtime runtime;
    struct mock_syscalls mock = {0};
    struct pros_dml_manifest xfce = make_manifest("xfce", "bin/startxfce4");
    struct pros_dml_manifest wrong = make_manifest("kde-plasma", "bin/startplasma");
    const char *active = 0;
    uint64_t handle = 0u;

    mock.spawn_result = 42u;
    mock.wait_eagain_count = 1u;
    mock.wait_exit_code = 0;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 1u,
                                       mock_invoke, &mock) == PROS_DML_OK, 1);
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_OK, 2);
    CHECK(handle != 0u && pros_dml_native_backend_active_count(&backend) == 1u, 2);
    CHECK(mock.request_valid == 1u, 2);
    CHECK(strcmp(mock.observed_path,
                 "/system/desktops/xfce/bin/startxfce4") == 0, 2);
    CHECK(strcmp(mock.observed_argv0, mock.observed_path) == 0, 2);
    CHECK(mock.count == 1u && mock.numbers[0] == PROSENJIT_SYS_PROCESS_SPAWN, 2);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 3);
    CHECK(mock.count == 4u, 3);
    CHECK(mock.numbers[1] == PROSENJIT_SYS_PROCESS_WAIT &&
          mock.numbers[2] == PROSENJIT_SYS_PROCESS_TERMINATE &&
          mock.numbers[3] == PROSENJIT_SYS_PROCESS_WAIT, 3);
    CHECK(pros_dml_native_backend_active_count(&backend) == 0u, 3);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_EINVAL, 3);

    /* A failed cleanup retry keeps an opaque owner handle for rollback. */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = 43u;
    mock.spawn_cleanup_token = 0xABC123u;
    mock.cleanup_failures = 1u;
    mock.wait_eagain_count = 1u;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 1u,
                                       mock_invoke, &mock) == PROS_DML_OK, 4);
    handle = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_EBACKEND, 4);
    CHECK(handle != 0u && pros_dml_native_backend_active_count(&backend) == 1u, 4);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 4);
    CHECK(mock.count == 6u, 4);
    CHECK(mock.numbers[0] == PROSENJIT_SYS_PROCESS_SPAWN &&
          mock.numbers[1] == PROSENJIT_SYS_PROCESS_SPAWN_CLEANUP_RETRY &&
          mock.numbers[2] == PROSENJIT_SYS_PROCESS_SPAWN_CLEANUP_RETRY &&
          mock.numbers[3] == PROSENJIT_SYS_PROCESS_WAIT &&
          mock.numbers[4] == PROSENJIT_SYS_PROCESS_TERMINATE &&
          mock.numbers[5] == PROSENJIT_SYS_PROCESS_WAIT, 4);
    CHECK(pros_dml_native_backend_active_count(&backend) == 0u, 4);

    /* Spawn failure with pending provider cleanup still returns a rollback handle. */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = PROSENJIT_SYSCALL_EPERM;
    mock.spawn_cleanup_token = 0xABC124u;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 1u,
                                       mock_invoke, &mock) == PROS_DML_OK, 5);
    handle = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_EBACKEND, 5);
    CHECK(handle != 0u && pros_dml_native_backend_active_count(&backend) == 1u, 5);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 5);
    CHECK(mock.count == 2u &&
          mock.numbers[1] == PROSENJIT_SYS_PROCESS_SPAWN_CLEANUP_RETRY, 5);
    CHECK(pros_dml_native_backend_active_count(&backend) == 0u, 5);

    /* EBUSY from ID 12 retains the handle; a later retry can finish cleanup. */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = 44u;
    mock.wait_eagain_count = 2u;
    mock.terminate_failures = 1u;
    mock.terminate_error = PROSENJIT_SYSCALL_EBUSY;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 1u,
                                       mock_invoke, &mock) == PROS_DML_OK, 6);
    handle = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_OK, 6);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_EBACKEND, 6);
    CHECK(pros_dml_native_backend_active_count(&backend) == 1u, 6);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 6);
    CHECK(pros_dml_native_backend_active_count(&backend) == 0u, 6);

    /* If wait is temporarily EAGAIN after termination, retain and retry. */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = 45u;
    mock.wait_eagain_count = 2u;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 1u,
                                       mock_invoke, &mock) == PROS_DML_OK, 7);
    handle = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_OK, 7);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_EBACKEND, 7);
    CHECK(pros_dml_native_backend_active_count(&backend) == 1u, 7);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 7);
    CHECK(pros_dml_native_backend_active_count(&backend) == 0u, 7);

    /* A runtime handle is bound to its desktop ID. */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = 46u;
    mock.wait_eagain_count = 1u;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 1u,
                                       mock_invoke, &mock) == PROS_DML_OK, 8);
    handle = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_OK, 8);
    CHECK(ops.stop(&wrong, handle, &backend) == PROS_DML_EINVAL, 8);
    CHECK(mock.count == 1u, 8);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 8);

    /* Invalid paths and roots fail before any syscall. */
    mock = (struct mock_syscalls){0};
    CHECK(pros_dml_native_backend_init(&backend, "/system/../escape", 1u,
                                       mock_invoke, &mock) == PROS_DML_EINVAL, 9);
    CHECK(pros_dml_native_backend_init(&backend, "/..", 1u,
                                       mock_invoke, &mock) == PROS_DML_EINVAL, 9);
    CHECK(pros_dml_native_backend_init(&backend, "/.", 1u,
                                       mock_invoke, &mock) == PROS_DML_EINVAL, 9);
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 1u,
                                       mock_invoke, &mock) == PROS_DML_OK, 9);
    struct pros_dml_manifest unsafe = make_manifest("xfce", "../bin/evil");
    CHECK(ops.start(&unsafe, &handle, &backend) == PROS_DML_EINVAL, 9);
    unsafe = xfce;
    unsafe.abi_version++;
    CHECK(ops.start(&unsafe, &handle, &backend) == PROS_DML_EINVAL, 9);
    unsafe = xfce;
    unsafe.dependency_count = PROS_DML_MAX_DEPENDENCIES + 1u;
    CHECK(ops.start(&unsafe, &handle, &backend) == PROS_DML_EINVAL, 9);
    CHECK(mock.count == 0u, 9);

    /* A backend may never claim a zero PID as a successful process launch. */
    mock.spawn_result = 0u;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 1u,
                                       mock_invoke, &mock) == PROS_DML_OK, 10);
    handle = 99u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_EBACKEND, 10);
    CHECK(handle == 0u && pros_dml_native_backend_active_count(&backend) == 0u, 10);

    /* Force-stop is an explicit opt-in; an accidental zero is rejected. */
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_invoke, &mock) == PROS_DML_EINVAL, 11);

    /* The native adapter plugs into the existing dependency/session runtime. */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = 47u;
    mock.wait_eagain_count = 1u;
    CHECK(pros_dml_init(&manager, 0u) == PROS_DML_OK, 12);
    CHECK(pros_dml_register(&manager, &xfce) == PROS_DML_OK, 12);
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 1u,
                                       mock_invoke, &mock) == PROS_DML_OK, 12);
    ops = pros_dml_native_backend_runtime_ops();
    CHECK(pros_dml_runtime_init(&runtime, &manager, &ops, &backend) ==
          PROS_DML_OK, 12);
    CHECK(pros_dml_runtime_start(&runtime, "xfce") == PROS_DML_OK, 12);
    CHECK(pros_dml_runtime_active(&runtime, &active) == PROS_DML_OK &&
          strcmp(active, "xfce") == 0, 12);
    CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 12);
    CHECK(pros_dml_runtime_active(&runtime, &active) == PROS_DML_ENOENT, 12);
    CHECK(pros_dml_native_backend_active_count(&backend) == 0u, 12);

    (void)puts("desktop native process backend tests passed");
    return 0;
}
