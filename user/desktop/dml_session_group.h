#ifndef PROSENJIT_USER_DML_SESSION_GROUP_H
#define PROSENJIT_USER_DML_SESSION_GROUP_H

#include "dml_runtime.h"

#define PROS_DML_SESSION_GROUP_MAGIC 0x44534732u
#define PROS_DML_MAX_SESSIONS 4u
#define PROS_DML_INVALID_SESSION_HANDLE 0u

enum pros_dml_group_session_state {
    PROS_DML_GROUP_SESSION_STOPPED = 0,
    PROS_DML_GROUP_SESSION_STARTING = 1,
    PROS_DML_GROUP_SESSION_RUNNING = 2,
    PROS_DML_GROUP_SESSION_STOPPING = 3,
    PROS_DML_GROUP_SESSION_FAILED = 4,
    PROS_DML_GROUP_SESSION_SUSPENDING = 5,
    PROS_DML_GROUP_SESSION_SUSPENDED = 6,
    PROS_DML_GROUP_SESSION_RESUMING = 7
};

enum pros_dml_group_power_state {
    PROS_DML_GROUP_POWER_ACTIVE = 0,
    PROS_DML_GROUP_POWER_SUSPENDING = 1,
    PROS_DML_GROUP_POWER_SUSPENDED = 2,
    PROS_DML_GROUP_POWER_RESUMING = 3
};

struct pros_dml_session_group_slot {
    struct pros_dml_manager manager;
    struct pros_dml_runtime runtime;
    uint64_t session_handle;
    uint32_t state;
    uint32_t restart_attempts;
    uint64_t last_failure_tick;
    uint64_t last_restart_tick;
    char desktop_id[PROS_DML_ID_MAX];
};

struct pros_dml_session_group {
    uint32_t magic;
    uint32_t operation_active;
    uint32_t supported_features;
    uint32_t active_count;
    uint32_t power_state;
    uint32_t restart_limit;
    uint32_t clock_sample_valid;
    uint64_t restart_cooldown_ticks;
    uint64_t next_session_handle;
    uint64_t last_observed_ticks;
    struct pros_dml_runtime_ops ops;
    void *context;
    struct pros_dml_session_group_slot slots[PROS_DML_MAX_SESSIONS];
};

struct pros_dml_session_group_restart_result {
    uint64_t previous_session_handle;
    uint64_t current_session_handle;
    int32_t status;
    uint32_t reserved;
};

struct pros_dml_session_group_report {
    uint32_t crashed_count;
    uint32_t restarted_count;
    uint32_t cooldown_pending_count;
    uint32_t restart_budget_exhausted_count;
    uint32_t restart_result_count;
    uint32_t reserved;
    struct pros_dml_session_group_restart_result
        restart_results[PROS_DML_MAX_SESSIONS];
};


/*
 * A session group clones an immutable desktop catalog into one independent
 * manager/runtime per session. Multiple root sessions can therefore be
 * active at once, including the same desktop ID, without sharing mutable
 * session state or process-handle arrays. The native backend may be shared:
 * it assigns a distinct opaque runtime handle to every child process.
 *
 * Operations are serialized by a nonblocking group gate and the existing
 * runtime gate. Active sessions coexist, but start/stop calls are serialized.
 * Session handles are local control-plane identifiers, not kernel
 * capabilities. Process address spaces and handle tables remain the kernel's
 * isolation boundary. Storage must be zero-initialized and initialized once.
 */
int pros_dml_session_group_init(
    struct pros_dml_session_group *group,
    const struct pros_dml_manager *catalog,
    const struct pros_dml_runtime_ops *ops,
    void *context);

int pros_dml_session_group_start(
    struct pros_dml_session_group *group,
    const char *desktop_id,
    uint64_t *session_handle_out);

int pros_dml_session_group_stop(
    struct pros_dml_session_group *group,
    uint64_t session_handle);
/* Stop/reap every live slot; attempts all slots and returns the first error. */
int pros_dml_session_group_stop_all(
    struct pros_dml_session_group *group);

/*
 * All now_ticks inputs to monitor(), supervise(), and restart_failed() must
 * come from the same monotonic source and never decrease during the group
 * lifetime. A regression returns EBACKEND before polling or restarting.
 */
/* Poll active child processes; returns ECHILD_EXITED when one or more crashed. */
int pros_dml_session_group_monitor(
    struct pros_dml_session_group *group,
    uint64_t now_ticks,
    uint32_t *crashed_count_out);

/* Poll every live session and automatically restart eligible crashes. */
int pros_dml_session_group_supervise(
    struct pros_dml_session_group *group,
    uint64_t now_ticks,
    struct pros_dml_session_group_report *report_out);

/* Configure an explicit bounded restart policy while the group is idle. */
int pros_dml_session_group_set_restart_policy(
    struct pros_dml_session_group *group,
    uint32_t max_restarts,
    uint64_t cooldown_ticks);

/* Clean a failed session and restart it after the caller-supplied cooldown. */
int pros_dml_session_group_restart_failed(
    struct pros_dml_session_group *group,
    uint64_t failed_session_handle,
    uint64_t now_ticks,
    uint64_t *new_session_handle_out);

int pros_dml_session_group_get_state(
    struct pros_dml_session_group *group,
    uint64_t session_handle,
    enum pros_dml_group_session_state *state_out);

int pros_dml_session_group_event_next(
    struct pros_dml_session_group *group,
    uint64_t session_handle,
    struct pros_dml_runtime_event *event_out);

/* Stop every active session before platform suspend; any failure vetoes suspend. */
int pros_dml_session_group_prepare_suspend(
    struct pros_dml_session_group *group);

/* Re-open session starts after the platform has resumed; sessions stay stopped. */
int pros_dml_session_group_resume(
    struct pros_dml_session_group *group);

int pros_dml_session_group_active_count(
    struct pros_dml_session_group *group,
    uint32_t *active_count_out);

#endif
