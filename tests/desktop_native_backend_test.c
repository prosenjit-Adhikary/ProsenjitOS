#include "dml_native_backend.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition, code) do { \
    if (!(condition)) { \
        (void)fprintf(stderr, "FAIL line %d: %s\\n", __LINE__, #condition); \
        return (code); \
    } \
} while (0)

#define MOCK_CONTROL_MAGIC 0x444D4C43u
#define MOCK_CONTROL_VERSION 2u
#define MOCK_CONTROL_STOP 1u
#define MOCK_CONTROL_ACK 2u
#define MOCK_CONTROL_SUSPEND 3u
#define MOCK_CONTROL_RESUME 4u

struct mock_control_message {
    uint32_t magic;
    uint16_t version;
    uint16_t command;
    uint64_t nonce;
};

struct mock_syscalls {
    uint64_t numbers[1024];
    uint32_t count;
    uint64_t spawn_result;
    uint64_t spawn_cleanup_token;
    uint64_t control_send_handle;
    uint64_t control_receive_handle;
    uint32_t cleanup_failures;
    uint32_t cleanup_result_override_enabled;
    uint64_t cleanup_result_override;
    uint32_t wait_eagain_count;
    uint32_t ack_eagain_count;
    uint32_t wait_error_once;
    uint64_t wait_error;
    uint32_t terminate_failures;
    uint64_t terminate_error;
    uint32_t terminate_result_override_enabled;
    uint64_t terminate_result_override;
    int32_t wait_exit_code;
    uint32_t stop_send_count;
    uint32_t suspend_send_count;
    uint32_t resume_send_count;
    uint64_t last_control_nonce;
    uint16_t last_control_command;
    uint32_t stop_send_result_override_enabled;
    uint64_t stop_send_result_override;
    uint32_t close_count;
    uint32_t close_result_override_enabled;
    uint64_t close_result_override;
    uint32_t request_valid;
    uint32_t ack_fault_mode;
    uint32_t deny_executable;
    struct pros_dml_native_backend *reenter_backend;
    uint32_t reenter_init_once;
    int reentry_init_result;
    uint32_t ipc_create_mode;
    uint32_t ipc_create_error;
    uint64_t ipc_create_error_receive;
    uint32_t close_failures;
    char observed_path[PROS_DML_NATIVE_PATH_MAX];
    char observed_argv0[PROS_DML_NATIVE_PATH_MAX];
};

static uint64_t mock_invoke(uint64_t number, uint64_t arg1, uint64_t arg2,
                            uint64_t arg3, uint64_t arg4,
                            uint64_t *rdx_out, void *opaque)
{
    struct mock_syscalls *mock = opaque;
    if (!mock || mock->count >= 1024u)
        return PROSENJIT_SYSCALL_EPERM;
    mock->numbers[mock->count++] = number;

    switch (number) {
    case PROS_DML_SYS_IPC_CREATE:
        if (mock->ipc_create_error) {
            mock->control_receive_handle = mock->ipc_create_error_receive;
            if (rdx_out)
                *rdx_out = mock->ipc_create_error_receive;
            return PROSENJIT_SYSCALL_EBUSY;
        }
        if (mock->control_send_handle == 0u) {
            mock->control_send_handle = 0x10001u;
            mock->control_receive_handle = 0x10002u;
        }
        if (mock->ipc_create_mode == 1u)
            mock->control_receive_handle = 0u;
        else if (mock->ipc_create_mode == 2u)
            mock->control_receive_handle = mock->control_send_handle;
        else if (mock->ipc_create_mode == 3u)
            mock->control_send_handle = 0u;
        if (rdx_out)
            *rdx_out = mock->control_receive_handle;
        return mock->control_send_handle;
    case PROS_DML_SYS_PROCESS_SPAWN: {
        const uint8_t *blob = (const uint8_t *)(uintptr_t)arg1;
        const pros_dml_process_spawn_request_v2 *request_v2 =
            (const pros_dml_process_spawn_request_v2 *)(const void *)blob;
        const pros_dml_process_spawn_request_v1 *request = &request_v2->v1;
        uint32_t size = request->struct_size;
        if (size < sizeof(*request_v2) ||
            size > PROS_DML_PROCESS_SPAWN_MAX_REQUEST_BYTES ||
            request->abi_version != PROS_DML_PROCESS_SPAWN_ABI_VERSION_V2 ||
            request->argc != 1u || request->envc != 0u ||
            request->path_offset < sizeof(*request_v2) ||
            request->argv_offsets[0] < sizeof(*request_v2) ||
            request->path_offset >= size || request->argv_offsets[0] >= size ||
            request_v2->reserved_alignment != 0u ||
            request_v2->reserved_v2[0] != 0u ||
            request_v2->reserved_v2[1] != 0u ||
            request_v2->control_to_child_handle != mock->control_send_handle ||
            request_v2->control_from_child_handle != mock->control_receive_handle)
            return PROSENJIT_SYSCALL_EINVAL;
        const char *path = (const char *)(const void *)(blob + request->path_offset);
        const char *argv0 = (const char *)(const void *)(blob + request->argv_offsets[0]);
        size_t path_max = size - request->path_offset;
        size_t argv_max = size - request->argv_offsets[0];
        if (!memchr(path, '\0', path_max) || !memchr(argv0, '\0', argv_max))
            return PROSENJIT_SYSCALL_EINVAL;
        if (request->argv_offsets[0] !=
                request->path_offset + strlen(path) + 1u ||
            size != request->argv_offsets[0] + strlen(argv0) + 1u ||
            size > sizeof(pros_dml_process_spawn_request_v2) +
                       2u * PROS_DML_NATIVE_PATH_MAX)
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
    case PROS_DML_SYS_PROCESS_SPAWN_CLEANUP_RETRY:
        if (arg1 == 0u)
            return PROSENJIT_SYSCALL_EINVAL;
        if (mock->cleanup_result_override_enabled)
            return mock->cleanup_result_override;
        if (mock->cleanup_failures != 0u) {
            --mock->cleanup_failures;
            return PROSENJIT_SYSCALL_EBUSY;
        }
        return PROSENJIT_SYSCALL_OK;
    case PROS_DML_SYS_PROCESS_WAIT:
        if (arg1 == 0u || arg2 == 0u)
            return PROSENJIT_SYSCALL_EINVAL;
        if (mock->wait_eagain_count != 0u) {
            --mock->wait_eagain_count;
            return PROS_DML_SYSCALL_EAGAIN;
        }
        if (mock->wait_error_once != 0u) {
            --mock->wait_error_once;
            return mock->wait_error;
        }
        *(int32_t *)(uintptr_t)arg2 = mock->wait_exit_code;
        return PROSENJIT_SYSCALL_OK;
    case PROS_DML_SYS_PROCESS_TERMINATE:
        if (arg1 == 0u)
            return PROSENJIT_SYSCALL_EINVAL;
        if (mock->terminate_result_override_enabled)
            return mock->terminate_result_override;
        if (mock->terminate_failures != 0u) {
            --mock->terminate_failures;
            return mock->terminate_error;
        }
        return PROSENJIT_SYSCALL_OK;
    case PROS_DML_SYS_IPC_SEND: {
        if (arg1 != mock->control_send_handle || arg2 == 0u ||
            arg3 != sizeof(struct mock_control_message))
            return PROSENJIT_SYSCALL_EINVAL;
        const struct mock_control_message *message =
            (const struct mock_control_message *)(uintptr_t)arg2;
        if (message->magic != MOCK_CONTROL_MAGIC ||
            message->version != MOCK_CONTROL_VERSION ||
            message->nonce == 0u ||
            (message->command != MOCK_CONTROL_STOP &&
             message->command != MOCK_CONTROL_SUSPEND &&
             message->command != MOCK_CONTROL_RESUME))
            return PROSENJIT_SYSCALL_EINVAL;
        mock->last_control_nonce = message->nonce;
        mock->last_control_command = message->command;
        if (message->command == MOCK_CONTROL_STOP) {
            ++mock->stop_send_count;
            if (mock->stop_send_result_override_enabled)
                return mock->stop_send_result_override;
        } else if (message->command == MOCK_CONTROL_SUSPEND) {
            ++mock->suspend_send_count;
        } else {
            ++mock->resume_send_count;
        }
        return PROSENJIT_SYSCALL_OK;
    }
    case PROS_DML_SYS_IPC_TRY_RECEIVE: {
        if (arg1 != mock->control_receive_handle || arg2 == 0u ||
            arg3 < sizeof(struct mock_control_message) || arg4 == 0u)
            return PROSENJIT_SYSCALL_EINVAL;
        if (mock->ack_eagain_count != 0u) {
            --mock->ack_eagain_count;
            return PROS_DML_SYSCALL_EAGAIN;
        }
        struct mock_control_message *reply =
            (struct mock_control_message *)(uintptr_t)arg2;
        *reply = (struct mock_control_message){
            mock->ack_fault_mode == 2u ? 0u : MOCK_CONTROL_MAGIC,
            mock->ack_fault_mode == 3u ? 0u : MOCK_CONTROL_VERSION,
            mock->ack_fault_mode == 4u ? 0u : MOCK_CONTROL_ACK,
            mock->ack_fault_mode == 1u ? 0u : mock->last_control_nonce
        };
        *(uint32_t *)(uintptr_t)arg4 =
            (uint32_t)sizeof(*reply) +
            (mock->ack_fault_mode == 8u ? 1u : 0u) -
            (mock->ack_fault_mode == 6u ? 1u : 0u);
        if (mock->ack_fault_mode == 9u)
            return PROSENJIT_SYSCALL_EBADF;
        return sizeof(*reply) +
            (mock->ack_fault_mode == 7u ? 1u : 0u) -
            (mock->ack_fault_mode == 5u ? 1u : 0u);
    }
    case PROS_DML_SYS_SCHED_YIELD:
        return 0xFFFFFFFFFFFFFF01ULL;
    case PROS_DML_SYS_HANDLE_CLOSE:
        if (arg1 != mock->control_send_handle &&
            arg1 != mock->control_receive_handle)
            return PROSENJIT_SYSCALL_EBADF;
        if (mock->close_result_override_enabled)
            return mock->close_result_override;
        if (mock->close_failures != 0u) {
            --mock->close_failures;
            return PROSENJIT_SYSCALL_EBUSY;
        }
        ++mock->close_count;
        return PROSENJIT_SYSCALL_OK;
    default:
        return PROSENJIT_SYSCALL_ENOSYS;
    }
}


static int mock_verify_executable(
    const char *absolute_path, const struct pros_dml_manifest *manifest,
    void *opaque)
{
    struct mock_syscalls *mock = opaque;
    if (!mock || !absolute_path || !manifest || mock->deny_executable)
        return 0;
    if (mock->reenter_init_once && mock->reenter_backend) {
        mock->reenter_init_once = 0u;
        mock->reentry_init_result = pros_dml_native_backend_init(
            mock->reenter_backend, "/system/desktops", 0u,
            mock_verify_executable, mock, 0, mock);
    }
    return strncmp(absolute_path, "/system/desktops/", 17u) == 0 &&
           manifest->abi_version == PROS_DML_ABI_VERSION;
}

static struct pros_dml_manifest make_manifest(const char *id,
                                              const char *entry_point)
{
    struct pros_dml_manifest manifest = {0};
    manifest.struct_size = (uint32_t)sizeof(manifest);
    manifest.abi_version = PROS_DML_ABI_VERSION;
    manifest.required_features = PROS_DML_FEATURE_SESSION_CONTROL_V2;
    (void)snprintf(manifest.id, sizeof(manifest.id), "%s", id);
    (void)snprintf(manifest.entry_point, sizeof(manifest.entry_point),
                   "%s", entry_point);
    return manifest;
}

int main(void)
{
    struct pros_dml_native_backend backend = {0};
    struct pros_dml_native_backend dirty_backend = {0};
    struct pros_dml_runtime_ops ops = pros_dml_native_backend_runtime_ops();
    struct pros_dml_manager manager;
    struct pros_dml_runtime runtime;
    struct mock_syscalls mock = {0};
    struct pros_dml_manifest xfce = make_manifest("xfce", "bin/startxfce4");
    struct pros_dml_manifest wrong = make_manifest("kde-plasma", "bin/startplasma");
    struct pros_dml_manifest unsafe;
    const char *active = 0;
    uint64_t handle = 0u;
    uint64_t saved_next_runtime_handle = 0u;

    /* Nonzero, uninitialized ownership storage must never be overwritten. */
    dirty_backend.slots[0].pid = 0xBADu;
    CHECK(pros_dml_native_backend_init(&dirty_backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_EINVAL, 0);
    CHECK(dirty_backend.slots[0].pid == 0xBADu, 0);

    /* Untrusted package metadata is rejected before any kernel syscall. */
    mock.deny_executable = 1u;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_OK, 0);
    /* Legacy v1 control manifests cannot enter a v2-only supervisor. */
    struct pros_dml_manifest legacy_control = xfce;
    legacy_control.required_features = PROS_DML_FEATURE_SESSION_CONTROL_V1;
    CHECK(ops.start(&legacy_control, &handle, &backend) == PROS_DML_EFEATURE &&
          handle == 0u && mock.count == 0u, 0);

    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_EUNTRUSTED, 0);
    CHECK(handle == 0u && mock.count == 0u &&
          pros_dml_native_backend_active_count(&backend) == 0u, 0);
    backend.reserved[0] = 1u;
    mock.deny_executable = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_EINVAL &&
          mock.count == 0u, 0);
    backend.reserved[0] = 0u;
    backend.slots[0].state = 1u; /* transient RESERVED must not escape */
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_EINVAL &&
          mock.count == 0u, 0);
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       0, &mock, mock_invoke, &mock) ==
          PROS_DML_EINVAL, 0);
    backend.slots[0].state = 0u; /* Restore the deliberately corrupted FREE slot. */
    mock = (struct mock_syscalls){0};

    /* Malformed IPC_CREATE output must close each distinct allocated handle. */
    mock.ipc_create_mode = 1u; /* send endpoint only */
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_OK, 0);
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_EBACKEND, 0);
    CHECK(handle == 0u && mock.close_count == 1u &&
          pros_dml_native_backend_active_count(&backend) == 0u, 0);

    mock = (struct mock_syscalls){0};
    mock.ipc_create_mode = 3u; /* receive endpoint only */
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_OK, 0);
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_EBACKEND, 0);
    CHECK(handle == 0u && mock.close_count == 1u &&
          pros_dml_native_backend_active_count(&backend) == 0u, 0);

    mock = (struct mock_syscalls){0};
    mock.ipc_create_mode = 1u;
    mock.close_failures = 1u;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_OK, 0);
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_EBACKEND, 0);
    CHECK(handle != 0u && pros_dml_native_backend_active_count(&backend) == 1u,
          0);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 0);
    CHECK(mock.close_count == 1u &&
          pros_dml_native_backend_active_count(&backend) == 0u, 0);

    mock = (struct mock_syscalls){0};
    mock.ipc_create_mode = 2u; /* aliased endpoints: close once, never twice */
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_OK, 0);
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_EBACKEND, 0);
    CHECK(handle == 0u && mock.close_count == 1u &&
          pros_dml_native_backend_active_count(&backend) == 0u, 0);

    mock = (struct mock_syscalls){0};

    /* Graceful STOP/ACK, cooperative yield and process reap. */
    mock.spawn_result = 42u;
    mock.wait_eagain_count = 2u; /* Initial WAIT plus one receive-poll WAIT. */
    mock.ack_eagain_count = 1u;
    mock.wait_exit_code = 0;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,

                                       mock_invoke, &mock) == PROS_DML_OK, 1);
    mock.reenter_backend = &backend;
    mock.reenter_init_once = 1u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_OK, 2);
    CHECK(mock.reentry_init_result == PROS_DML_EINVAL &&
          mock.reenter_init_once == 0u, 2);
    mock.reenter_backend = 0;
    CHECK(handle != 0u && pros_dml_native_backend_active_count(&backend) == 1u, 2);
    CHECK(mock.request_valid == 1u, 2);
    CHECK(strcmp(mock.observed_path,
                 "/system/desktops/xfce/bin/startxfce4") == 0, 2);
    CHECK(strcmp(mock.observed_argv0, mock.observed_path) == 0, 2);
    CHECK(mock.numbers[0] == PROS_DML_SYS_IPC_CREATE &&
          mock.numbers[1] == PROS_DML_SYS_PROCESS_SPAWN, 2);
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_ESTATE, 2);
    CHECK(pros_dml_native_backend_active_count(&backend) == 1u, 2);
    backend.slots[0].stop_acknowledged = 2u;
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_EINVAL, 2);
    backend.slots[0].stop_acknowledged = 0u;
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 3);
    CHECK(mock.stop_send_count == 1u && mock.close_count == 2u, 3);
    CHECK(pros_dml_native_backend_active_count(&backend) == 0u, 3);
    for (uint32_t i = 0u; i < mock.count; ++i)
        CHECK(mock.numbers[i] != PROS_DML_SYS_PROCESS_TERMINATE, 3);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_EINVAL, 3);

    /*
     * Child control v2 uses one monotonically increasing nonce sequence for
     * SUSPEND, RESUME and the eventual STOP. A timed-out ACK retry must not
     * resend the request or advance to a different nonce.
     */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = 47u;
    mock.wait_eagain_count = 100u;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_OK, 42);
    ops = pros_dml_native_backend_runtime_ops();
    handle = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_OK &&
          handle != 0u, 42);
    mock.ack_eagain_count = 32u;
    CHECK(ops.suspend(&xfce, handle, &backend) == PROS_DML_EAGAIN, 42);
    CHECK(mock.suspend_send_count == 1u &&
          backend.slots[0].pending_control_command ==
              PROS_DML_SESSION_CONTROL_SUSPEND &&
          backend.slots[0].pending_control_nonce == handle, 42);
    mock.ack_eagain_count = 0u;
    CHECK(ops.suspend(&xfce, handle, &backend) == PROS_DML_OK, 42);
    CHECK(mock.suspend_send_count == 1u &&
          backend.slots[0].last_control_nonce == handle &&
          backend.slots[0].cooperatively_suspended == 1u, 42);
    CHECK(ops.resume(&xfce, handle, &backend) == PROS_DML_OK, 42);
    CHECK(mock.resume_send_count == 1u &&
          backend.slots[0].last_control_nonce == handle + 1u &&
          backend.slots[0].cooperatively_suspended == 0u, 42);
    mock.wait_eagain_count = 2u;
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 42);
    CHECK(mock.stop_send_count == 1u &&
          mock.last_control_command == MOCK_CONTROL_STOP &&
          mock.last_control_nonce == handle + 2u &&
          pros_dml_native_backend_active_count(&backend) == 0u, 42);

    /* A nonresponsive process times out without force-stop and keeps ownership. */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = 43u;
    mock.wait_eagain_count = 1000u;
    mock.ack_eagain_count = 32u;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,

                                       mock_invoke, &mock) == PROS_DML_OK, 4);
    handle = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_OK, 4);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_EBACKEND, 4);
    CHECK(pros_dml_native_backend_active_count(&backend) == 1u &&
          mock.stop_send_count == 1u && mock.close_count == 0u, 4);
    mock.ack_eagain_count = 0u;
    mock.wait_eagain_count = 2u;
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 4);
    CHECK(mock.stop_send_count == 1u && mock.close_count == 2u, 4);
    CHECK(pros_dml_native_backend_active_count(&backend) == 0u, 4);

    /* Unexpected positive IPC_SEND status must not mark STOP as delivered. */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = 46u;
    mock.wait_eagain_count = 2u; /* Retry STOP, then wait after ACK. */
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_OK, 41);
    ops = pros_dml_native_backend_runtime_ops();
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_OK, 41);
    mock.stop_send_result_override_enabled = 1u;
    mock.stop_send_result_override = sizeof(struct mock_control_message);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_EBACKEND, 41);
    CHECK(mock.stop_send_count == 1u &&
          pros_dml_native_backend_active_count(&backend) == 1u, 41);
    mock.stop_send_result_override_enabled = 0u;
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 41);
    CHECK(mock.stop_send_count == 2u &&
          pros_dml_native_backend_active_count(&backend) == 0u, 41);

    /* Explicit force-stop is a fallback only after graceful ACK timeout. */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = 44u;
    /* Initial WAIT plus all 32 receive-poll WAITs remain EAGAIN. */
    mock.wait_eagain_count = 33u;
    mock.ack_eagain_count = 32u;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 1u,
                                       mock_verify_executable, &mock,

                                       mock_invoke, &mock) == PROS_DML_OK, 5);
    handle = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_OK, 5);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 5);
    CHECK(mock.stop_send_count == 1u && mock.close_count == 2u, 5);
    {
        uint32_t terminate_seen = 0u;
        for (uint32_t i = 0u; i < mock.count; ++i)
            if (mock.numbers[i] == PROS_DML_SYS_PROCESS_TERMINATE)
                terminate_seen = 1u;
        CHECK(terminate_seen == 1u, 5);
    }

    /* An unexpected WAIT error is not a graceful-shutdown timeout and
     * must never trigger the explicitly enabled force-stop policy. */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = 441u;
    mock.wait_eagain_count = 1u;
    mock.wait_error_once = 1u;
    mock.wait_error = PROSENJIT_SYSCALL_EBADF;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 1u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_OK, 51);
    handle = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_OK, 51);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_EBACKEND, 51);
    {
        uint32_t terminate_seen = 0u;
        for (uint32_t i = 0u; i < mock.count; ++i)
            if (mock.numbers[i] == PROS_DML_SYS_PROCESS_TERMINATE)
                terminate_seen = 1u;
        CHECK(terminate_seen == 0u &&
              pros_dml_native_backend_active_count(&backend) == 1u, 51);
    }
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 51);

    /* Status syscalls must return exactly zero: a positive close result
     * cannot release the retained endpoint ownership record. */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = 442u;
    mock.wait_eagain_count = 1u;
    mock.close_result_override_enabled = 1u;
    mock.close_result_override = 1u;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_OK, 52);
    handle = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_OK, 52);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_EBACKEND, 52);
    CHECK(pros_dml_native_backend_active_count(&backend) == 1u &&
          mock.close_count == 0u, 52);
    mock.close_result_override_enabled = 0u;
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 52);
    CHECK(mock.close_count == 2u &&
          pros_dml_native_backend_active_count(&backend) == 0u, 52);

    /* A positive cleanup-retry status must retain the provider token. */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = 443u;
    mock.spawn_cleanup_token = 0xABC125u;
    mock.cleanup_result_override_enabled = 1u;
    mock.cleanup_result_override = 1u;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_OK, 53);
    handle = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_EBACKEND, 53);
    CHECK(handle != 0u &&
          pros_dml_native_backend_active_count(&backend) == 1u, 53);
    mock.cleanup_result_override_enabled = 0u;
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 53);
    CHECK(pros_dml_native_backend_active_count(&backend) == 0u, 53);

    /* Positive PROCESS_TERMINATE status is not a confirmed termination. */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = 444u;
    /* Initial WAIT plus all 32 receive-poll WAITs remain EAGAIN. */
    mock.wait_eagain_count = 33u;
    mock.ack_eagain_count = 32u;
    mock.terminate_result_override_enabled = 1u;
    mock.terminate_result_override = 1u;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 1u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_OK, 54);
    handle = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_OK, 54);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_EBACKEND, 54);
    CHECK(pros_dml_native_backend_active_count(&backend) == 1u &&
          mock.close_count == 0u, 54);
    mock.terminate_result_override_enabled = 0u;
    /* The next WAIT observes exit without an ACK/confirmed terminate. */
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_ECHILD_EXITED, 54);
    CHECK(pros_dml_native_backend_active_count(&backend) == 1u &&
          mock.close_count == 2u &&
          backend.slots[0].child_exit_pending == 1u, 54);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 54);

    /* A failed cleanup retry retains a rollback handle and its control channel. */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = 45u;
    mock.spawn_cleanup_token = 0xABC123u;
    mock.cleanup_failures = 1u;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,

                                       mock_invoke, &mock) == PROS_DML_OK, 6);
    handle = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_EBACKEND, 6);
    CHECK(handle != 0u && pros_dml_native_backend_active_count(&backend) == 1u, 6);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 6);
    CHECK(mock.close_count == 2u &&
          pros_dml_native_backend_active_count(&backend) == 0u, 6);

    /* Spawn failure with pending provider cleanup still returns a rollback handle. */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = PROSENJIT_SYSCALL_EPERM;
    mock.spawn_cleanup_token = 0xABC124u;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,

                                       mock_invoke, &mock) == PROS_DML_OK, 7);
    handle = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_EBACKEND, 7);
    CHECK(handle != 0u && pros_dml_native_backend_active_count(&backend) == 1u, 7);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 7);
    CHECK(mock.close_count == 2u &&
          pros_dml_native_backend_active_count(&backend) == 0u, 7);

    /* Duplicate cleanup tokens would alias kernel rollback ownership.
     * Reject the corrupted public slot table before issuing another syscall. */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = PROSENJIT_SYSCALL_EPERM;
    /* Start rollback and the explicit retry must both fail initially. */
    mock.spawn_cleanup_token = 0xABC126u;
    mock.cleanup_failures = 2u;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_OK, 81);
    handle = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_EBACKEND, 81);
    CHECK(handle != 0u && backend.slots[0].cleanup_token == 0xABC126u, 81);
    /* The first retry must fail while preserving cleanup-token ownership. */
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_EBACKEND, 81);
    CHECK(backend.slots[0].cleanup_token == 0xABC126u &&
          pros_dml_native_backend_active_count(&backend) == 1u, 81);
    saved_next_runtime_handle = backend.next_runtime_handle;
    backend.slots[1].state = 2u;
    backend.slots[1].runtime_handle = handle + 1u;
    backend.slots[1].cleanup_token = backend.slots[0].cleanup_token;
    (void)snprintf(backend.slots[1].desktop_id,
                   sizeof(backend.slots[1].desktop_id), "other");
    backend.next_runtime_handle = handle + 2u;
    CHECK(pros_dml_native_backend_active_count(&backend) == 0u, 81);
    backend.slots[1] = (struct pros_dml_native_process_slot){0};
    backend.next_runtime_handle = saved_next_runtime_handle;
    mock.cleanup_failures = 0u;
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 81);
    CHECK(pros_dml_native_backend_active_count(&backend) == 0u, 81);

    /*
     * Every ACK field and both independent byte counts are security-sensitive.
     * Reject each malformed response without releasing the owned child/IPC
     * capabilities; after the mock transport is repaired, retry must succeed.
     */
    for (uint32_t fault = 1u; fault <= 9u; ++fault) {
        mock = (struct mock_syscalls){0};
        mock.spawn_result = 46u;
        mock.wait_eagain_count = 1u;
        mock.ack_fault_mode = fault;
        CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                           mock_verify_executable, &mock,
                                           mock_invoke, &mock) == PROS_DML_OK, 8);
        handle = 0u;
        CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_OK, 8);
        CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_EBACKEND, 8);
        CHECK(pros_dml_native_backend_active_count(&backend) == 1u &&
              mock.close_count == 0u, 8);
        mock.ack_fault_mode = 0u;
        /* The child is still alive while the repaired ACK is retried. */
        mock.wait_eagain_count = 1u;
        CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 8);
        CHECK(pros_dml_native_backend_active_count(&backend) == 0u &&
              mock.close_count == 2u, 8);
    }

    /* An independently exited child is surfaced as failure, not a
     * successful graceful STOP. Its endpoint ownership is retryable. */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = 448u;
    mock.wait_exit_code = 19;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_OK, 56);
    handle = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_OK, 56);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_ECHILD_EXITED, 56);
    CHECK(pros_dml_native_backend_active_count(&backend) == 1u &&
          backend.slots[0].pid == 0u &&
          backend.slots[0].child_exit_pending == 1u &&
          mock.close_count == 2u, 56);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 56);
    CHECK(pros_dml_native_backend_active_count(&backend) == 0u, 56);

    /*
     * A child that exits during the bounded ACK receive loop is detected by
     * the in-loop PROCESS_WAIT poll, even when no valid ACK is available.
     */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = 449u;
    mock.wait_eagain_count = 1u; /* Start live; exit on the receive-poll WAIT. */
    mock.ack_eagain_count = 1u;
    mock.wait_exit_code = 23;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_OK, 57);
    handle = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_OK, 57);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_ECHILD_EXITED, 57);
    CHECK(pros_dml_native_backend_active_count(&backend) == 1u &&
          backend.slots[0].pid == 0u &&
          backend.slots[0].child_exit_pending == 1u &&
          mock.close_count == 2u, 57);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 57);
    CHECK(pros_dml_native_backend_active_count(&backend) == 0u, 57);

    /* Runtime handles remain bound to their desktop ID. */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = 47u;
    mock.wait_eagain_count = 1u;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,

                                       mock_invoke, &mock) == PROS_DML_OK, 9);
    handle = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_OK, 9);
    CHECK(ops.stop(&wrong, handle, &backend) == PROS_DML_EINVAL, 9);
    wrong = xfce;
    wrong.id[5] = 'x';
    CHECK(ops.stop(&wrong, handle, &backend) == PROS_DML_EINVAL, 9);
    CHECK(mock.count == 2u, 9);
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 9);

    /* Invalid paths and roots fail before any syscall. */
    mock = (struct mock_syscalls){0};
    CHECK(pros_dml_native_backend_init(&backend, "/system/../escape", 0u,
                                       mock_verify_executable, &mock,

                                       mock_invoke, &mock) == PROS_DML_EINVAL, 10);
    CHECK(pros_dml_native_backend_init(&backend, "/system/desk top", 0u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_EINVAL, 10);
    CHECK(pros_dml_native_backend_init(&backend, "/..", 0u,
                                       mock_verify_executable, &mock,

                                       mock_invoke, &mock) == PROS_DML_EINVAL, 10);
    CHECK(pros_dml_native_backend_init(&backend, "/.", 0u,
                                       mock_verify_executable, &mock,

                                       mock_invoke, &mock) == PROS_DML_EINVAL, 10);
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,

                                       mock_invoke, &mock) == PROS_DML_OK, 10);
    backend.package_root[17] = 'x'; /* Noncanonical bytes after the NUL. */
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_EINVAL &&
          mock.count == 0u, 10);
    backend.package_root[17] = '\0'; /* Restore the deliberately corrupted padding. */
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_OK, 10);
    unsafe = make_manifest("xfce", "../bin/evil");
    CHECK(ops.start(&unsafe, &handle, &backend) == PROS_DML_EINVAL, 10);
    unsafe = xfce;
    unsafe.id[5] = 'x'; /* Hidden suffix after the NUL in the fixed-width ID. */
    CHECK(ops.start(&unsafe, &handle, &backend) == PROS_DML_EINVAL, 10);
    unsafe = xfce;
    unsafe.entry_point[15] = 'x';
    CHECK(ops.start(&unsafe, &handle, &backend) == PROS_DML_EINVAL, 10);
    unsafe = xfce;
    unsafe.required_features = 0u;
    CHECK(ops.start(&unsafe, &handle, &backend) == PROS_DML_EFEATURE, 10);
    unsafe = xfce;
    unsafe.abi_version++;
    CHECK(ops.start(&unsafe, &handle, &backend) == PROS_DML_EINVAL, 10);
    unsafe = xfce;
    unsafe.dependency_count = 1u;
    (void)snprintf(unsafe.dependencies[0],
                   sizeof(unsafe.dependencies[0]), "%s", "bad/id");
    CHECK(ops.start(&unsafe, &handle, &backend) == PROS_DML_EINVAL, 10);
    unsafe = xfce;
    unsafe.dependency_count = 1u;
    (void)snprintf(unsafe.dependencies[0],
                   sizeof(unsafe.dependencies[0]), "%s", "xfce");
    CHECK(ops.start(&unsafe, &handle, &backend) == PROS_DML_EINVAL, 10);
    unsafe = xfce;
    unsafe.dependency_count = PROS_DML_MAX_DEPENDENCIES + 1u;
    CHECK(ops.start(&unsafe, &handle, &backend) == PROS_DML_EINVAL, 10);
    CHECK(mock.count == 0u, 10);

    /* A failed IPC_CREATE that unexpectedly publishes an RDX endpoint
     * must retain it when close fails, then allow a later stop retry. */
    mock = (struct mock_syscalls){0};
    mock.ipc_create_error = 1u;
    mock.ipc_create_error_receive = 0x10002u;
    mock.close_failures = 1u;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_OK, 55);
    handle = 0u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_EBACKEND, 55);
    CHECK(handle != 0u &&
          pros_dml_native_backend_active_count(&backend) == 1u, 55);
    mock.close_failures = 0u;
    CHECK(ops.stop(&xfce, handle, &backend) == PROS_DML_OK, 55);
    CHECK(pros_dml_native_backend_active_count(&backend) == 0u, 55);

    /* A backend may never claim a zero PID as a successful process launch. */
    mock.spawn_result = 0u;
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,

                                       mock_invoke, &mock) == PROS_DML_OK, 11);
    handle = 99u;
    CHECK(ops.start(&xfce, &handle, &backend) == PROS_DML_EBACKEND, 11);
    CHECK(handle == 0u && pros_dml_native_backend_active_count(&backend) == 0u, 11);

    /* The native adapter plugs into the existing dependency/session runtime. */
    mock = (struct mock_syscalls){0};
    mock.spawn_result = 48u;
    mock.wait_eagain_count = 1u;
    CHECK(pros_dml_init(&manager, PROS_DML_FEATURE_SESSION_CONTROL_V2) == PROS_DML_OK, 12);
    CHECK(pros_dml_register(&manager, &xfce) == PROS_DML_OK, 12);
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,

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

    /* Runtime preserves FAILED state after an unacknowledged child exit,
     * then permits a bounded cleanup retry that releases the backend slot. */
    runtime = (struct pros_dml_runtime){0};
    manager = (struct pros_dml_manager){0};
    backend = (struct pros_dml_native_backend){0};
    mock = (struct mock_syscalls){0};
    mock.spawn_result = 449u;
    mock.wait_exit_code = 23u;
    CHECK(pros_dml_init(&manager, PROS_DML_FEATURE_SESSION_CONTROL_V2) == PROS_DML_OK, 57);
    CHECK(pros_dml_register(&manager, &xfce) == PROS_DML_OK, 57);
    CHECK(pros_dml_native_backend_init(&backend, "/system/desktops", 0u,
                                       mock_verify_executable, &mock,
                                       mock_invoke, &mock) == PROS_DML_OK, 57);
    CHECK(pros_dml_runtime_init(&runtime, &manager, &ops, &backend) == PROS_DML_OK, 57);
    CHECK(pros_dml_runtime_start(&runtime, "xfce") == PROS_DML_OK, 57);
    CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_ECHILD_EXITED, 57);
    enum pros_dml_session_state failed_state = PROS_DML_SESSION_STOPPED;
    CHECK(pros_dml_get_state(&manager, "xfce", &failed_state) == PROS_DML_OK &&
          failed_state == PROS_DML_SESSION_FAILED &&
          pros_dml_native_backend_active_count(&backend) == 1u, 57);
    CHECK(pros_dml_runtime_stop(&runtime) == PROS_DML_OK, 57);
    CHECK(pros_dml_get_state(&manager, "xfce", &failed_state) == PROS_DML_OK &&
          failed_state == PROS_DML_SESSION_STOPPED &&
          pros_dml_native_backend_active_count(&backend) == 0u, 57);

    (void)puts("desktop native process backend tests passed");
    return 0;
}
