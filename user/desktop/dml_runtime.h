#ifndef PROSENJIT_USER_DML_RUNTIME_H
#define PROSENJIT_USER_DML_RUNTIME_H

#include "desktop_manager.h"

#define PROS_DML_RUNTIME_MAGIC 0x44524D31u
#define PROS_DML_INVALID_PROCESS_HANDLE 0u

/*
 * Platform adapter for real process operations. start() must return zero only
 * after a process was created and a usable opaque handle was written. On
 * failure it must not leave a live process behind. stop() returns zero only
 * after the process is no longer running. Callbacks execute synchronously.
 */
struct pros_dml_runtime_ops {
    int (*start)(const struct pros_dml_manifest *manifest,
                 uint64_t *process_handle, void *context);
    int (*stop)(const struct pros_dml_manifest *manifest,
                uint64_t process_handle, void *context);
};

/*
 * Runtime-local identity for one started desktop session. session_id is the
 * one-based root catalog slot; generation distinguishes successive runs of
 * that root within this runtime instance, and runtime_cookie binds it to the
 * originating runtime object. This token is not an authorization capability
 * or a cross-process/global identifier.
 */
struct pros_dml_session_ref {
    uint32_t session_id;
    uint32_t reserved;
    uint64_t generation;
    uint64_t runtime_cookie;
    uintptr_t runtime_address;
};

/*
 * Single-owner session orchestrator. One root desktop session may be active
 * at a time. Dependencies are started in dependency-first order and stopped
 * in reverse order. Runtime storage must be zero-initialized and initialized
 * exactly once; this preserves the monotonic session-generation sequence.
 * This module does not itself implement process creation; the adapter must
 * use a real, permission-checked OS process API.
 */
struct pros_dml_runtime {
    uint32_t magic;
    struct pros_dml_manager *manager;
    struct pros_dml_runtime_ops ops;
    void *context;
    uint64_t process_handles[PROS_DML_MAX_DESKTOPS];
    uint32_t active_order[PROS_DML_MAX_DESKTOPS];
    uint32_t active_count;
    uint32_t active_root;
    uint64_t next_session_generation;
    uint64_t active_session_generation;
    uint64_t instance_cookie;
};

int pros_dml_runtime_init(struct pros_dml_runtime *runtime,
                          struct pros_dml_manager *manager,
                          const struct pros_dml_runtime_ops *ops,
                          void *context);
int pros_dml_runtime_start(struct pros_dml_runtime *runtime,
                           const char *desktop_id);
int pros_dml_runtime_stop(struct pros_dml_runtime *runtime);
int pros_dml_runtime_active(const struct pros_dml_runtime *runtime,
                            const char **desktop_id);
int pros_dml_runtime_get_session_ref(
    const struct pros_dml_runtime *runtime,
    struct pros_dml_session_ref *out_ref);
int pros_dml_runtime_validate_session_ref(
    const struct pros_dml_runtime *runtime,
    const struct pros_dml_session_ref *session_ref);

#endif
