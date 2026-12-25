#ifndef PROSENJIT_USER_DML_SERVICE_H
#define PROSENJIT_USER_DML_SERVICE_H

#include "desktop_manager.h"
#include "dml_session_group.h"

#define PROS_DML_SERVICE_MAGIC 0x44534D31u
#define PROS_DML_SERVICE_MAX_EVENTS_PER_PUMP PROS_DML_MAX_SESSIONS

typedef void (*pros_dml_service_event_callback_fn)(
    const struct pros_dml_runtime_event *event, void *context);

/*
 * Long-lived user-space DML control-plane service. The catalog is copied at
 * initialization so package registration cannot mutate the active service.
 * The owning desktop event loop should call pump() periodically to supervise
 * sessions and dispatch bounded events. Platform power management must route
 * suspend()/resume() here. The backend context must remain alive until the
 * service has no active sessions. This module is not itself an OS daemon.
 */
struct pros_dml_service {
    uint32_t magic;
    uint32_t operation_active;
    struct pros_dml_manager catalog;
    struct pros_dml_session_group sessions;
};

int pros_dml_service_init(
    struct pros_dml_service *service,
    const struct pros_dml_manager *catalog,
    const struct pros_dml_runtime_ops *ops,
    void *context);
int pros_dml_service_set_restart_policy(
    struct pros_dml_service *service,
    uint32_t max_restarts,
    uint64_t cooldown_ticks);
int pros_dml_service_start(
    struct pros_dml_service *service,
    const char *desktop_id,
    uint64_t *session_handle_out);
int pros_dml_service_stop(
    struct pros_dml_service *service,
    uint64_t session_handle);
int pros_dml_service_tick(
    struct pros_dml_service *service,
    uint64_t now_ticks,
    struct pros_dml_session_group_report *report_out);
/*
 * One bounded event-loop step: supervise once and dispatch at most one queued
 * event per session. Callbacks run after the service gate is released, so
 * they may safely re-enter the service. Event pointers are valid only for the
 * duration of the callback; copy any event that must be retained.
 */
int pros_dml_service_pump(
    struct pros_dml_service *service,
    uint64_t now_ticks,
    pros_dml_service_event_callback_fn event_callback,
    void *event_context,
    struct pros_dml_session_group_report *report_out,
    uint32_t *events_delivered_out);
int pros_dml_service_event_next(
    struct pros_dml_service *service,
    uint64_t session_handle,
    struct pros_dml_runtime_event *event_out);
int pros_dml_service_suspend(struct pros_dml_service *service);
int pros_dml_service_resume(struct pros_dml_service *service);
int pros_dml_service_active_count(
    struct pros_dml_service *service,
    uint32_t *active_count_out);

#endif
