#ifndef PROSENJIT_USER_DML_NATIVE_BACKEND_H
#define PROSENJIT_USER_DML_NATIVE_BACKEND_H

#include "dml_runtime.h"
#include "../../include/abi/process.h"
#include "../../include/abi/syscall.h"

#define PROS_DML_NATIVE_BACKEND_MAGIC 0x444E4231u
#define PROS_DML_NATIVE_MAX_PROCESSES PROS_DML_MAX_DESKTOPS
#define PROS_DML_NATIVE_ROOT_MAX 96u
#define PROS_DML_NATIVE_PATH_MAX 256u
#define PROS_DML_NATIVE_EXIT_FORCED 0x444D4C01

typedef uint64_t (*pros_dml_native_syscall_fn)(
    uint64_t number, uint64_t arg1, uint64_t arg2,
    uint64_t *rdx_out, void *context);

struct pros_dml_native_process_slot {
    uint64_t runtime_handle;
    uint64_t pid;
    uint64_t cleanup_token;
    uint8_t state;
    uint8_t state;
    char desktop_id[PROS_DML_ID_MAX];
};

/*
 * Single-owner CPL3 adapter for the current native process ABI.
 *
 * Stop is deliberately forceful: ID 12 terminates a direct child and ID 9
 * reaps it. Initialization therefore requires explicit force_stop_enabled=1.
 * This is suitable for controlled rollback/testing, not graceful desktop
 * logout. A graceful IPC/service-stop protocol must replace it before a
 * user-facing desktop session manager enables this backend.
 *
 * package_root is a trusted absolute directory; each manifest resolves to
 * package_root/<manifest-id>/<entry_point>. The caller remains responsible
 * for package installation, signature verification and root selection.
 */
struct pros_dml_native_backend {
    uint32_t magic;
    uint8_t force_stop_enabled;
    uint8_t reserved[3];
    char package_root[PROS_DML_NATIVE_ROOT_MAX];
    uint64_t next_runtime_handle;
    int64_t last_syscall_error;
    pros_dml_native_syscall_fn invoke;
    void *invoke_context;
    struct pros_dml_native_process_slot slots[PROS_DML_NATIVE_MAX_PROCESSES];
};

int pros_dml_native_backend_init(
    struct pros_dml_native_backend *backend,
    const char *package_root,
    uint32_t force_stop_enabled,
    pros_dml_native_syscall_fn invoke,
    void *invoke_context);

struct pros_dml_runtime_ops pros_dml_native_backend_runtime_ops(void);
uint32_t pros_dml_native_backend_active_count(
    const struct pros_dml_native_backend *backend);

#endif
