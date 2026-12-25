#include "dml_service.h"
#include "dml_native_abi.h"

#include <stdint.h>

static void service_zero(struct pros_dml_service *service)
{
    uint8_t *bytes = (uint8_t *)service;
    for (uint64_t i = 0u; i < sizeof(*service); ++i)
        bytes[i] = 0u;
}

static int service_output_disjoint(
    const struct pros_dml_service *service,
    const void *output,
    uint64_t output_size)
{
    uintptr_t service_start = (uintptr_t)service;
    uintptr_t output_start = (uintptr_t)output;
    if (!service || !output || output_size == 0u ||
        service_start > UINTPTR_MAX - sizeof(*service) ||
        output_start > UINTPTR_MAX - output_size)
        return 0;
    uintptr_t service_end = service_start + sizeof(*service);
    uintptr_t output_end = output_start + (uintptr_t)output_size;
    return service_end <= output_start || output_end <= service_start;
}

static int service_ranges_disjoint(
    const void *left, uint64_t left_size,
    const void *right, uint64_t right_size)
{
    uintptr_t left_start = (uintptr_t)left;
    uintptr_t right_start = (uintptr_t)right;
    if (!left || !right || left_size == 0u || right_size == 0u ||
        left_start > UINTPTR_MAX - left_size ||
        right_start > UINTPTR_MAX - right_size)
        return 0;
    uintptr_t left_end = left_start + (uintptr_t)left_size;
    uintptr_t right_end = right_start + (uintptr_t)right_size;
    return left_end <= right_start || right_end <= left_start;
}

static int service_enter(struct pros_dml_service *service)
{
    uint32_t expected = 0u;
    return service &&
        service->magic == PROS_DML_SERVICE_MAGIC &&
        __atomic_compare_exchange_n(&service->operation_active, &expected,
            1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void service_leave(struct pros_dml_service *service)
{
    __atomic_store_n(&service->operation_active, 0u, __ATOMIC_RELEASE);
}

static int service_valid_locked(const struct pros_dml_service *service)
{
    return service &&
        service->magic == PROS_DML_SERVICE_MAGIC &&
        service->operation_active == 1u &&
        pros_dml_validate(&service->catalog) == PROS_DML_OK &&
        service->sessions.magic == PROS_DML_SESSION_GROUP_MAGIC;
}

int pros_dml_service_init(
    struct pros_dml_service *service,
    const struct pros_dml_manager *catalog,
    const struct pros_dml_runtime_ops *ops,
    void *context)
{
    if (!service || !catalog || !ops ||
        !service_output_disjoint(service, catalog, sizeof(*catalog)) ||
        !service_output_disjoint(service, ops, sizeof(*ops)) ||
        (context &&
         !service_output_disjoint(service, context, 1u)))
        return PROS_DML_EINVAL;
    /*
     * Callers must zero-initialize service storage. Never overwrite a live
     * service because that would orphan active child processes and handles.
     */
    if (service->magic != 0u || service->operation_active != 0u ||
        service->sessions.magic != 0u)
        return PROS_DML_ESTATE;
    if (pros_dml_validate(catalog) != PROS_DML_OK)
        return PROS_DML_EINVAL;

    service_zero(service);
    service->catalog = *catalog;
    int rc = pros_dml_session_group_init(&service->sessions,
                                         &service->catalog, ops, context);
    if (rc != PROS_DML_OK) {
        service_zero(service);
        return rc;
    }
    service->magic = PROS_DML_SERVICE_MAGIC;
    return PROS_DML_OK;
}

int pros_dml_service_set_restart_policy(
    struct pros_dml_service *service,
    uint32_t max_restarts,
    uint64_t cooldown_ticks)
{
    if (!service_enter(service))
        return PROS_DML_ESTATE;
    if (!service_valid_locked(service)) {
        service_leave(service);
        return PROS_DML_EINVAL;
    }
    int rc = pros_dml_session_group_set_restart_policy(
        &service->sessions, max_restarts, cooldown_ticks);
    service_leave(service);
    return rc;
}

int pros_dml_service_start(
    struct pros_dml_service *service,
    const char *desktop_id,
    uint64_t *session_handle_out)
{
    if (!service || !session_handle_out ||
        !service_output_disjoint(service, session_handle_out,
                                 sizeof(*session_handle_out)))
        return PROS_DML_EINVAL;
    *session_handle_out = 0u;
    if (!service_enter(service))
        return PROS_DML_ESTATE;
    if (!service_valid_locked(service)) {
        service_leave(service);
        return PROS_DML_EINVAL;
    }

    int rc = pros_dml_preflight(&service->catalog, desktop_id);
    if (rc == PROS_DML_OK)
        rc = pros_dml_session_group_start(&service->sessions, desktop_id,
                                          session_handle_out);
    service_leave(service);
    return rc;
}

int pros_dml_service_stop(
    struct pros_dml_service *service,
    uint64_t session_handle)
{
    if (!service || session_handle == PROS_DML_INVALID_SESSION_HANDLE)
        return PROS_DML_EINVAL;
    if (!service_enter(service))
        return PROS_DML_ESTATE;
    if (!service_valid_locked(service)) {
        service_leave(service);
        return PROS_DML_EINVAL;
    }
    int rc = pros_dml_session_group_stop(&service->sessions, session_handle);
    service_leave(service);
    return rc;
}

int pros_dml_service_stop_all(struct pros_dml_service *service)
{
    if (!service)
        return PROS_DML_EINVAL;
    if (!service_enter(service))
        return PROS_DML_ESTATE;
    if (!service_valid_locked(service)) {
        service_leave(service);
        return PROS_DML_EINVAL;
    }
    int rc = pros_dml_session_group_stop_all(&service->sessions);
    service_leave(service);
    return rc;
}

int pros_dml_service_tick(
    struct pros_dml_service *service,
    uint64_t now_ticks,
    struct pros_dml_session_group_report *report_out)
{
    if (!service || !report_out ||
        !service_output_disjoint(service, report_out, sizeof(*report_out)))
        return PROS_DML_EINVAL;
    *report_out = (struct pros_dml_session_group_report){0};
    if (!service_enter(service))
        return PROS_DML_ESTATE;
    if (!service_valid_locked(service)) {
        service_leave(service);
        return PROS_DML_EINVAL;
    }
    int rc = pros_dml_session_group_supervise(&service->sessions, now_ticks,
                                               report_out);
    service_leave(service);
    return rc;
}

int pros_dml_service_pump(
    struct pros_dml_service *service,
    uint64_t now_ticks,
    pros_dml_service_event_callback_fn event_callback,
    void *event_context,
    struct pros_dml_session_group_report *report_out,
    uint32_t *events_delivered_out)
{
    if (!service || !event_callback || !report_out ||
        !events_delivered_out ||
        !service_output_disjoint(service, report_out, sizeof(*report_out)) ||
        !service_output_disjoint(service, events_delivered_out,
                                 sizeof(*events_delivered_out)) ||
        !service_ranges_disjoint(report_out, sizeof(*report_out),
                                 events_delivered_out,
                                 sizeof(*events_delivered_out)))
        return PROS_DML_EINVAL;

    *report_out = (struct pros_dml_session_group_report){0};
    *events_delivered_out = 0u;

    struct pros_dml_runtime_event pending[
        PROS_DML_SERVICE_MAX_EVENTS_PER_PUMP] = {{0}};
    uint32_t pending_count = 0u;

    if (!service_enter(service))
        return PROS_DML_ESTATE;
    if (!service_valid_locked(service)) {
        service_leave(service);
        return PROS_DML_EINVAL;
    }

    /*
     * Keep supervision and event extraction under the same service gate so a
     * concurrent stop/restart cannot replace a slot between handle snapshot
     * and event retrieval. Group operations use their own shorter gate.
     */
    int rc = pros_dml_session_group_supervise(
        &service->sessions, now_ticks, report_out);

    for (uint32_t i = 0u;
         i < PROS_DML_SERVICE_MAX_EVENTS_PER_PUMP; ++i) {
        uint64_t session_handle = service->sessions.slots[i].session_handle;
        if (session_handle == PROS_DML_INVALID_SESSION_HANDLE)
            continue;

        struct pros_dml_runtime_event event = {0};
        int event_rc = pros_dml_session_group_event_next(
            &service->sessions, session_handle, &event);
        if (event_rc == PROS_DML_OK) {
            pending[pending_count++] = event;
        } else if (event_rc != PROS_DML_ENOENT && rc == PROS_DML_OK) {
            rc = event_rc;
        }
    }

    /*
     * Do not invoke user callbacks while the service gate is held. A callback
     * is allowed to query or change the service; keeping it outside this
     * critical section avoids callback re-entry deadlocks and keeps the pump
     * bounded even when a consumer performs additional work.
     */
    service_leave(service);
    *events_delivered_out = pending_count;
    for (uint32_t i = 0u; i < pending_count; ++i)
        event_callback(&pending[i], event_context);
    return rc;
}

int pros_dml_service_event_next(
    struct pros_dml_service *service,
    uint64_t session_handle,
    struct pros_dml_runtime_event *event_out)
{
    if (!service || !event_out ||
        !service_output_disjoint(service, event_out, sizeof(*event_out)))
        return PROS_DML_EINVAL;
    *event_out = (struct pros_dml_runtime_event){0};
    if (!service_enter(service))
        return PROS_DML_ESTATE;
    if (!service_valid_locked(service)) {
        service_leave(service);
        return PROS_DML_EINVAL;
    }
    int rc = pros_dml_session_group_event_next(
        &service->sessions, session_handle, event_out);
    service_leave(service);
    return rc;
}

int pros_dml_service_suspend(struct pros_dml_service *service)
{
    if (!service_enter(service))
        return PROS_DML_ESTATE;
    if (!service_valid_locked(service)) {
        service_leave(service);
        return PROS_DML_EINVAL;
    }
    int rc = pros_dml_session_group_prepare_suspend(&service->sessions);
    service_leave(service);
    return rc;
}

int pros_dml_service_resume(struct pros_dml_service *service)
{
    if (!service_enter(service))
        return PROS_DML_ESTATE;
    if (!service_valid_locked(service)) {
        service_leave(service);
        return PROS_DML_EINVAL;
    }
    int rc = pros_dml_session_group_resume(&service->sessions);
    service_leave(service);
    return rc;
}

int pros_dml_service_active_count(
    struct pros_dml_service *service,
    uint32_t *active_count_out)
{
    if (!service || !active_count_out ||
        !service_output_disjoint(service, active_count_out,
                                 sizeof(*active_count_out)))
        return PROS_DML_EINVAL;
    *active_count_out = 0u;
    if (!service_enter(service))
        return PROS_DML_ESTATE;
    if (!service_valid_locked(service)) {
        service_leave(service);
        return PROS_DML_EINVAL;
    }
    int rc = pros_dml_session_group_active_count(&service->sessions,
                                                  active_count_out);
    service_leave(service);
    return rc;
}

static int service_native_clock_read(
    void *context, uint64_t *ticks_out, uint32_t *frequency_hz_out)
{
    register uint64_t rax __asm__("rax") = PROS_DML_SYS_CLOCK_MONOTONIC;
    register uint64_t rdx __asm__("rdx") = 0u;
    (void)context;
    if (!ticks_out || !frequency_hz_out)
        return PROS_DML_EINVAL;
    *ticks_out = 0u;
    *frequency_hz_out = 0u;
    __asm__ volatile ("int $0x80"
        : "+a"(rax), "+d"(rdx)
        :
        : "r8", "r9", "r10", "r11", "memory", "cc");
    if (rdx == 0u || rdx > UINT32_MAX)
        return PROS_DML_EBACKEND;
    *ticks_out = rax;
    *frequency_hz_out = (uint32_t)rdx;
    return PROS_DML_OK;
}

static int service_native_yield(void *context)
{
    register uint64_t rax __asm__("rax") = PROS_DML_SYS_SCHED_YIELD;
    (void)context;
    __asm__ volatile ("int $0x80"
        : "+a"(rax)
        :
        : "rdx", "r8", "r9", "r10", "r11", "memory", "cc");
    return (rax == PROSENJIT_SYSCALL_OK ||
            rax == PROS_DML_SYSCALL_INTERNAL_BLOCK)
        ? PROS_DML_OK : PROS_DML_EBACKEND;
}

int pros_dml_service_native_loop_ops(
    struct pros_dml_service_loop_ops *loop_ops,
    pros_dml_service_continue_fn should_continue)
{
    if (!loop_ops || !should_continue)
        return PROS_DML_EINVAL;
    *loop_ops = (struct pros_dml_service_loop_ops){
        .read_clock = service_native_clock_read,
        .yield = service_native_yield,
        .should_continue = should_continue
    };
    return PROS_DML_OK;
}

static int service_run_quiesce(
    struct pros_dml_service *service, int original_status)
{
    /*
     * Event-loop termination is a shutdown, not a power-management request.
     * Stop/reap every child and close its control endpoints. Explicit
     * pros_dml_service_suspend() remains available to callers that intend to
     * keep children alive for a later resume.
     */
    int stop_rc = pros_dml_service_stop_all(service);
    return stop_rc == PROS_DML_OK ? original_status : stop_rc;
}

int pros_dml_service_run(
    struct pros_dml_service *service,
    const struct pros_dml_service_loop_ops *loop_ops,
    void *loop_context,
    pros_dml_service_event_callback_fn event_callback,
    void *event_context)
{
    uint32_t clock_frequency_hz = 0u;
    uint64_t previous_ticks = 0u;
    uint8_t have_previous_ticks = 0u;
    if (!service || !loop_ops || !loop_ops->read_clock ||
        !loop_ops->yield || !loop_ops->should_continue || !event_callback)
        return PROS_DML_EINVAL;

    for (;;) {
        int keep_running = loop_ops->should_continue(loop_context);
        if (keep_running == 0)
            return service_run_quiesce(service, PROS_DML_OK);
        if (keep_running < 0)
            return service_run_quiesce(service, PROS_DML_EBACKEND);

        uint64_t now_ticks = 0u;
        uint32_t observed_frequency_hz = 0u;
        if (loop_ops->read_clock(loop_context, &now_ticks,
                                 &observed_frequency_hz) != PROS_DML_OK ||
            observed_frequency_hz == 0u ||
            (clock_frequency_hz != 0u &&
             observed_frequency_hz != clock_frequency_hz) ||
            (have_previous_ticks && now_ticks < previous_ticks))
            return service_run_quiesce(service, PROS_DML_EBACKEND);
        clock_frequency_hz = observed_frequency_hz;
        previous_ticks = now_ticks;
        have_previous_ticks = 1u;

        struct pros_dml_session_group_report report = {0};
        uint32_t events_delivered = 0u;
        int rc = pros_dml_service_pump(
            service, now_ticks, event_callback, event_context,
            &report, &events_delivered);
        if (rc != PROS_DML_OK)
            return service_run_quiesce(service, rc);

        rc = loop_ops->yield(loop_context);
        if (rc != PROS_DML_OK)
            return service_run_quiesce(service, rc);
    }
}
