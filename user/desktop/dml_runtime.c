#include "dml_runtime.h"

/*
 * One nonblocking gate serializes every public DML runtime operation. It is
 * global because runtime storage is caller-owned and may be shared; atomic
 * try-enter avoids data races and rejects callback re-entry without spinning
 * while a synchronous backend callback is active. This is not multi-session
 * support or proof of kernel/process/IPC SMP safety.
 */
static uint32_t runtime_operation_active;
static uint64_t runtime_instance_sequence;

static int runtime_enter(void)
{
    uint32_t expected = 0u;
    return __atomic_compare_exchange_n(&runtime_operation_active, &expected,
        1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void runtime_leave(void)
{
    __atomic_store_n(&runtime_operation_active, 0u, __ATOMIC_RELEASE);
}

/*
 * Validate a caller-provided NUL-terminated ID without reading beyond its
 * terminator. This accepts both string literals and fixed-size catalog IDs.
 */
static int runtime_event_id_valid(const char *id)
{
    if (!id || id[0] == '\0')
        return 0;
    for (uint32_t i = 0u; i < PROS_DML_ID_MAX; ++i)
        if (id[i] == '\0')
            return 1;
    return 0;
}

/* Runtime/event storage is a fixed-size array; require zero-filled padding. */
static int runtime_event_id_storage_valid(const char *id)
{
    if (!runtime_event_id_valid(id))
        return 0;
    uint32_t end = 0u;
    while (end < PROS_DML_ID_MAX && id[end] != '\0')
        ++end;
    for (uint32_t i = end + 1u; i < PROS_DML_ID_MAX; ++i)
        if (id[i] != '\0')
            return 0;
    return 1;
}

static int runtime_event_status_valid(uint32_t type, int32_t status)
{
    if (type == PROS_DML_EVENT_SESSION_START_FAILED ||
        type == PROS_DML_EVENT_SESSION_STOP_FAILED ||
        type == PROS_DML_EVENT_SESSION_CRASHED)
        return status < 0;
    return status == PROS_DML_OK;
}

static int runtime_event_reserve(const struct pros_dml_runtime *runtime,
                                 uint32_t needed)
{
    return runtime && needed <= PROS_DML_RUNTIME_EVENT_CAPACITY &&
        runtime->event_count <= PROS_DML_RUNTIME_EVENT_CAPACITY - needed &&
        runtime->next_event_sequence != 0u &&
        runtime->next_event_sequence <= UINT64_MAX - needed;
}

static int runtime_event_push(struct pros_dml_runtime *runtime,
                              uint32_t type, int status,
                              const char *desktop_id)
{
    struct pros_dml_runtime_event *event;
    if (!runtime_event_reserve(runtime, 1u) ||
        type < PROS_DML_EVENT_SESSION_STARTING ||
        type > PROS_DML_EVENT_SESSION_CRASHED ||
        !runtime_event_id_valid(desktop_id) ||
        runtime->instance_cookie == 0u ||
        runtime->session_generation == 0u)
        return PROS_DML_ENOSPC;

    event = &runtime->events[runtime->event_tail];
    *event = (struct pros_dml_runtime_event){0};
    event->runtime_cookie = runtime->instance_cookie;
    event->sequence = runtime->next_event_sequence++;
    event->session_generation = runtime->session_generation;
    event->type = type;
    event->status = status;
    for (uint32_t i = 0u; i < PROS_DML_ID_MAX; ++i) {
        event->desktop_id[i] = desktop_id[i];
        if (desktop_id[i] == '\0')
            break;
    }
    runtime->event_tail =
        (runtime->event_tail + 1u) % PROS_DML_RUNTIME_EVENT_CAPACITY;
    ++runtime->event_count;
    return PROS_DML_OK;
}

/*
 * The manager is public storage. Validate the registry's contiguous-prefix
 * invariant here too: runtime init/stop must not accept a manager with holes
 * or hidden registrations merely because no manifest lookup is needed yet.
 */
static int runtime_manager_valid(const struct pros_dml_manager *manager)
{
    if (!manager || manager->magic != PROS_DML_MANAGER_MAGIC ||
        manager->count > PROS_DML_MAX_DESKTOPS ||
        (manager->selected_index != PROS_DML_NO_SELECTION &&
         manager->selected_index >= manager->count) ||
        (manager->count != 0u &&
         pros_dml_count(manager) != manager->count))
        return 0;

    for (uint32_t i = 0; i < PROS_DML_MAX_DESKTOPS; ++i) {
        const struct pros_dml_entry *entry = &manager->entries[i];
        if (i < manager->count) {
            if (entry->registered != 1u)
                return 0;
        } else {
            if (entry->registered != 0u ||
                entry->reserved[0] != 0u ||
                entry->reserved[1] != 0u ||
                entry->reserved[2] != 0u ||
                entry->session_state !=
                    (uint32_t)PROS_DML_SESSION_STOPPED)
                return 0;
            const uint8_t *manifest_bytes =
                (const uint8_t *)&entry->manifest;
            for (uint32_t j = 0u; j < sizeof(entry->manifest); ++j)
                if (manifest_bytes[j] != 0u)
                    return 0;
        }
    }
    return 1;
}

static int runtime_valid(const struct pros_dml_runtime *runtime)
{
    uint8_t active[PROS_DML_MAX_DESKTOPS] = {0};

    if (!runtime || runtime->magic != PROS_DML_RUNTIME_MAGIC ||
        !runtime_manager_valid(runtime->manager) ||
        !runtime->ops.start || !runtime->ops.stop ||
        runtime->active_count > PROS_DML_MAX_DESKTOPS ||
        runtime->instance_cookie == 0u ||
        runtime->next_event_sequence == 0u ||
        runtime->event_head >= PROS_DML_RUNTIME_EVENT_CAPACITY ||
        runtime->event_tail >= PROS_DML_RUNTIME_EVENT_CAPACITY ||
        runtime->event_count > PROS_DML_RUNTIME_EVENT_CAPACITY ||
        ((runtime->event_head + runtime->event_count) %
            PROS_DML_RUNTIME_EVENT_CAPACITY) != runtime->event_tail)
        return 0;

    {
        uint64_t previous_sequence = 0u;
        for (uint32_t i = 0u; i < runtime->event_count; ++i) {
            uint32_t slot = (runtime->event_head + i) %
                            PROS_DML_RUNTIME_EVENT_CAPACITY;
            const struct pros_dml_runtime_event *event = &runtime->events[slot];
            if (event->runtime_cookie != runtime->instance_cookie ||
                event->sequence == 0u ||
                event->sequence >= runtime->next_event_sequence ||
                event->sequence <= previous_sequence ||
                event->session_generation == 0u ||
                event->session_generation > runtime->session_generation ||
                event->type < PROS_DML_EVENT_SESSION_STARTING ||
                event->type > PROS_DML_EVENT_SESSION_CRASHED ||
                !runtime_event_status_valid(event->type, event->status) ||
                !runtime_event_id_storage_valid(event->desktop_id))
                return 0;
            previous_sequence = event->sequence;
        }
    }

    /*
     * Public runtime storage is mutable. Validate both directions of the
     * handle/order relationship so an untracked live handle cannot be silently
     * forgotten, and stale order entries cannot be mistaken for active tasks.
     */
    for (uint32_t i = 0; i < runtime->active_count; ++i) {
        uint32_t index = runtime->active_order[i];

        if (index >= runtime->manager->count ||
            !runtime->manager->entries[index].registered ||
            runtime->process_handles[index] == PROS_DML_INVALID_PROCESS_HANDLE ||
            active[index])
            return 0;
        active[index] = 1u;
    }
    for (uint32_t i = runtime->active_count; i < PROS_DML_MAX_DESKTOPS; ++i) {
        if (runtime->active_order[i] != 0u)
            return 0;
    }
    for (uint32_t i = 0; i < PROS_DML_MAX_DESKTOPS; ++i) {
        if (active[i]) {
            if (runtime->process_handles[i] == PROS_DML_INVALID_PROCESS_HANDLE)
                return 0;
        } else if (runtime->process_handles[i] != PROS_DML_INVALID_PROCESS_HANDLE) {
            return 0;
        }
    }

    if (runtime->active_count == 0u) {
        if (runtime->active_root != PROS_DML_NO_SELECTION ||
            runtime->session_desktop_id[0] != '\0')
            return 0;
    } else if (!runtime_event_id_storage_valid(runtime->session_desktop_id)) {
        return 0;
    } else if (runtime->active_root != PROS_DML_NO_SELECTION &&
               (runtime->active_root >= runtime->manager->count ||
                !active[runtime->active_root] ||
                runtime->active_order[runtime->active_count - 1u] !=
                    runtime->active_root)) {
        /*
         * The root is appended after every dependency. If it is still tracked,
         * it must remain the final active item; otherwise the public runtime
         * storage could misidentify a dependency as the desktop session.
         */
        return 0;
    }
    return 1;
}

static int backend_status(int status)
{
    if (status == 0)
        return PROS_DML_OK;
    return status < 0 ? status : PROS_DML_EBACKEND;
}

static int order_contains(const struct pros_dml_runtime *runtime,
                          uint32_t index)
{
    for (uint32_t i = 0; i < runtime->active_count; ++i) {
        if (runtime->active_order[i] == index)
            return 1;
    }
    return 0;
}

static int order_remove(struct pros_dml_runtime *runtime, uint32_t index)
{
    for (uint32_t i = 0; i < runtime->active_count; ++i) {
        if (runtime->active_order[i] == index) {
            for (uint32_t j = i + 1u; j < runtime->active_count; ++j)
                runtime->active_order[j - 1u] = runtime->active_order[j];
            --runtime->active_count;
            runtime->active_order[runtime->active_count] = 0u;
            if (runtime->active_root == index)
                runtime->active_root = PROS_DML_NO_SELECTION;
            return 1;
        }
    }
    return 0;
}

static int runtime_stop_index(struct pros_dml_runtime *runtime,
                              uint32_t index)
{
    struct pros_dml_entry *entry;
    enum pros_dml_session_state state;
    int rc;

    if (!runtime_valid(runtime) || index >= runtime->manager->count ||
        !runtime->manager->entries[index].registered ||
        !order_contains(runtime, index))
        return PROS_DML_EINVAL;

    entry = &runtime->manager->entries[index];
    rc = pros_dml_get_state(runtime->manager, entry->manifest.id, &state);
    if (rc != PROS_DML_OK)
        return rc;
    if (state != PROS_DML_SESSION_RUNNING &&
        state != PROS_DML_SESSION_SUSPENDING &&
        state != PROS_DML_SESSION_SUSPENDED &&
        state != PROS_DML_SESSION_RESUMING &&
        state != PROS_DML_SESSION_FAILED)
        return PROS_DML_ESTATE;

    rc = pros_dml_transition(runtime->manager, entry->manifest.id,
                             PROS_DML_SESSION_STOPPING);
    if (rc != PROS_DML_OK)
        return rc;

    rc = backend_status(runtime->ops.stop(&entry->manifest,
                            runtime->process_handles[index],
                            runtime->context));
    if (rc != PROS_DML_OK) {
        (void)pros_dml_transition(runtime->manager, entry->manifest.id,
                                  PROS_DML_SESSION_FAILED);
        return rc;
    }

    rc = pros_dml_transition(runtime->manager, entry->manifest.id,
                             PROS_DML_SESSION_STOPPED);
    if (rc != PROS_DML_OK) {
        /* The process is stopped, but state storage is inconsistent. */
        runtime->process_handles[index] = 0u;
        (void)order_remove(runtime, index);
        return rc;
    }

    runtime->process_handles[index] = 0u;
    (void)order_remove(runtime, index);
    return PROS_DML_OK;
}

static int runtime_init_locked(struct pros_dml_runtime *runtime,
                          struct pros_dml_manager *manager,
                          const struct pros_dml_runtime_ops *ops,
                          void *context)
{
    if (!runtime || !runtime_manager_valid(manager) ||
        !ops || !ops->start || !ops->stop ||
        ((ops->suspend == 0) != (ops->resume == 0)))
        return PROS_DML_EINVAL;
    /*
     * Runtime storage is required to be zero-initialized. Reject reinitializing
     * a live runtime object in place: doing so would discard generation and
     * process-handle ownership even if the manager currently reports STOPPED.
     * A deliberately reset, zeroed storage instance receives a new cookie.
     */
    if (runtime->magic == PROS_DML_RUNTIME_MAGIC)
        return PROS_DML_ESTATE;
    if (runtime->magic != 0u)
        return PROS_DML_EINVAL;

    /*
     * A fresh runtime has no trustworthy process handles. Refuse to attach to
     * a manager with live or failed sessions rather than orphaning processes
     * or incorrectly resetting lifecycle state.
     */
    for (uint32_t i = 0; i < manager->count; ++i) {
        enum pros_dml_session_state state;

        if (!manager->entries[i].registered)
            continue;
        if (pros_dml_get_state(manager, manager->entries[i].manifest.id,
                               &state) != PROS_DML_OK)
            return PROS_DML_ESTATE;
        if (state != PROS_DML_SESSION_STOPPED)
            return PROS_DML_ESTATE;
    }

    if (runtime_instance_sequence == UINT64_MAX)
        return PROS_DML_ENOSPC;
    runtime->magic = 0u;
    runtime->manager = manager;
    runtime->ops = *ops;
    runtime->context = context;
    runtime->active_count = 0u;
    runtime->active_root = PROS_DML_NO_SELECTION;
    runtime->instance_cookie = ++runtime_instance_sequence;
    runtime->session_generation = 0u;
    for (uint32_t i = 0u; i < PROS_DML_ID_MAX; ++i)
        runtime->session_desktop_id[i] = '\0';
    runtime->next_event_sequence = 1u;
    runtime->event_head = 0u;
    runtime->event_tail = 0u;
    runtime->event_count = 0u;
    for (uint32_t i = 0; i < PROS_DML_MAX_DESKTOPS; ++i) {
        runtime->process_handles[i] = 0u;
        runtime->active_order[i] = 0u;
    }
    for (uint32_t i = 0; i < PROS_DML_RUNTIME_EVENT_CAPACITY; ++i)
        runtime->events[i] = (struct pros_dml_runtime_event){0};
    runtime->magic = PROS_DML_RUNTIME_MAGIC;
    return PROS_DML_OK;
}

static int runtime_start_locked(struct pros_dml_runtime *runtime,
                           const char *desktop_id)
{
    uint32_t order[PROS_DML_MAX_DESKTOPS];
    uint32_t order_count = 0u;
    uint32_t root_index = PROS_DML_NO_SELECTION;
    uint32_t started_this_call[PROS_DML_MAX_DESKTOPS];
    uint32_t started_count = 0u;
    char requested_id[PROS_DML_ID_MAX] = {0};
    int rc;

    if (!runtime_valid(runtime) || !runtime_event_id_valid(desktop_id))
        return PROS_DML_EINVAL;
    for (uint32_t i = 0u; i < PROS_DML_ID_MAX; ++i) {
        requested_id[i] = desktop_id[i];
        if (requested_id[i] == '\0')
            break;
    }
    if (runtime->active_count != 0u)
        return PROS_DML_ESTATE;

    rc = pros_dml_resolve_order(runtime->manager, requested_id, order,
                                PROS_DML_MAX_DESKTOPS, &order_count);
    if (rc != PROS_DML_OK)
        return rc;
    if (order_count == 0u)
        return PROS_DML_EINVAL;
    root_index = order[order_count - 1u];
    if (!runtime_event_reserve(runtime, 2u) ||
        runtime->session_generation == UINT64_MAX)
        return PROS_DML_ENOSPC;
    ++runtime->session_generation;
    for (uint32_t i = 0u; i < PROS_DML_ID_MAX; ++i) {
        runtime->session_desktop_id[i] = requested_id[i];
        if (requested_id[i] == '\0')
            break;
    }
    rc = runtime_event_push(runtime, PROS_DML_EVENT_SESSION_STARTING,
                            PROS_DML_OK, requested_id);
    if (rc != PROS_DML_OK)
        return rc;

    for (uint32_t i = 0; i < order_count; ++i) {
        uint32_t index = order[i];
        struct pros_dml_entry *entry = &runtime->manager->entries[index];
        enum pros_dml_session_state state;
        uint64_t process_handle = 0u;

        rc = pros_dml_get_state(runtime->manager, entry->manifest.id, &state);
        if (rc != PROS_DML_OK)
            goto rollback;
        if (state == PROS_DML_SESSION_FAILED) {
            /* A failed launch has no tracked live process after clean rollback. */
            rc = pros_dml_transition(runtime->manager, entry->manifest.id,
                                     PROS_DML_SESSION_STOPPED);
            if (rc != PROS_DML_OK)
                goto rollback;
            state = PROS_DML_SESSION_STOPPED;
        }
        if (state != PROS_DML_SESSION_STOPPED) {
            rc = PROS_DML_ESTATE;
            goto rollback;
        }

        rc = pros_dml_transition(runtime->manager, entry->manifest.id,
                                 PROS_DML_SESSION_STARTING);
        if (rc != PROS_DML_OK)
            goto rollback;

        rc = backend_status(runtime->ops.start(&entry->manifest,
                                                &process_handle,
                                                runtime->context));
        if (rc != PROS_DML_OK) {
            (void)pros_dml_transition(runtime->manager, entry->manifest.id,
                                      PROS_DML_SESSION_FAILED);
            /*
             * A defensive adapter may have created a process before a later
             * launch step failed. If it published a nonzero handle, retain
             * ownership and route it through the same reverse-order rollback
             * path. If stop fails, runtime_stop_index leaves the handle tracked
             * in FAILED state so a later runtime_stop() can retry cleanup.
             */
            if (process_handle != PROS_DML_INVALID_PROCESS_HANDLE) {
                runtime->process_handles[index] = process_handle;
                runtime->active_order[runtime->active_count++] = index;
                started_this_call[started_count++] = index;
                if (index == root_index)
                    runtime->active_root = root_index;
            }
            goto rollback;
        }
        /*
         * Zero is reserved as the invalid handle. Treat a backend that reports
         * success without publishing a usable handle as a contract violation;
         * never record an un-stoppable process as an active session.
         */
        if (process_handle == PROS_DML_INVALID_PROCESS_HANDLE) {
            (void)pros_dml_transition(runtime->manager, entry->manifest.id,
                                      PROS_DML_SESSION_FAILED);
            rc = PROS_DML_EBACKEND;
            goto rollback;
        }

        runtime->process_handles[index] = process_handle;
        runtime->active_order[runtime->active_count++] = index;
        started_this_call[started_count++] = index;
        if (index == root_index)
            runtime->active_root = root_index;

        rc = pros_dml_transition(runtime->manager, entry->manifest.id,
                                 PROS_DML_SESSION_RUNNING);
        if (rc != PROS_DML_OK) {
            /* The process exists, so keep it tracked for a later stop attempt. */
            (void)pros_dml_transition(runtime->manager, entry->manifest.id,
                                      PROS_DML_SESSION_FAILED);
            runtime->active_root = order_contains(runtime, root_index)
                                      ? root_index : PROS_DML_NO_SELECTION;
            (void)runtime_event_push(runtime,
                PROS_DML_EVENT_SESSION_START_FAILED,
                PROS_DML_EROLLBACK, requested_id);
            return PROS_DML_EROLLBACK;
        }
    }

    runtime->active_root = root_index;
    (void)runtime_event_push(runtime, PROS_DML_EVENT_SESSION_STARTED,
                             PROS_DML_OK, requested_id);
    return PROS_DML_OK;

rollback:
    while (started_count != 0u) {
        uint32_t index = started_this_call[--started_count];
        int stop_rc = runtime_stop_index(runtime, index);
        if (stop_rc != PROS_DML_OK) {
            runtime->active_root = order_contains(runtime, root_index)
                                       ? root_index : PROS_DML_NO_SELECTION;
            (void)runtime_event_push(runtime,
                PROS_DML_EVENT_SESSION_START_FAILED,
                PROS_DML_EROLLBACK, requested_id);
            return PROS_DML_EROLLBACK;
        }
    }
    runtime->active_root = PROS_DML_NO_SELECTION;
    for (uint32_t i = 0u; i < PROS_DML_ID_MAX; ++i)
        runtime->session_desktop_id[i] = '\0';
    (void)runtime_event_push(runtime, PROS_DML_EVENT_SESSION_START_FAILED,
                             rc, requested_id);
    return rc;
}

static int runtime_stop_locked(struct pros_dml_runtime *runtime)
{
    char desktop_id[PROS_DML_ID_MAX];
    if (!runtime_valid(runtime))
        return PROS_DML_EINVAL;
    if (runtime->active_count == 0u)
        return PROS_DML_OK;
    if (!runtime_event_reserve(runtime, 2u))
        return PROS_DML_ENOSPC;
    for (uint32_t i = 0u; i < PROS_DML_ID_MAX; ++i) {
        desktop_id[i] = runtime->session_desktop_id[i];
        if (desktop_id[i] == '\0')
            break;
    }
    (void)runtime_event_push(runtime, PROS_DML_EVENT_SESSION_STOPPING,
                             PROS_DML_OK, desktop_id);
    while (runtime->active_count != 0u) {
        uint32_t index = runtime->active_order[runtime->active_count - 1u];
        int rc = runtime_stop_index(runtime, index);
        if (rc != PROS_DML_OK) {
            if (runtime->active_count == 0u) {
                runtime->active_root = PROS_DML_NO_SELECTION;
                for (uint32_t i = 0u; i < PROS_DML_ID_MAX; ++i)
                    runtime->session_desktop_id[i] = '\0';
            }
            (void)runtime_event_push(runtime,
                PROS_DML_EVENT_SESSION_STOP_FAILED, rc, desktop_id);
            return rc;
        }
    }
    runtime->active_root = PROS_DML_NO_SELECTION;
    for (uint32_t i = 0u; i < PROS_DML_ID_MAX; ++i)
        runtime->session_desktop_id[i] = '\0';
    (void)runtime_event_push(runtime, PROS_DML_EVENT_SESSION_STOPPED,
                             PROS_DML_OK, desktop_id);
    return PROS_DML_OK;
}

static int runtime_event_next_locked(
    struct pros_dml_runtime *runtime,
    struct pros_dml_runtime_event *event_out)
{
    if (!runtime_valid(runtime) || !event_out)
        return PROS_DML_EINVAL;
    if (runtime->event_count == 0u)
        return PROS_DML_ENOENT;
    *event_out = runtime->events[runtime->event_head];
    runtime->events[runtime->event_head] =
        (struct pros_dml_runtime_event){0};
    runtime->event_head =
        (runtime->event_head + 1u) % PROS_DML_RUNTIME_EVENT_CAPACITY;
    --runtime->event_count;
    if (runtime->event_count == 0u)
        runtime->event_tail = runtime->event_head;
    return PROS_DML_OK;
}

static int runtime_suspend_index(struct pros_dml_runtime *runtime,
                                 uint32_t index)
{
    struct pros_dml_entry *entry;
    enum pros_dml_session_state state;
    int rc;

    if (!runtime_valid(runtime) || index >= runtime->manager->count ||
        !runtime->manager->entries[index].registered ||
        !order_contains(runtime, index))
        return PROS_DML_EINVAL;
    if (!runtime->ops.suspend || !runtime->ops.resume)
        return PROS_DML_EFEATURE;

    entry = &runtime->manager->entries[index];
    rc = pros_dml_get_state(runtime->manager, entry->manifest.id, &state);
    if (rc != PROS_DML_OK)
        return rc;
    if (state == PROS_DML_SESSION_SUSPENDED)
        return PROS_DML_OK;
    if (state != PROS_DML_SESSION_RUNNING &&
        state != PROS_DML_SESSION_SUSPENDING)
        return PROS_DML_ESTATE;
    if (state == PROS_DML_SESSION_RUNNING) {
        rc = pros_dml_transition(runtime->manager, entry->manifest.id,
                                 PROS_DML_SESSION_SUSPENDING);
        if (rc != PROS_DML_OK)
            return rc;
    }

    /* Retain SUSPENDING on failure so the same child nonce is retried. */
    rc = backend_status(runtime->ops.suspend(
        &entry->manifest, runtime->process_handles[index], runtime->context));
    if (rc != PROS_DML_OK)
        return rc;
    return pros_dml_transition(runtime->manager, entry->manifest.id,
                               PROS_DML_SESSION_SUSPENDED);
}

static int runtime_resume_index(struct pros_dml_runtime *runtime,
                                uint32_t index)
{
    struct pros_dml_entry *entry;
    enum pros_dml_session_state state;
    int rc;

    if (!runtime_valid(runtime) || index >= runtime->manager->count ||
        !runtime->manager->entries[index].registered ||
        !order_contains(runtime, index))
        return PROS_DML_EINVAL;
    if (!runtime->ops.suspend || !runtime->ops.resume)
        return PROS_DML_EFEATURE;

    entry = &runtime->manager->entries[index];
    rc = pros_dml_get_state(runtime->manager, entry->manifest.id, &state);
    if (rc != PROS_DML_OK)
        return rc;
    if (state == PROS_DML_SESSION_RUNNING)
        return PROS_DML_OK;
    if (state != PROS_DML_SESSION_SUSPENDED &&
        state != PROS_DML_SESSION_RESUMING)
        return PROS_DML_ESTATE;
    if (state == PROS_DML_SESSION_SUSPENDED) {
        rc = pros_dml_transition(runtime->manager, entry->manifest.id,
                                 PROS_DML_SESSION_RESUMING);
        if (rc != PROS_DML_OK)
            return rc;
    }

    /* Retain RESUMING on failure so the same child nonce is retried. */
    rc = backend_status(runtime->ops.resume(
        &entry->manifest, runtime->process_handles[index], runtime->context));
    if (rc != PROS_DML_OK)
        return rc;
    return pros_dml_transition(runtime->manager, entry->manifest.id,
                               PROS_DML_SESSION_RUNNING);
}

static int runtime_suspend_locked(struct pros_dml_runtime *runtime)
{
    if (!runtime_valid(runtime))
        return PROS_DML_EINVAL;
    if (runtime->active_count == 0u)
        return PROS_DML_ENOENT;
    if (!runtime->ops.suspend || !runtime->ops.resume)
        return PROS_DML_EFEATURE;
    /* Suspend consumers before their dependencies. */
    for (uint32_t i = runtime->active_count; i > 0u; --i) {
        int rc = runtime_suspend_index(runtime,
                                       runtime->active_order[i - 1u]);
        if (rc != PROS_DML_OK)
            return rc;
    }
    return PROS_DML_OK;
}

static int runtime_resume_locked(struct pros_dml_runtime *runtime)
{
    if (!runtime_valid(runtime))
        return PROS_DML_EINVAL;
    if (runtime->active_count == 0u)
        return PROS_DML_ENOENT;
    if (!runtime->ops.suspend || !runtime->ops.resume)
        return PROS_DML_EFEATURE;
    /* Resume dependencies before their consumers. */
    for (uint32_t i = 0u; i < runtime->active_count; ++i) {
        int rc = runtime_resume_index(runtime, runtime->active_order[i]);
        if (rc != PROS_DML_OK)
            return rc;
    }
    return PROS_DML_OK;
}

static int runtime_active_locked(const struct pros_dml_runtime *runtime,
                            const char **desktop_id)
{
    if (!runtime_valid(runtime) || !desktop_id)
        return PROS_DML_EINVAL;
    /*
     * A root ID alone is not proof of a live session: the runtime structure is
     * public storage and may be corrupted. A selected root must be represented
     * in the tracked active dependency order before it can be reported active.
     */
    if (runtime->active_count == 0u)
        return PROS_DML_ENOENT;
    /* Retained processes with no live root are failed/incomplete, not idle. */
    if (runtime->active_root == PROS_DML_NO_SELECTION)
        return PROS_DML_ESTATE;
    if (runtime->active_root >= runtime->manager->count ||
        !runtime->manager->entries[runtime->active_root].registered ||
        !order_contains(runtime, runtime->active_root))
        return PROS_DML_ESTATE;
    /*
     * A session is active only while every tracked dependency and the root are
     * RUNNING. FAILED entries may remain tracked for cleanup, but they must
     * never be reported as a healthy active desktop.
     */
    for (uint32_t i = 0; i < runtime->active_count; ++i) {
        enum pros_dml_session_state state;
        uint32_t index = runtime->active_order[i];
        int rc = pros_dml_get_state(
            runtime->manager,
            runtime->manager->entries[index].manifest.id,
            &state);
        if (rc != PROS_DML_OK)
            return rc;
        if (state != PROS_DML_SESSION_RUNNING)
            return PROS_DML_ESTATE;
    }
    *desktop_id = runtime->manager->entries[runtime->active_root].manifest.id;
    return PROS_DML_OK;
}


static int runtime_get_session_ref_locked(
    const struct pros_dml_runtime *runtime,
    struct pros_dml_session_ref *out_ref)
{
    struct pros_dml_session_ref candidate;
    const char *desktop_id;
    int rc;

    if (!out_ref || !runtime_valid(runtime))
        return PROS_DML_EINVAL;
    if (runtime->active_count == 0u)
        return PROS_DML_ENOENT;
    if (runtime->session_generation == 0u ||
        runtime->active_root == PROS_DML_NO_SELECTION)
        return PROS_DML_ESTATE;

    rc = runtime_active_locked(runtime, &desktop_id);
    if (rc != PROS_DML_OK)
        return rc;
    (void)desktop_id;

    candidate.session_id = runtime->active_root + 1u;
    candidate.reserved = 0u;
    candidate.generation = runtime->session_generation;
    candidate.runtime_cookie = runtime->instance_cookie;
    candidate.runtime_address = (uintptr_t)runtime;
    *out_ref = candidate;
    return PROS_DML_OK;
}

static int runtime_validate_session_ref_locked(
    const struct pros_dml_runtime *runtime,
    const struct pros_dml_session_ref *session_ref)
{
    const char *desktop_id;
    int rc;

    if (!session_ref || !runtime_valid(runtime) ||
        session_ref->session_id == 0u || session_ref->reserved != 0u ||
        session_ref->generation == 0u ||
        session_ref->session_id > runtime->manager->count)
        return PROS_DML_EINVAL;
    if (session_ref->runtime_cookie != runtime->instance_cookie ||
        session_ref->runtime_address != (uintptr_t)runtime)
        return PROS_DML_ESTALE;
    if (runtime->active_count == 0u ||
        runtime->session_generation != session_ref->generation ||
        runtime->active_root + 1u != session_ref->session_id)
        return PROS_DML_ESTALE;

    rc = runtime_active_locked(runtime, &desktop_id);
    if (rc != PROS_DML_OK)
        return rc;
    (void)desktop_id;
    return PROS_DML_OK;
}

/*
 * Every public entry point shares the same atomic try-gate. A concurrent caller
 * receives ESTATE and may retry after the in-flight synchronous operation
 * completes. The gate remains held while backend callbacks run, so callback
 * re-entry cannot race lifecycle, event-queue, or generation state.
 */
int pros_dml_runtime_init(struct pros_dml_runtime *runtime,
                          struct pros_dml_manager *manager,
                          const struct pros_dml_runtime_ops *ops,
                          void *context)
{
    if (!runtime_enter())
        return PROS_DML_ESTATE;
    int rc = runtime_init_locked(runtime, manager, ops, context);
    runtime_leave();
    return rc;
}

int pros_dml_runtime_start(struct pros_dml_runtime *runtime,
                           const char *desktop_id)
{
    if (!runtime_enter())
        return PROS_DML_ESTATE;
    int rc = runtime_start_locked(runtime, desktop_id);
    runtime_leave();
    return rc;
}

int pros_dml_runtime_poll(struct pros_dml_runtime *runtime)
{
    if (!runtime)
        return PROS_DML_EINVAL;
    if (!runtime_enter())
        return PROS_DML_ESTATE;
    if (!runtime_valid(runtime) || runtime->active_count == 0u) {
        runtime_leave();
        return PROS_DML_ESTATE;
    }
    if (!runtime->ops.poll) {
        runtime_leave();
        return PROS_DML_EFEATURE;
    }
    /* Reserve the crash event before polling can reap a child. */
    if (!runtime_event_reserve(runtime, 1u)) {
        runtime_leave();
        return PROS_DML_ENOSPC;
    }

    for (uint32_t i = 0u; i < runtime->active_count; ++i) {
        uint32_t index = runtime->active_order[i];
        const struct pros_dml_manifest *manifest =
            &runtime->manager->entries[index].manifest;
        int rc = runtime->ops.poll(manifest,
            runtime->process_handles[index], runtime->context);
        if (rc == PROS_DML_ECHILD_EXITED) {
            int event_rc = runtime_event_push(
                runtime, PROS_DML_EVENT_SESSION_CRASHED, rc,
                runtime->session_desktop_id);
            runtime_leave();
            return event_rc == PROS_DML_OK ? PROS_DML_ECHILD_EXITED
                                           : event_rc;
        }
        if (rc != PROS_DML_OK) {
            runtime_leave();
            return rc;
        }
    }
    runtime_leave();
    return PROS_DML_OK;
}

int pros_dml_runtime_stop(struct pros_dml_runtime *runtime)
{
    if (!runtime_enter())
        return PROS_DML_ESTATE;
    int rc = runtime_stop_locked(runtime);
    runtime_leave();
    return rc;
}

int pros_dml_runtime_suspend(struct pros_dml_runtime *runtime)
{
    if (!runtime_enter())
        return PROS_DML_ESTATE;
    int rc = runtime_suspend_locked(runtime);
    runtime_leave();
    return rc;
}

int pros_dml_runtime_resume(struct pros_dml_runtime *runtime)
{
    if (!runtime_enter())
        return PROS_DML_ESTATE;
    int rc = runtime_resume_locked(runtime);
    runtime_leave();
    return rc;
}

int pros_dml_runtime_active(const struct pros_dml_runtime *runtime,
                            const char **desktop_id)
{
    if (!runtime_enter())
        return PROS_DML_ESTATE;
    int rc = runtime_active_locked(runtime, desktop_id);
    runtime_leave();
    return rc;
}

int pros_dml_runtime_event_next(
    struct pros_dml_runtime *runtime,
    struct pros_dml_runtime_event *event_out)
{
    if (!runtime_enter())
        return PROS_DML_ESTATE;
    int rc = runtime_event_next_locked(runtime, event_out);
    runtime_leave();
    return rc;
}

int pros_dml_runtime_get_session_ref(
    const struct pros_dml_runtime *runtime,
    struct pros_dml_session_ref *out_ref)
{
    if (!runtime_enter())
        return PROS_DML_ESTATE;
    int rc = runtime_get_session_ref_locked(runtime, out_ref);
    runtime_leave();
    return rc;
}

int pros_dml_runtime_validate_session_ref(
    const struct pros_dml_runtime *runtime,
    const struct pros_dml_session_ref *session_ref)
{
    if (!runtime_enter())
        return PROS_DML_ESTATE;
    int rc = runtime_validate_session_ref_locked(runtime, session_ref);
    runtime_leave();
    return rc;
}
