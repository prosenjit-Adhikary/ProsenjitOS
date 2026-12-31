#include "dml_runtime.h"

#if defined(_MSC_VER)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

/*
 * One nonblocking gate serializes every public DML runtime operation. It is
 * global because manager/runtime storage is caller-owned and may be shared;
 * an atomic try-enter avoids data races across CPUs and rejects callback
 * re-entry without spinning while a synchronous backend callback is active.
 * This is serialized control-plane safety, not concurrent multi-session
 * support. Catalog/manager mutation remains forbidden while a runtime exists.
 */
#if defined(_MSC_VER)
/* Interlocked operations provide the same acquire/release exclusion on MSVC. */
static volatile LONG runtime_operation_active;

static int runtime_enter(void)
{
    return InterlockedCompareExchange(&runtime_operation_active, 1, 0) == 0;
}

static void runtime_leave(void)
{
    (void)InterlockedExchange(&runtime_operation_active, 0);
}
#else
static uint32_t runtime_operation_active;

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
#endif

/* Monotonic runtime identity; allocation is serialized by runtime_enter(). */
static uint64_t runtime_instance_sequence;

/*
 * The manager is public storage. Validate the registry's contiguous-prefix
 * invariant here too: runtime init/stop must not accept a manager with holes
 * or hidden registrations merely because no manifest lookup is needed yet.
 */
static int runtime_manager_valid(const struct pros_dml_manager *manager)
{
    if (!manager || manager->magic != PROS_DML_MANAGER_MAGIC ||
        manager->count > PROS_DML_MAX_DESKTOPS)
        return 0;

    for (uint32_t i = 0; i < PROS_DML_MAX_DESKTOPS; ++i) {
        if (i < manager->count) {
            if (manager->entries[i].registered != 1u)
                return 0;
        } else if (manager->entries[i].registered != 0u) {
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
        (runtime->active_count == 0u &&
         runtime->active_session_generation != 0u) ||
        (runtime->active_count != 0u &&
         runtime->active_session_generation == 0u))
        return 0;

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
        if (runtime->active_root != PROS_DML_NO_SELECTION)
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
        if (runtime->active_count == 0u)
            runtime->active_session_generation = 0u;
        return rc;
    }

    runtime->process_handles[index] = 0u;
    (void)order_remove(runtime, index);
    if (runtime->active_count == 0u)
        runtime->active_session_generation = 0u;
    return PROS_DML_OK;
}

static int runtime_init_locked(struct pros_dml_runtime *runtime,
                          struct pros_dml_manager *manager,
                          const struct pros_dml_runtime_ops *ops,
                          void *context)
{
    if (!runtime || !runtime_manager_valid(manager) ||
        !ops || !ops->start || !ops->stop)
        return PROS_DML_EINVAL;
    /* Runtime storage is zero-initialized and may be initialized only once. */
    if (runtime->magic != 0u)
        return runtime->magic == PROS_DML_RUNTIME_MAGIC
                   ? PROS_DML_ESTATE : PROS_DML_EINVAL;
    if (runtime_instance_sequence == UINT64_MAX)
        return PROS_DML_ENOSPC;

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

    runtime->magic = 0u;
    runtime->manager = manager;
    runtime->ops = *ops;
    runtime->context = context;
    runtime->active_count = 0u;
    runtime->active_root = PROS_DML_NO_SELECTION;
    runtime->next_session_generation = 1u;
    runtime->instance_cookie = ++runtime_instance_sequence;
    runtime->active_session_generation = 0u;
    for (uint32_t i = 0; i < PROS_DML_MAX_DESKTOPS; ++i) {
        runtime->process_handles[i] = 0u;
        runtime->active_order[i] = 0u;
    }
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
    int rc;

    if (!runtime_valid(runtime) || !desktop_id)
        return PROS_DML_EINVAL;
    if (runtime->active_count != 0u)
        return PROS_DML_ESTATE;

    rc = pros_dml_resolve_order(runtime->manager, desktop_id, order,
                                PROS_DML_MAX_DESKTOPS, &order_count);
    if (rc != PROS_DML_OK)
        return rc;
    if (order_count == 0u)
        return PROS_DML_EINVAL;
    if (runtime->next_session_generation == 0u)
        return PROS_DML_ENOSPC;
    root_index = order[order_count - 1u];
    runtime->active_session_generation = runtime->next_session_generation;
    ++runtime->next_session_generation;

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
            return PROS_DML_EROLLBACK;
        }
    }

    runtime->active_root = root_index;
    return PROS_DML_OK;

rollback:
    while (started_count != 0u) {
        uint32_t index = started_this_call[--started_count];
        int stop_rc = runtime_stop_index(runtime, index);
        if (stop_rc != PROS_DML_OK) {
            runtime->active_root = order_contains(runtime, root_index)
                                       ? root_index : PROS_DML_NO_SELECTION;
            return PROS_DML_EROLLBACK;
        }
    }
    runtime->active_root = PROS_DML_NO_SELECTION;
    if (runtime->active_count == 0u)
        runtime->active_session_generation = 0u;
    return rc;
}

static int runtime_stop_locked(struct pros_dml_runtime *runtime)
{
    if (!runtime_valid(runtime))
        return PROS_DML_EINVAL;
    while (runtime->active_count != 0u) {
        uint32_t index = runtime->active_order[runtime->active_count - 1u];
        int rc = runtime_stop_index(runtime, index);
        if (rc != PROS_DML_OK)
            return rc;
    }
    runtime->active_root = PROS_DML_NO_SELECTION;
    runtime->active_session_generation = 0u;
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
    if (runtime->active_session_generation == 0u ||
        runtime->active_root == PROS_DML_NO_SELECTION)
        return PROS_DML_ESTATE;

    rc = runtime_active_locked(runtime, &desktop_id);
    if (rc != PROS_DML_OK)
        return rc;
    (void)desktop_id;

    candidate.session_id = runtime->active_root + 1u;
    candidate.reserved = 0u;
    candidate.generation = runtime->active_session_generation;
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
        runtime->active_session_generation != session_ref->generation ||
        runtime->active_root + 1u != session_ref->session_id)
        return PROS_DML_ESTALE;

    rc = runtime_active_locked(runtime, &desktop_id);
    if (rc != PROS_DML_OK)
        return rc;
    (void)desktop_id;
    return PROS_DML_OK;
}


/*
 * Public entry points all use the same atomic try-gate. A concurrent caller
 * receives ESTATE and may retry after the in-flight synchronous operation
 * completes. Backend callbacks execute while the gate is held, so re-entry
 * remains fail-closed and cannot race session order or generation updates.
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

int pros_dml_runtime_stop(struct pros_dml_runtime *runtime)
{
    if (!runtime_enter())
        return PROS_DML_ESTATE;
    int rc = runtime_stop_locked(runtime);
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
