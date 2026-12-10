#ifndef PROSENJIT_USER_DML_RUNTIME_H
#define PROSENJIT_USER_DML_RUNTIME_H

#include "desktop_manager.h"

#define PROS_DML_RUNTIME_MAGIC 0x44524D31u
#define PROS_DML_INVALID_PROCESS_HANDLE 0u
#define PROS_DML_RUNTIME_EVENT_CAPACITY 16u

enum pros_dml_runtime_event_type {
    PROS_DML_EVENT_SESSION_STARTING = 1,
    PROS_DML_EVENT_SESSION_STARTED = 2,
    PROS_DML_EVENT_SESSION_START_FAILED = 3,
    PROS_DML_EVENT_SESSION_STOPPING = 4,
    PROS_DML_EVENT_SESSION_STOPPED = 5,
    PROS_DML_EVENT_SESSION_STOP_FAILED = 6
};

struct pros_dml_runtime_event {
    uint64_t runtime_cookie;
    uint64_t sequence;
    uint64_t session_generation;
    uint32_t type;
    int32_t status;
    char desktop_id[PROS_DML_ID_MAX];
};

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
 * Single-owner session orchestrator. One root desktop session may be active
 * at a time. Dependencies are started in dependency-first order and stopped
 * in reverse order. This module does not itself implement process creation;
 * the adapter must use a real, permission-checked OS process API.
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
    uint64_t instance_cookie;
    uint64_t session_generation;
    char session_desktop_id[PROS_DML_ID_MAX];
    uint64_t next_event_sequence;
    uint32_t event_head;
    uint32_t event_tail;
    uint32_t event_count;
    struct pros_dml_runtime_event events[PROS_DML_RUNTIME_EVENT_CAPACITY];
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
int pros_dml_runtime_event_next(
    struct pros_dml_runtime *runtime,
    struct pros_dml_runtime_event *event_out);

#endif
