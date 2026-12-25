#ifndef PROSENJIT_USER_DML_NATIVE_BACKEND_H
#define PROSENJIT_USER_DML_NATIVE_BACKEND_H

#include "dml_runtime.h"
#include "dml_native_abi.h"

#define PROS_DML_NATIVE_BACKEND_MAGIC 0x444E4231u
#define PROS_DML_NATIVE_MAX_PROCESSES PROS_DML_MAX_DESKTOPS
#define PROS_DML_NATIVE_ROOT_MAX 96u
#define PROS_DML_NATIVE_PATH_MAX 256u
#define PROS_DML_NATIVE_EXIT_FORCED 0x444D4C01

typedef int (*pros_dml_native_verify_executable_fn)(
    const char *absolute_path, const struct pros_dml_manifest *manifest,
    void *context);

typedef uint64_t (*pros_dml_native_syscall_fn)(
    uint64_t number, uint64_t arg1, uint64_t arg2,
    uint64_t arg3, uint64_t arg4,
    uint64_t *rdx_out, void *context);

struct pros_dml_native_process_slot {
    uint64_t runtime_handle;
    uint64_t pid;
    uint64_t cleanup_token;
    uint64_t control_send_handle;
    uint64_t control_receive_handle;
    /* Per-child monotonically increasing control nonce sequence. */
    uint64_t last_control_nonce;
    uint64_t pending_control_nonce;
    uint64_t stop_nonce;
    uint16_t pending_control_command;
    uint8_t pending_control_sent;
    uint8_t cooperatively_suspended;
    uint8_t state;
    uint8_t stop_sent;
    uint8_t stop_acknowledged;
    uint8_t child_exit_pending;
    char desktop_id[PROS_DML_ID_MAX];
};

/*
 * Single-owner CPL3 adapter for the current native process ABI.
 *
 * Stop uses a per-process IPC control capability for STOP/ACK and then waits
 * for process exit. Force termination is a separately opted-in fallback only.
 * The child receives the parent->child receive endpoint in RDI and the
 * child->parent send endpoint in RSI. It must acknowledge STOP before exit.
 * A timeout retains the owner slot for retry. The backend object must be
 * zero-initialized before first initialization; reinitialization is rejected
 * while any child, cleanup token, control capability, or retryable child-exit record remains owned.
 *
 * package_root is a path-construction root, not a trust anchor; each manifest
 * resolves to package_root/<manifest-id>/<entry_point>. The mandatory verifier
 * is a userspace package-manager preflight that can reject a path/manifest
 * before IPC or process creation, but it cannot bind its decision to the exact
 * VFS object or bytes later opened by the kernel. A missing or rejecting
 * verifier fails closed. Kernel PROCESS_SPAWN remains the sole authoritative
 * executable-admission boundary and must admit its exact stable file snapshot.
 * This adapter does not implement cryptographic signatures or grant kernel
 * executable trust.
 */
struct pros_dml_native_backend {
    uint32_t magic;
    uint8_t force_stop_enabled;
    uint8_t reserved[3];
    char package_root[PROS_DML_NATIVE_ROOT_MAX];
    uint64_t next_runtime_handle;
    int64_t last_syscall_error;
    pros_dml_native_verify_executable_fn verify_executable;
    void *verify_context;
    pros_dml_native_syscall_fn invoke;
    void *invoke_context;
    struct pros_dml_native_process_slot slots[PROS_DML_NATIVE_MAX_PROCESSES];
};

int pros_dml_native_backend_init(
    struct pros_dml_native_backend *backend,
    const char *package_root,
    uint32_t force_stop_enabled,
    pros_dml_native_verify_executable_fn verify_executable,
    void *verify_context,
    pros_dml_native_syscall_fn invoke,
    void *invoke_context);

struct pros_dml_runtime_ops pros_dml_native_backend_runtime_ops(void);
uint32_t pros_dml_native_backend_active_count(
    const struct pros_dml_native_backend *backend);

#endif
