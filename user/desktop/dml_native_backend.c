#include "dml_native_backend.h"
#include "dml_session_control.h"

#include <stddef.h>

#define NATIVE_SLOT_FREE 0u
#define NATIVE_SLOT_RESERVED 1u
#define NATIVE_SLOT_ACTIVE 2u
#define NATIVE_STOP_POLL_LIMIT 32u

/*
 * The initial CPL3 stack is currently one 4-KiB page. Do not reserve the
 * kernel ABI's full 9-KiB maximum request on that stack: DML emits only one
 * bounded path as argv[0], so its maximum serialized request is the v2
 * header plus two copies of the bounded path (path and argv[0]).
 */
#define NATIVE_SPAWN_BLOB_MAX \
    (sizeof(pros_dml_process_spawn_request_v2) + \
     2u * PROS_DML_NATIVE_PATH_MAX)
_Static_assert(NATIVE_SPAWN_BLOB_MAX <=
               PROS_DML_PROCESS_SPAWN_MAX_REQUEST_BYTES,
               "DML spawn request exceeds shared process ABI limit");
_Static_assert(NATIVE_SPAWN_BLOB_MAX <= 2048u,
               "DML spawn request exceeds the CPL3 stack-frame budget");

typedef struct pros_dml_session_control_message native_control_message;
_Static_assert(sizeof(native_control_message) == 16u,
               "DML native STOP/ACK wire format must remain 16 bytes");

static uint64_t native_int80(uint64_t number, uint64_t arg1,
                             uint64_t arg2, uint64_t arg3, uint64_t arg4,
                             uint64_t *rdx_out, void *context)
{
    register uint64_t rax __asm__("rax") = number;
    register uint64_t rdi __asm__("rdi") = arg1;
    register uint64_t rsi __asm__("rsi") = arg2;
    register uint64_t rdx __asm__("rdx") = arg3;
    register uint64_t rcx __asm__("rcx") = arg4;
    (void)context;
    __asm__ volatile ("int $0x80"
                      : "+a"(rax), "+d"(rdx), "+c"(rcx)
                      : "D"(rdi), "S"(rsi)
                      : "r8", "r9", "r10", "r11", "memory", "cc");
    if (rdx_out)
        *rdx_out = rdx;
    return rax;
}

static int syscall_is_error(uint64_t value)
{
    return (value & (1ULL << 63)) != 0u;
}

static int fixed_string_length(const char *value, uint32_t capacity,
                               uint32_t *length_out)
{
    if (!value || !length_out)
        return 0;
    for (uint32_t i = 0u; i < capacity; ++i) {
        if (value[i] == '\0') {
            *length_out = i;
            return i != 0u;
        }
    }
    return 0;
}

static int fixed_string_padding_zero(const char *value,
                                       uint32_t capacity)
{
    uint32_t length = 0u;
    if (!value || capacity == 0u)
        return 0;
    while (length < capacity && value[length] != '\0')
        ++length;
    if (length == capacity)
        return 0;
    for (uint32_t i = length + 1u; i < capacity; ++i)
        if (value[i] != '\0')
            return 0;
    return 1;
}

static int identifier_valid(const char *value, uint32_t capacity,
                             uint32_t *length_out)
{
    uint32_t length = 0u;
    if (!fixed_string_length(value, capacity, &length) ||
        !fixed_string_padding_zero(value, capacity))
        return 0;
    for (uint32_t i = 0u; i < length; ++i) {
        char c = value[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
            return 0;
    }
    if ((length == 1u && value[0] == '.') ||
        (length == 2u && value[0] == '.' && value[1] == '.'))
        return 0;
    if (length_out)
        *length_out = length;
    return 1;
}

static int fixed_string_equal(const char *left, uint32_t left_length,
                              const char *right, uint32_t right_length)
{
    if (left_length != right_length)
        return 0;
    for (uint32_t i = 0u; i < left_length; ++i)
        if (left[i] != right[i])
            return 0;
    return 1;
}

static int path_component_valid(const char *path, uint32_t length)
{
    uint32_t component_start = 1u;
    if (!path || length == 0u || path[0] != '/')
        return 0;
    if (length == 1u)
        return 1;
    for (uint32_t i = 1u; i <= length; ++i) {
        if (i == length || path[i] == '/') {
            uint32_t component_length = i - component_start;
            if (component_length == 0u ||
                (component_length == 1u && path[component_start] == '.') ||
                (component_length == 2u && path[component_start] == '.' &&
                 path[component_start + 1u] == '.'))
                return 0;
            component_start = i + 1u;
        } else if (!((path[i] >= 'a' && path[i] <= 'z') ||
                     (path[i] >= 'A' && path[i] <= 'Z') ||
                     (path[i] >= '0' && path[i] <= '9') ||
                     path[i] == '_' || path[i] == '-' || path[i] == '.')) {
            return 0;
        }
    }
    return path[length - 1u] != '/';
}
static int relative_path_valid(const char *path, uint32_t capacity,
                               uint32_t *length_out)
{
    uint32_t length = 0u;
    uint32_t component_start = 0u;
    if (!length_out || !fixed_string_length(path, capacity, length_out))
        return 0;
    length = *length_out;
    if (path[0] == '/')
        return 0;
    for (uint32_t i = 0u; i <= length; ++i) {
        if (i == length || path[i] == '/') {
            uint32_t component_length = i - component_start;
            if (component_length == 0u ||
                (component_length == 1u && path[component_start] == '.') ||
                (component_length == 2u && path[component_start] == '.' &&
                 path[component_start + 1u] == '.'))
                return 0;
            component_start = i + 1u;
        } else if (!((path[i] >= 'a' && path[i] <= 'z') ||
                     (path[i] >= 'A' && path[i] <= 'Z') ||
                     (path[i] >= '0' && path[i] <= '9') ||
                     path[i] == '_' || path[i] == '-' || path[i] == '.')) {
            return 0;
        }
    }
    return 1;
}

static int backend_valid(const struct pros_dml_native_backend *backend)
{
    uint32_t root_length = 0u;
    if (!backend || backend->magic != PROS_DML_NATIVE_BACKEND_MAGIC ||
        backend->force_stop_enabled > 1u || !backend->invoke ||
        !backend->verify_executable || backend->next_runtime_handle == 0u ||
        !fixed_string_length(backend->package_root,
                             sizeof(backend->package_root), &root_length) ||
        !fixed_string_padding_zero(backend->package_root,
                                   sizeof(backend->package_root)) ||
        !path_component_valid(backend->package_root, root_length))
        return 0;
    for (uint32_t i = 0u; i < sizeof(backend->reserved); ++i)
        if (backend->reserved[i] != 0u)
            return 0;

    /*
     * Backend storage is caller-owned. Reject impossible slot states and
     * malformed ownership records before issuing another syscall. RESERVED
     * is transient inside native_start(); seeing it at a public entry point
     * means re-entry or interrupted/corrupted state, so fail closed.
     */
    for (uint32_t i = 0u; i < PROS_DML_NATIVE_MAX_PROCESSES; ++i) {
        const struct pros_dml_native_process_slot *slot = &backend->slots[i];
        uint32_t id_length = 0u;
        if (slot->state == NATIVE_SLOT_FREE) {
            if (slot->runtime_handle != 0u || slot->pid != 0u ||
                slot->cleanup_token != 0u ||
                slot->control_send_handle != 0u ||
                slot->control_receive_handle != 0u ||
                slot->last_control_nonce != 0u ||
                slot->pending_control_nonce != 0u ||
                slot->stop_nonce != 0u ||
                slot->pending_control_command != 0u ||
                slot->pending_control_sent != 0u ||
                slot->cooperatively_suspended != 0u ||
                slot->stop_sent != 0u || slot->stop_acknowledged != 0u ||
                slot->child_exit_pending != 0u)
                return 0;
            for (uint32_t j = 0u; j < sizeof(slot->desktop_id); ++j)
                if (slot->desktop_id[j] != '\0')
                    return 0;
            continue;
        }
        if (slot->state != NATIVE_SLOT_ACTIVE ||
            slot->runtime_handle == 0u ||
            slot->runtime_handle >= backend->next_runtime_handle ||
            slot->last_control_nonce < slot->runtime_handle - 1u ||
            slot->pending_control_sent > 1u ||
            slot->cooperatively_suspended > 1u ||
            slot->stop_sent > 1u || slot->stop_acknowledged > 1u ||
            slot->child_exit_pending > 1u ||
            ((slot->pending_control_command == 0u) !=
             (slot->pending_control_nonce == 0u)) ||
            (slot->pending_control_command != 0u &&
             slot->pending_control_command !=
                 PROS_DML_SESSION_CONTROL_SUSPEND &&
             slot->pending_control_command !=
                 PROS_DML_SESSION_CONTROL_RESUME) ||
            (slot->pending_control_command != 0u &&
             slot->pending_control_nonce <= slot->last_control_nonce) ||
            (slot->pending_control_command == 0u &&
             slot->pending_control_sent != 0u) ||
            (slot->stop_sent != 0u && slot->stop_nonce == 0u) ||
            (slot->stop_nonce != 0u &&
             slot->stop_nonce <= slot->last_control_nonce &&
             slot->stop_acknowledged == 0u) ||
            (slot->stop_acknowledged != 0u &&
             (slot->stop_sent == 0u ||
              slot->last_control_nonce < slot->stop_nonce)) ||
            (slot->child_exit_pending != 0u &&
             (slot->pid != 0u || slot->cleanup_token != 0u ||
              slot->stop_acknowledged != 0u)) ||
            (slot->control_send_handle != 0u &&
             slot->control_send_handle == slot->control_receive_handle) ||
            !identifier_valid(slot->desktop_id, sizeof(slot->desktop_id),
                              &id_length))
            return 0;
        if (slot->pid != 0u &&
            (slot->control_send_handle == 0u ||
             slot->control_receive_handle == 0u))
            return 0;
        if (slot->pid == 0u && slot->cleanup_token == 0u &&
            slot->control_send_handle == 0u &&
            slot->control_receive_handle == 0u &&
            slot->child_exit_pending == 0u)
            return 0;
        for (uint32_t j = 0u; j < i; ++j) {
            const struct pros_dml_native_process_slot *previous =
                &backend->slots[j];
            if (previous->state != NATIVE_SLOT_ACTIVE)
                continue;
            if (previous->runtime_handle == slot->runtime_handle ||
                (slot->pid != 0u && previous->pid == slot->pid) ||
                (slot->cleanup_token != 0u &&
                 previous->cleanup_token == slot->cleanup_token) ||
                (slot->control_send_handle != 0u &&
                 (slot->control_send_handle == previous->control_send_handle ||
                  slot->control_send_handle == previous->control_receive_handle)) ||
                (slot->control_receive_handle != 0u &&
                 (slot->control_receive_handle == previous->control_send_handle ||
                  slot->control_receive_handle == previous->control_receive_handle)))
                return 0;
        }
    }
    return 1;
}

static int build_package_path(const struct pros_dml_native_backend *backend,
                              const struct pros_dml_manifest *manifest,
                              char output[PROS_DML_NATIVE_PATH_MAX],
                              uint32_t *length_out)
{
    uint32_t root_length, id_length, entry_length;
    uint32_t cursor = 0u;
    if (!backend_valid(backend) || !manifest || !output || !length_out ||
        manifest->struct_size < sizeof(*manifest) ||
        manifest->abi_version != PROS_DML_ABI_VERSION ||
        manifest->dependency_count > PROS_DML_MAX_DEPENDENCIES ||
        !fixed_string_length(backend->package_root,
                             sizeof(backend->package_root), &root_length) ||
        !path_component_valid(backend->package_root, root_length) ||
        !identifier_valid(manifest->id, sizeof(manifest->id), &id_length) ||
        !relative_path_valid(manifest->entry_point,
                             sizeof(manifest->entry_point), &entry_length) ||
        !fixed_string_padding_zero(manifest->entry_point,
                                   sizeof(manifest->entry_point)))
        return 0;
    for (uint32_t i = 0u; i < PROS_DML_MAX_DEPENDENCIES; ++i) {
        const char *dependency = manifest->dependencies[i];
        uint32_t dependency_length = 0u;
        if (i < manifest->dependency_count) {
            if (!identifier_valid(dependency, PROS_DML_ID_MAX,
                                  &dependency_length) ||
                fixed_string_equal(dependency, dependency_length,
                                   manifest->id, id_length))
                return 0;
            for (uint32_t previous = 0u; previous < i; ++previous) {
                uint32_t previous_length = 0u;
                if (!fixed_string_length(manifest->dependencies[previous],
                                         PROS_DML_ID_MAX, &previous_length) ||
                    fixed_string_equal(dependency, dependency_length,
                                       manifest->dependencies[previous],
                                       previous_length))
                    return 0;
            }
        } else {
            for (uint32_t j = 0u; j < PROS_DML_ID_MAX; ++j)
                if (dependency[j] != '\0')
                    return 0;
        }
    }
    if ((root_length == 1u ? 0u : root_length) + 1u + id_length +
        1u + entry_length + 1u > PROS_DML_NATIVE_PATH_MAX)
        return 0;

    for (uint32_t i = 0u; i < root_length; ++i)
        output[cursor++] = backend->package_root[i];
    if (root_length != 1u)
        output[cursor++] = '/';
    for (uint32_t i = 0u; i < id_length; ++i)
        output[cursor++] = manifest->id[i];
    output[cursor++] = '/';
    for (uint32_t i = 0u; i < entry_length; ++i)
        output[cursor++] = manifest->entry_point[i];
    output[cursor] = '\0';
    *length_out = cursor;
    return 1;
}

static struct pros_dml_native_process_slot *reserve_slot(
    struct pros_dml_native_backend *backend)
{
    for (uint32_t i = 0u; i < PROS_DML_NATIVE_MAX_PROCESSES; ++i) {
        if (backend->slots[i].state == NATIVE_SLOT_FREE) {
            backend->slots[i].state = NATIVE_SLOT_RESERVED;
            return &backend->slots[i];
        }
    }
    return 0;
}

static void clear_slot(struct pros_dml_native_process_slot *slot)
{
    slot->runtime_handle = 0u;
    slot->pid = 0u;
    slot->cleanup_token = 0u;
    slot->control_send_handle = 0u;
    slot->control_receive_handle = 0u;
    slot->last_control_nonce = 0u;
    slot->pending_control_nonce = 0u;
    slot->stop_nonce = 0u;
    slot->pending_control_command = 0u;
    slot->pending_control_sent = 0u;
    slot->cooperatively_suspended = 0u;
    slot->stop_sent = 0u;
    slot->stop_acknowledged = 0u;
    slot->child_exit_pending = 0u;
    slot->state = NATIVE_SLOT_FREE;
    for (uint32_t i = 0u; i < sizeof(slot->desktop_id); ++i)
        slot->desktop_id[i] = '\0';
}

static struct pros_dml_native_process_slot *find_slot(
    struct pros_dml_native_backend *backend, uint64_t runtime_handle)
{
    if (!runtime_handle)
        return 0;
    for (uint32_t i = 0u; i < PROS_DML_NATIVE_MAX_PROCESSES; ++i) {
        if (backend->slots[i].state == NATIVE_SLOT_ACTIVE &&
            backend->slots[i].runtime_handle == runtime_handle)
            return &backend->slots[i];
    }
    return 0;
}

static int native_close_control_handle(
    struct pros_dml_native_backend *backend,
    struct pros_dml_native_process_slot *slot);

static int native_start(const struct pros_dml_manifest *manifest,
                        uint64_t *runtime_handle, void *context)
{
    struct pros_dml_native_backend *backend = context;
    struct pros_dml_native_process_slot *slot;
    uint8_t blob[NATIVE_SPAWN_BLOB_MAX] __attribute__((aligned(8)));
    pros_dml_process_spawn_request_v2 *request_v2 =
        (pros_dml_process_spawn_request_v2 *)(void *)blob;
    pros_dml_process_spawn_request_v1 *request = &request_v2->v1;
    char path[PROS_DML_NATIVE_PATH_MAX];
    uint32_t path_length = 0u;
    uint32_t cursor = (uint32_t)sizeof(*request_v2);
    uint64_t cleanup_token = 0u;
    uint64_t result;

    if (runtime_handle)
        *runtime_handle = 0u;
    if (!backend_valid(backend) || !manifest || !runtime_handle ||
        !build_package_path(backend, manifest, path, &path_length))
        return PROS_DML_EINVAL;
    if (cursor > sizeof(blob) || sizeof(blob) - cursor < 2u ||
        (uint64_t)path_length + 1u >
            (sizeof(blob) - cursor) / 2u)
        return PROS_DML_EINVAL;
    if ((manifest->required_features &
         PROS_DML_FEATURE_SESSION_CONTROL_V2) == 0u)
        return PROS_DML_EFEATURE;
    /*
     * Reserve the adapter before invoking caller code. A verifier callback
     * that re-enters this backend (or tries to reinitialize it) must fail
     * closed rather than racing the outer start operation.
     */
    slot = reserve_slot(backend);
    if (!slot)
        return PROS_DML_ENOSPC;
    if (backend->next_runtime_handle == UINT64_MAX) {
        clear_slot(slot);
        return PROS_DML_ENOSPC;
    }
    slot->runtime_handle = backend->next_runtime_handle++;
    slot->last_control_nonce = slot->runtime_handle - 1u;
    for (uint32_t i = 0u; i <= sizeof(manifest->id) - 1u; ++i) {
        slot->desktop_id[i] = manifest->id[i];
        if (manifest->id[i] == '\0')
            break;
    }

    /*
     * This package-manager callback is only a userspace preflight. It cannot
     * authorize the later VFS object or its bytes; PROCESS_SPAWN performs the
     * authoritative exact-snapshot admission in the kernel.
     */
    if (backend->verify_executable(path, manifest,
                                   backend->verify_context) != 1) {
        clear_slot(slot);
        return PROS_DML_EUNTRUSTED;
    }

    uint64_t control_receive_handle = 0u;
    result = backend->invoke(PROS_DML_SYS_IPC_CREATE, 0u, 0u, 0u, 0u,
                             &control_receive_handle, backend->invoke_context);
    if (syscall_is_error(result)) {
        backend->last_syscall_error = (int64_t)result;
        /* A failing IPC_CREATE must not leak an unexpectedly published RDX
         * endpoint. The kernel contract is transactional, but retain/retry
         * cleanup if a malformed implementation violates that contract. */
        slot->control_receive_handle = control_receive_handle;
        if (control_receive_handle != 0u) {
            int close_rc = native_close_control_handle(backend, slot);
            if (close_rc != PROS_DML_OK) {
                slot->state = NATIVE_SLOT_ACTIVE;
                *runtime_handle = slot->runtime_handle;
                return close_rc;
            }
        }
        clear_slot(slot);
        return PROS_DML_EBACKEND;
    }
    slot->control_send_handle = result;
    slot->control_receive_handle = control_receive_handle;
    if (result == 0u || control_receive_handle == 0u ||
        control_receive_handle == result) {
        /*
         * IPC_CREATE may have allocated one usable endpoint even when its
         * returned pair violates the adapter contract. Close every distinct
         * handle we can identify; if a close fails, retain the slot so the
         * runtime can retry cleanup through native_stop().
         */
        if (control_receive_handle == result)
            slot->control_receive_handle = 0u;
        int close_rc = native_close_control_handle(backend, slot);
        if (close_rc != PROS_DML_OK) {
            slot->state = NATIVE_SLOT_ACTIVE;
            *runtime_handle = slot->runtime_handle;
            return close_rc;
        }
        clear_slot(slot);
        return PROS_DML_EBACKEND;
    }

    for (uint32_t i = 0u; i < sizeof(blob); ++i)
        blob[i] = 0u;
    request->struct_size = 0u;
    request->abi_version = PROS_DML_PROCESS_SPAWN_ABI_VERSION_V2;
    request->argc = 1u;
    request->envc = 0u;
    request->path_offset = cursor;
    request_v2->control_to_child_handle = slot->control_send_handle;
    request_v2->control_from_child_handle = slot->control_receive_handle;
    for (uint32_t i = 0u; i <= path_length; ++i)
        blob[cursor + i] = (uint8_t)path[i];
    cursor += path_length + 1u;
    request->argv_offsets[0] = cursor;
    for (uint32_t i = 0u; i <= path_length; ++i)
        blob[cursor + i] = (uint8_t)path[i];
    cursor += path_length + 1u;
    request->struct_size = cursor;

    result = backend->invoke(PROS_DML_SYS_PROCESS_SPAWN,
        (uint64_t)(uintptr_t)blob, 0u, 0u, 0u, &cleanup_token,
        backend->invoke_context);
    if (syscall_is_error(result) || result == 0u) {
        backend->last_syscall_error = (int64_t)result;
        slot->cleanup_token = cleanup_token;
        if (cleanup_token == 0u) {
            uint64_t close_rc = backend->invoke(
                PROS_DML_SYS_HANDLE_CLOSE, slot->control_send_handle,
                0u, 0u, 0u, 0, backend->invoke_context);
            if (close_rc == PROSENJIT_SYSCALL_OK) {
                slot->control_send_handle = 0u;
                close_rc = backend->invoke(PROS_DML_SYS_HANDLE_CLOSE,
                    slot->control_receive_handle, 0u, 0u, 0u, 0,
                    backend->invoke_context);
                if (close_rc == PROSENJIT_SYSCALL_OK) {
                    clear_slot(slot);
                    return PROS_DML_EBACKEND;
                }
            }
            backend->last_syscall_error = (int64_t)close_rc;
        }
        slot->state = NATIVE_SLOT_ACTIVE;
        *runtime_handle = slot->runtime_handle;
        return PROS_DML_EBACKEND;
    }

    slot->pid = result;
    slot->cleanup_token = cleanup_token;
    slot->state = NATIVE_SLOT_ACTIVE;
    *runtime_handle = slot->runtime_handle;

    if (slot->cleanup_token != 0u) {
        uint64_t cleanup_rc = backend->invoke(
            PROS_DML_SYS_PROCESS_SPAWN_CLEANUP_RETRY,
            slot->cleanup_token, 0u, 0u, 0u, 0,
            backend->invoke_context);
        if (cleanup_rc != PROSENJIT_SYSCALL_OK) {
            backend->last_syscall_error = (int64_t)cleanup_rc;
            return PROS_DML_EBACKEND;
        }
        slot->cleanup_token = 0u;
    }
    return PROS_DML_OK;
}

static uint64_t native_yield(struct pros_dml_native_backend *backend)
{
    uint64_t result = backend->invoke(PROS_DML_SYS_SCHED_YIELD,
        0u, 0u, 0u, 0u, 0, backend->invoke_context);
    if (result == PROSENJIT_SYSCALL_OK ||
        result == PROS_DML_SYSCALL_INTERNAL_BLOCK)
        return PROSENJIT_SYSCALL_OK;
    return result;
}

static uint64_t native_wait_until_exit(
    struct pros_dml_native_backend *backend,
    struct pros_dml_native_process_slot *slot,
    int32_t *exit_code)
{
    for (uint32_t i = 0u; i < NATIVE_STOP_POLL_LIMIT; ++i) {
        uint64_t result = backend->invoke(PROS_DML_SYS_PROCESS_WAIT,
            slot->pid, (uint64_t)(uintptr_t)exit_code, 0u, 0u, 0,
            backend->invoke_context);
        if (result == PROSENJIT_SYSCALL_OK) {
            slot->pid = 0u;
            return result;
        }
        if (result != PROS_DML_SYSCALL_EAGAIN)
            return result;
        result = native_yield(backend);
        if (result != PROSENJIT_SYSCALL_OK)
            return result;
    }
    return PROS_DML_SYSCALL_EAGAIN;
}

static int native_close_control_handle(
    struct pros_dml_native_backend *backend,
    struct pros_dml_native_process_slot *slot)
{
    if (slot->control_send_handle != 0u) {
        uint64_t result = backend->invoke(PROS_DML_SYS_HANDLE_CLOSE,
            slot->control_send_handle, 0u, 0u, 0u, 0,
            backend->invoke_context);
        if (result != PROSENJIT_SYSCALL_OK) {
            backend->last_syscall_error = (int64_t)result;
            return PROS_DML_EBACKEND;
        }
        slot->control_send_handle = 0u;
    }
    if (slot->control_receive_handle != 0u) {
        uint64_t result = backend->invoke(PROS_DML_SYS_HANDLE_CLOSE,
            slot->control_receive_handle, 0u, 0u, 0u, 0,
            backend->invoke_context);
        if (result != PROSENJIT_SYSCALL_OK) {
            backend->last_syscall_error = (int64_t)result;
            return PROS_DML_EBACKEND;
        }
        slot->control_receive_handle = 0u;
    }
    return PROS_DML_OK;
}

static int native_control_request(
    struct pros_dml_native_backend *backend,
    struct pros_dml_native_process_slot *slot,
    uint16_t command)
{
    if (!backend || !slot ||
        (command != PROS_DML_SESSION_CONTROL_SUSPEND &&
         command != PROS_DML_SESSION_CONTROL_RESUME) ||
        slot->pid == 0u || slot->child_exit_pending != 0u ||
        slot->control_send_handle == 0u ||
        slot->control_receive_handle == 0u || slot->stop_sent != 0u)
        return PROS_DML_ESTATE;

    if (slot->pending_control_command != 0u) {
        if (slot->pending_control_command != command)
            return PROS_DML_ESTATE;
    } else {
        if (slot->last_control_nonce == UINT64_MAX)
            return PROS_DML_ENOSPC;
        slot->pending_control_nonce = slot->last_control_nonce + 1u;
        slot->pending_control_command = command;
        slot->pending_control_sent = 0u;
    }

    if (slot->pending_control_sent == 0u) {
        native_control_message request = {
            PROS_DML_SESSION_CONTROL_MAGIC,
            PROS_DML_SESSION_CONTROL_VERSION,
            command,
            slot->pending_control_nonce
        };
        uint64_t result = backend->invoke(
            PROS_DML_SYS_IPC_SEND, slot->control_send_handle,
            (uint64_t)(uintptr_t)&request, sizeof(request), 0u, 0,
            backend->invoke_context);
        if (syscall_is_error(result) || result != PROSENJIT_SYSCALL_OK) {
            backend->last_syscall_error = (int64_t)result;
            return PROS_DML_EBACKEND;
        }
        slot->pending_control_sent = 1u;
    }

    for (uint32_t i = 0u; i < NATIVE_STOP_POLL_LIMIT; ++i) {
        native_control_message reply = {0};
        uint32_t received = 0u;
        uint64_t result = backend->invoke(
            PROS_DML_SYS_IPC_TRY_RECEIVE, slot->control_receive_handle,
            (uint64_t)(uintptr_t)&reply, sizeof(reply),
            (uint64_t)(uintptr_t)&received, 0, backend->invoke_context);
        if (result == PROS_DML_SYSCALL_EAGAIN) {
            result = native_yield(backend);
            if (result != PROSENJIT_SYSCALL_OK) {
                backend->last_syscall_error = (int64_t)result;
                return PROS_DML_EBACKEND;
            }
            continue;
        }
        if (syscall_is_error(result) || result != sizeof(reply) ||
            received != sizeof(reply) ||
            reply.magic != PROS_DML_SESSION_CONTROL_MAGIC ||
            reply.version != PROS_DML_SESSION_CONTROL_VERSION ||
            reply.command != PROS_DML_SESSION_CONTROL_ACK ||
            reply.nonce != slot->pending_control_nonce) {
            backend->last_syscall_error = (int64_t)result;
            return PROS_DML_EBACKEND;
        }
        slot->last_control_nonce = slot->pending_control_nonce;
        slot->cooperatively_suspended =
            (command == PROS_DML_SESSION_CONTROL_SUSPEND) ? 1u : 0u;
        slot->pending_control_nonce = 0u;
        slot->pending_control_command = 0u;
        slot->pending_control_sent = 0u;
        return PROS_DML_OK;
    }

    /* Retain the exact nonce/command so retries cannot consume a stale ACK. */
    return PROS_DML_EAGAIN;
}

static int native_manifest_matches_slot(
    const struct pros_dml_native_process_slot *slot,
    const struct pros_dml_manifest *manifest)
{
    uint32_t expected_length = 0u, supplied_length = 0u;
    if (!slot || !manifest ||
        !identifier_valid(slot->desktop_id, sizeof(slot->desktop_id),
                          &expected_length) ||
        !identifier_valid(manifest->id, sizeof(manifest->id),
                          &supplied_length) ||
        expected_length != supplied_length)
        return 0;
    return fixed_string_equal(slot->desktop_id, expected_length,
                              manifest->id, supplied_length);
}

static int native_suspend(const struct pros_dml_manifest *manifest,
                          uint64_t runtime_handle, void *context)
{
    struct pros_dml_native_backend *backend = context;
    struct pros_dml_native_process_slot *slot;
    int32_t exit_code = 0;
    uint64_t result;
    if (!backend_valid(backend) || !manifest)
        return PROS_DML_EINVAL;
    slot = find_slot(backend, runtime_handle);
    if (!slot || !native_manifest_matches_slot(slot, manifest))
        return PROS_DML_EINVAL;
    if (slot->cooperatively_suspended != 0u &&
        slot->pending_control_command == 0u)
        return PROS_DML_OK;
    if (slot->pid == 0u || slot->child_exit_pending != 0u)
        return PROS_DML_ECHILD_EXITED;
    result = backend->invoke(PROS_DML_SYS_PROCESS_WAIT, slot->pid,
        (uint64_t)(uintptr_t)&exit_code, 0u, 0u, 0, backend->invoke_context);
    if (result == PROSENJIT_SYSCALL_OK) {
        slot->pid = 0u;
        slot->child_exit_pending = 1u;
        backend->last_syscall_error = (int64_t)exit_code;
        return PROS_DML_ECHILD_EXITED;
    }
    if (result != PROS_DML_SYSCALL_EAGAIN) {
        backend->last_syscall_error = (int64_t)result;
        return PROS_DML_EBACKEND;
    }
    return native_control_request(
        backend, slot, PROS_DML_SESSION_CONTROL_SUSPEND);
}

static int native_resume(const struct pros_dml_manifest *manifest,
                         uint64_t runtime_handle, void *context)
{
    struct pros_dml_native_backend *backend = context;
    struct pros_dml_native_process_slot *slot;
    int32_t exit_code = 0;
    uint64_t result;
    if (!backend_valid(backend) || !manifest)
        return PROS_DML_EINVAL;
    slot = find_slot(backend, runtime_handle);
    if (!slot || !native_manifest_matches_slot(slot, manifest))
        return PROS_DML_EINVAL;
    if (slot->cooperatively_suspended == 0u &&
        slot->pending_control_command == 0u)
        return PROS_DML_OK;
    if (slot->pid == 0u || slot->child_exit_pending != 0u)
        return PROS_DML_ECHILD_EXITED;
    result = backend->invoke(PROS_DML_SYS_PROCESS_WAIT, slot->pid,
        (uint64_t)(uintptr_t)&exit_code, 0u, 0u, 0, backend->invoke_context);
    if (result == PROSENJIT_SYSCALL_OK) {
        slot->pid = 0u;
        slot->child_exit_pending = 1u;
        backend->last_syscall_error = (int64_t)exit_code;
        return PROS_DML_ECHILD_EXITED;
    }
    if (result != PROS_DML_SYSCALL_EAGAIN) {
        backend->last_syscall_error = (int64_t)result;
        return PROS_DML_EBACKEND;
    }
    return native_control_request(
        backend, slot, PROS_DML_SESSION_CONTROL_RESUME);
}

static int native_poll(const struct pros_dml_manifest *manifest,
                       uint64_t runtime_handle, void *context)
{
    struct pros_dml_native_backend *backend = context;
    struct pros_dml_native_process_slot *slot;
    int32_t exit_code = 0;
    uint64_t result;
    uint32_t expected_length = 0u, supplied_length = 0u;

    if (!backend_valid(backend) || !manifest)
        return PROS_DML_EINVAL;
    slot = find_slot(backend, runtime_handle);
    if (!slot ||
        !identifier_valid(slot->desktop_id, sizeof(slot->desktop_id),
                          &expected_length) ||
        !identifier_valid(manifest->id, sizeof(manifest->id),
                          &supplied_length) ||
        expected_length != supplied_length)
        return PROS_DML_EINVAL;
    for (uint32_t i = 0u; i < expected_length; ++i)
        if (slot->desktop_id[i] != manifest->id[i])
            return PROS_DML_EINVAL;

    if (slot->child_exit_pending != 0u || slot->pid == 0u)
        return PROS_DML_ECHILD_EXITED;
    result = backend->invoke(PROS_DML_SYS_PROCESS_WAIT, slot->pid,
        (uint64_t)(uintptr_t)&exit_code, 0u, 0u, 0, backend->invoke_context);
    if (result == PROSENJIT_SYSCALL_EAGAIN)
        return PROS_DML_OK;
    if (result != PROSENJIT_SYSCALL_OK) {
        backend->last_syscall_error = (int64_t)result;
        return PROS_DML_EBACKEND;
    }

    /* PROCESS_WAIT reaps the exited child; retain its slot until stop cleanup. */
    slot->pid = 0u;
    slot->child_exit_pending = 1u;
    backend->last_syscall_error = (int64_t)exit_code;
    return PROS_DML_ECHILD_EXITED;
}

static int native_stop(const struct pros_dml_manifest *manifest,
                       uint64_t runtime_handle, void *context)
{
    struct pros_dml_native_backend *backend = context;
    struct pros_dml_native_process_slot *slot;
    int32_t exit_code = 0;
    uint64_t result;
    uint32_t start_rollback = 0u;

    if (!backend_valid(backend) || !manifest)
        return PROS_DML_EINVAL;
    slot = find_slot(backend, runtime_handle);
    if (!slot)
        return PROS_DML_EINVAL;
    {
        uint32_t expected_length = 0u, supplied_length = 0u;
        if (!identifier_valid(slot->desktop_id, sizeof(slot->desktop_id),
                              &expected_length) ||
            !identifier_valid(manifest->id, sizeof(manifest->id),
                              &supplied_length) ||
            expected_length != supplied_length)
            return PROS_DML_EINVAL;
        for (uint32_t i = 0u; i < expected_length; ++i)
            if (slot->desktop_id[i] != manifest->id[i])
                return PROS_DML_EINVAL;
    }

    /* A pending provider token means this slot belongs to a failed
     * start transaction, not a session that was successfully published. */
    start_rollback = slot->cleanup_token != 0u;
    if (slot->cleanup_token != 0u) {
        result = backend->invoke(
            PROS_DML_SYS_PROCESS_SPAWN_CLEANUP_RETRY,
            slot->cleanup_token, 0u, 0u, 0u, 0, backend->invoke_context);
        if (result != PROSENJIT_SYSCALL_OK) {
            backend->last_syscall_error = (int64_t)result;
            return PROS_DML_EBACKEND;
        }
        slot->cleanup_token = 0u;
    }

    if (slot->child_exit_pending != 0u) {
        int close_rc = native_close_control_handle(backend, slot);
        if (close_rc != PROS_DML_OK)
            return close_rc;
        clear_slot(slot);
        return PROS_DML_OK;
    }
    if (slot->pid == 0u) {
        int close_rc = native_close_control_handle(backend, slot);
        if (close_rc != PROS_DML_OK)
            return close_rc;
        clear_slot(slot);
        return PROS_DML_OK;
    }
    if (slot->control_send_handle == 0u ||
        slot->control_receive_handle == 0u) {
        backend->last_syscall_error = (int64_t)PROSENJIT_SYSCALL_EBADF;
        return PROS_DML_EBACKEND;
    }

    /* First reap a process that exited independently of the session manager. */
    result = backend->invoke(PROS_DML_SYS_PROCESS_WAIT, slot->pid,
        (uint64_t)(uintptr_t)&exit_code, 0u, 0u, 0, backend->invoke_context);
    if (result == PROSENJIT_SYSCALL_OK) {
        uint32_t graceful_ack = slot->stop_acknowledged;
        slot->pid = 0u;
        int close_rc = native_close_control_handle(backend, slot);
        if (close_rc != PROS_DML_OK)
            return close_rc;
        if (graceful_ack == 0u && start_rollback == 0u) {
            /*
             * A published session disappeared before completing STOP/ACK.
             * Reap it and close its control capabilities, but do not report a
             * graceful stop. Keep a retryable pid==0 owner slot so the runtime
             * records FAILED and a later stop retry releases it.
             */
            backend->last_syscall_error = (int64_t)exit_code;
            slot->child_exit_pending = 1u;
            return PROS_DML_ECHILD_EXITED;
        }
        /* A failed-start rollback is cleanup, not a live-session crash. */
        clear_slot(slot);
        return PROS_DML_OK;
    }
    if (result != PROS_DML_SYSCALL_EAGAIN) {
        backend->last_syscall_error = (int64_t)result;
        return PROS_DML_EBACKEND;
    }

    if (slot->pending_control_command != 0u) {
        int control_rc = native_control_request(
            backend, slot, slot->pending_control_command);
        if (control_rc != PROS_DML_OK)
            return control_rc;
    }

    if (!slot->stop_sent) {
        if (slot->stop_nonce == 0u) {
            if (slot->last_control_nonce == UINT64_MAX)
                return PROS_DML_ENOSPC;
            slot->stop_nonce = slot->last_control_nonce + 1u;
        }
        native_control_message stop_message = {
            PROS_DML_SESSION_CONTROL_MAGIC, PROS_DML_SESSION_CONTROL_VERSION,
            PROS_DML_SESSION_CONTROL_STOP, slot->stop_nonce
        };
        result = backend->invoke(PROS_DML_SYS_IPC_SEND,
            slot->control_send_handle,
            (uint64_t)(uintptr_t)&stop_message,
            (uint64_t)sizeof(stop_message), 0u, 0,
            backend->invoke_context);
        /*
         * IPC_SEND returns a status, not a byte count or handle. Only the
         * documented zero success value means the STOP request was accepted.
         * Keep stop_sent clear on any unexpected positive result so retry is
         * possible and the process is never assumed to have received STOP.
         */
        if (syscall_is_error(result) || result != PROSENJIT_SYSCALL_OK) {
            backend->last_syscall_error = (int64_t)result;
            return PROS_DML_EBACKEND;
        }
        slot->stop_sent = 1u;
    }

    if (!slot->stop_acknowledged) {
        for (uint32_t i = 0u; i < NATIVE_STOP_POLL_LIMIT; ++i) {
            native_control_message reply = {0};
            uint32_t received = 0u;
            result = backend->invoke(PROS_DML_SYS_IPC_TRY_RECEIVE,
                slot->control_receive_handle, (uint64_t)(uintptr_t)&reply,
                (uint64_t)sizeof(reply),
                (uint64_t)(uintptr_t)&received, 0,
                backend->invoke_context);
            if (result == PROS_DML_SYSCALL_EAGAIN) {
                /*
                 * A child may exit without publishing an ACK. Do not rely on
                 * an IPC wake to discover that crash: process exit is a
                 * separate completion signal. Poll WAIT inside the bounded
                 * receive window so an exited child cannot leave the manager
                 * yielding forever with a stale live PID.
                 */
                result = backend->invoke(PROS_DML_SYS_PROCESS_WAIT,
                    slot->pid, (uint64_t)(uintptr_t)&exit_code,
                    0u, 0u, 0, backend->invoke_context);
                if (result == PROSENJIT_SYSCALL_OK) {
                    uint32_t graceful_ack = slot->stop_acknowledged;
                    slot->pid = 0u;
                    int close_rc = native_close_control_handle(backend, slot);
                    if (close_rc != PROS_DML_OK)
                        return close_rc;
                    if (graceful_ack == 0u && start_rollback == 0u) {
                        backend->last_syscall_error = (int64_t)exit_code;
                        slot->child_exit_pending = 1u;
                        return PROS_DML_ECHILD_EXITED;
                    }
                    clear_slot(slot);
                    return PROS_DML_OK;
                }
                if (result != PROS_DML_SYSCALL_EAGAIN) {
                    backend->last_syscall_error = (int64_t)result;
                    return PROS_DML_EBACKEND;
                }
                result = native_yield(backend);
                if (result != PROSENJIT_SYSCALL_OK) {
                    backend->last_syscall_error = (int64_t)result;
                    return PROS_DML_EBACKEND;
                }
                continue;
            }
            if (syscall_is_error(result) ||
                result != sizeof(reply) || received != sizeof(reply) ||
                reply.magic != PROS_DML_SESSION_CONTROL_MAGIC ||
                reply.version != PROS_DML_SESSION_CONTROL_VERSION ||
                reply.command != PROS_DML_SESSION_CONTROL_ACK ||
                reply.nonce != slot->stop_nonce) {
                backend->last_syscall_error = (int64_t)result;
                return PROS_DML_EBACKEND;
            }
            slot->last_control_nonce = slot->stop_nonce;
            slot->stop_acknowledged = 1u;
            break;
        }
    }

    if (slot->stop_acknowledged) {
        result = native_wait_until_exit(backend, slot, &exit_code);
        if (result == PROSENJIT_SYSCALL_OK) {
            int close_rc = native_close_control_handle(backend, slot);
            if (close_rc != PROS_DML_OK)
                return close_rc;
            clear_slot(slot);
            return PROS_DML_OK;
        }
    } else {
        result = PROS_DML_SYSCALL_EAGAIN;
    }

    /* Force termination is a timeout policy, not an error-recovery path.
     * Preserve ownership and surface unexpected WAIT/transport failures. */
    if (result != PROS_DML_SYSCALL_EAGAIN) {
        backend->last_syscall_error = (int64_t)result;
        return PROS_DML_EBACKEND;
    }

    if (backend->force_stop_enabled == 1u) {
        result = backend->invoke(PROS_DML_SYS_PROCESS_TERMINATE, slot->pid,
            (uint64_t)(int64_t)PROS_DML_NATIVE_EXIT_FORCED,
            0u, 0u, 0, backend->invoke_context);
        if (result != PROSENJIT_SYSCALL_OK) {
            backend->last_syscall_error = (int64_t)result;
            return PROS_DML_EBACKEND;
        }
        result = native_wait_until_exit(backend, slot, &exit_code);
        if (result == PROSENJIT_SYSCALL_OK) {
            int close_rc = native_close_control_handle(backend, slot);
            if (close_rc != PROS_DML_OK)
                return close_rc;
            clear_slot(slot);
            return PROS_DML_OK;
        }
    }

    backend->last_syscall_error = (int64_t)result;
    return PROS_DML_EBACKEND;
}

static int backend_storage_uninitialized(
    const struct pros_dml_native_backend *backend)
{
    if (!backend || backend->magic != 0u ||
        backend->force_stop_enabled != 0u ||
        backend->reserved[0] != 0u || backend->reserved[1] != 0u ||
        backend->reserved[2] != 0u || backend->next_runtime_handle != 0u ||
        backend->last_syscall_error != 0 ||
        backend->verify_executable || backend->verify_context ||
        backend->invoke || backend->invoke_context)
        return 0;
    for (uint32_t i = 0u; i < sizeof(backend->package_root); ++i)
        if (backend->package_root[i] != '\0')
            return 0;
    for (uint32_t i = 0u; i < PROS_DML_NATIVE_MAX_PROCESSES; ++i) {
        const struct pros_dml_native_process_slot *slot = &backend->slots[i];
        if (slot->runtime_handle != 0u || slot->pid != 0u ||
            slot->cleanup_token != 0u || slot->control_send_handle != 0u ||
            slot->control_receive_handle != 0u ||
            slot->last_control_nonce != 0u ||
            slot->pending_control_nonce != 0u || slot->stop_nonce != 0u ||
            slot->pending_control_command != 0u ||
            slot->pending_control_sent != 0u ||
            slot->cooperatively_suspended != 0u || slot->state != 0u ||
            slot->stop_sent != 0u || slot->stop_acknowledged != 0u ||
            slot->child_exit_pending != 0u)
            return 0;
        for (uint32_t j = 0u; j < sizeof(slot->desktop_id); ++j)
            if (slot->desktop_id[j] != '\0')
                return 0;
    }
    return 1;
}

int pros_dml_native_backend_init(
    struct pros_dml_native_backend *backend,
    const char *package_root,
    uint32_t force_stop_enabled,
    pros_dml_native_verify_executable_fn verify_executable,
    void *verify_context,
    pros_dml_native_syscall_fn invoke,
    void *invoke_context)
{
    uint32_t root_length;
    if (!backend || force_stop_enabled > 1u || !verify_executable ||
        !fixed_string_length(package_root, PROS_DML_NATIVE_ROOT_MAX,
                             &root_length) ||
        !path_component_valid(package_root, root_length))
        return PROS_DML_EINVAL;

    /*
     * Reinitializing a live adapter would discard process and capability
     * ownership. Preserve the old state and require all children to be reaped
     * before the adapter can be reset. An interrupted RESERVED slot also
     * fails closed through backend_valid().
     */
    if (backend->magic == PROS_DML_NATIVE_BACKEND_MAGIC) {
        if (!backend_valid(backend))
            return PROS_DML_EINVAL;
        for (uint32_t i = 0u; i < PROS_DML_NATIVE_MAX_PROCESSES; ++i)
            if (backend->slots[i].state == NATIVE_SLOT_ACTIVE)
                return PROS_DML_ESTATE;
    } else if (!backend_storage_uninitialized(backend)) {
        return PROS_DML_EINVAL;
    }

    backend->magic = 0u;
    backend->force_stop_enabled = (uint8_t)force_stop_enabled;
    backend->reserved[0] = 0u;
    backend->reserved[1] = 0u;
    backend->reserved[2] = 0u;
    for (uint32_t i = 0u; i < sizeof(backend->package_root); ++i)
        backend->package_root[i] = '\0';
    for (uint32_t i = 0u; i <= root_length; ++i)
        backend->package_root[i] = package_root[i];
    backend->next_runtime_handle = 1u;
    backend->last_syscall_error = 0;
    backend->verify_executable = verify_executable;
    backend->verify_context = verify_context;
    backend->invoke = invoke ? invoke : native_int80;
    backend->invoke_context = invoke_context;
    for (uint32_t i = 0u; i < PROS_DML_NATIVE_MAX_PROCESSES; ++i)
        clear_slot(&backend->slots[i]);
    backend->magic = PROS_DML_NATIVE_BACKEND_MAGIC;
    return PROS_DML_OK;
}

struct pros_dml_runtime_ops pros_dml_native_backend_runtime_ops(void)
{
    struct pros_dml_runtime_ops ops = {
        .start = native_start,
        .stop = native_stop,
        .poll = native_poll,
        .suspend = native_suspend,
        .resume = native_resume
    };
    return ops;
}

uint32_t pros_dml_native_backend_active_count(
    const struct pros_dml_native_backend *backend)
{
    uint32_t count = 0u;
    if (!backend_valid(backend))
        return 0u;
    for (uint32_t i = 0u; i < PROS_DML_NATIVE_MAX_PROCESSES; ++i)
        if (backend->slots[i].state == NATIVE_SLOT_ACTIVE)
            ++count;
    return count;
}
