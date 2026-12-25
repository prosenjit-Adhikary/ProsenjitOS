#include "dml_session_group.h"

static int group_storage_uninitialized(
    const struct pros_dml_session_group *group)
{
    if (!group || group->magic != 0u || group->operation_active != 0u ||
        group->supported_features != 0u || group->active_count != 0u ||
        group->power_state != PROS_DML_GROUP_POWER_ACTIVE ||
        group->restart_limit != 0u || group->clock_sample_valid != 0u ||
        group->restart_cooldown_ticks != 0u ||
        group->next_session_handle != 0u || group->last_observed_ticks != 0u ||
        group->ops.start ||
        group->ops.stop || group->context)
        return 0;
    for (uint32_t i = 0u; i < PROS_DML_MAX_SESSIONS; ++i) {
        const struct pros_dml_session_group_slot *slot = &group->slots[i];
        if (slot->manager.magic != 0u || slot->runtime.magic != 0u ||
            slot->session_handle != 0u || slot->state != 0u ||
            slot->restart_attempts != 0u || slot->last_failure_tick != 0u ||
            slot->last_restart_tick != 0u)
            return 0;
        for (uint32_t j = 0u; j < PROS_DML_ID_MAX; ++j)
            if (slot->desktop_id[j] != '\0')
                return 0;
    }
    return 1;
}

static void group_zero(struct pros_dml_session_group *group)
{
    uint8_t *bytes = (uint8_t *)group;
    for (uint64_t i = 0u; i < sizeof(*group); ++i)
        bytes[i] = 0u;
}

static int group_id_valid(const char *id)
{
    if (!id || id[0] == '\0')
        return 0;
    for (uint32_t i = 0u; i < PROS_DML_ID_MAX; ++i)
        if (id[i] == '\0')
            return 1;
    return 0;
}

static int group_bytes_zero(const uint8_t *bytes, uint64_t length)
{
    if (!bytes)
        return 0;
    for (uint64_t i = 0u; i < length; ++i)
        if (bytes[i] != 0u)
            return 0;
    return 1;
}

static int group_id_storage_valid(const char *id)
{
    if (!group_id_valid(id))
        return 0;
    uint32_t end = 0u;
    while (end < PROS_DML_ID_MAX && id[end] != '\0')
        ++end;
    for (uint32_t i = end + 1u; i < PROS_DML_ID_MAX; ++i)
        if (id[i] != '\0')
            return 0;
    return 1;
}

static int group_catalog_valid(const struct pros_dml_manager *catalog)
{
    if (!catalog || catalog->magic != PROS_DML_MANAGER_MAGIC ||
        catalog->count > PROS_DML_MAX_DESKTOPS ||
        (catalog->selected_index != PROS_DML_NO_SELECTION &&
         catalog->selected_index >= catalog->count) ||
        pros_dml_count(catalog) != catalog->count)
        return 0;

    for (uint32_t i = 0u; i < PROS_DML_MAX_DESKTOPS; ++i) {
        const struct pros_dml_entry *entry = &catalog->entries[i];
        if (i < catalog->count) {
            if (entry->registered != 1u ||
                entry->session_state !=
                    (uint32_t)PROS_DML_SESSION_STOPPED)
                return 0;
        } else if (entry->registered != 0u ||
                   entry->session_state !=
                       (uint32_t)PROS_DML_SESSION_STOPPED) {
            return 0;
        }
    }
    return 1;
}

static int group_enter(struct pros_dml_session_group *group)
{
    uint32_t expected = 0u;
    return __atomic_compare_exchange_n(&group->operation_active, &expected,
        1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void group_leave(struct pros_dml_session_group *group)
{
    __atomic_store_n(&group->operation_active, 0u, __ATOMIC_RELEASE);
}

static int group_output_disjoint(
    const struct pros_dml_session_group *group,
    const void *output,
    uint64_t output_size)
{
    uintptr_t group_start = (uintptr_t)group;
    uintptr_t output_start = (uintptr_t)output;
    if (!group || !output || output_size == 0u ||
        group_start > UINTPTR_MAX - sizeof(*group) ||
        output_start > UINTPTR_MAX - output_size)
        return 0;
    uintptr_t group_end = group_start + sizeof(*group);
    uintptr_t output_end = output_start + (uintptr_t)output_size;
    return group_end <= output_start || output_end <= group_start;
}

static int group_cooperative_power_ops(
    const struct pros_dml_session_group *group)
{
    return group && group->ops.suspend && group->ops.resume;
}

static int group_valid_locked(const struct pros_dml_session_group *group)
{
    uint32_t active = 0u;
    if (!group || group->magic != PROS_DML_SESSION_GROUP_MAGIC ||
        group->operation_active != 1u ||
        group->next_session_handle == 0u ||
        group->active_count > PROS_DML_MAX_SESSIONS ||
        group->power_state > PROS_DML_GROUP_POWER_RESUMING ||
        group->restart_limit > 3u || group->clock_sample_valid > 1u ||
        (group->clock_sample_valid == 0u &&
         group->last_observed_ticks != 0u) ||
        (group->restart_limit == 0u && group->restart_cooldown_ticks != 0u) ||
        (group->restart_limit != 0u && group->restart_cooldown_ticks == 0u) ||
        !group->ops.start || !group->ops.stop)
        return 0;

    for (uint32_t i = 0u; i < PROS_DML_MAX_SESSIONS; ++i) {
        const struct pros_dml_session_group_slot *slot = &group->slots[i];
        if (slot->state > PROS_DML_GROUP_SESSION_RESUMING ||
            slot->restart_attempts > group->restart_limit ||
            (slot->session_handle == 0u
                ? !group_bytes_zero((const uint8_t *)slot->desktop_id,
                                  sizeof(slot->desktop_id))
                : !group_id_storage_valid(slot->desktop_id)) ||
            slot->manager.magic != PROS_DML_MANAGER_MAGIC ||
            slot->manager.count > PROS_DML_MAX_DESKTOPS ||
            slot->runtime.magic != PROS_DML_RUNTIME_MAGIC)
            return 0;
        if (slot->state == PROS_DML_GROUP_SESSION_STOPPED) {
            /* A stopped slot may retain its last token until reuse so the
             * caller can drain the final STOPPED event and query state. */
        } else {
            if (slot->session_handle == 0u)
                return 0;
            ++active;
        }
    }
    if (active != group->active_count)
        return 0;
    if (group->power_state == PROS_DML_GROUP_POWER_SUSPENDED) {
        if (!group_cooperative_power_ops(group))
            return active == 0u;
        for (uint32_t i = 0u; i < PROS_DML_MAX_SESSIONS; ++i) {
            const struct pros_dml_session_group_slot *slot = &group->slots[i];
            if (slot->state != PROS_DML_GROUP_SESSION_STOPPED &&
                slot->state != PROS_DML_GROUP_SESSION_SUSPENDED)
                return 0;
        }
    }
    return 1;
}

static int group_accept_monotonic_ticks_locked(
    struct pros_dml_session_group *group,
    uint64_t now_ticks)
{
    if (group->clock_sample_valid != 0u &&
        now_ticks < group->last_observed_ticks)
        return PROS_DML_EBACKEND;

    group->last_observed_ticks = now_ticks;
    group->clock_sample_valid = 1u;
    return PROS_DML_OK;
}

static int group_find_slot(const struct pros_dml_session_group *group,
                           uint64_t session_handle)
{
    if (session_handle == PROS_DML_INVALID_SESSION_HANDLE)
        return -1;
    for (uint32_t i = 0u; i < PROS_DML_MAX_SESSIONS; ++i)
        if (group->slots[i].session_handle == session_handle)
            return (int)i;
    return -1;
}

int pros_dml_session_group_init(
    struct pros_dml_session_group *group,
    const struct pros_dml_manager *catalog,
    const struct pros_dml_runtime_ops *ops,
    void *context)
{
    if (!group || !catalog || !ops || !ops->start || !ops->stop ||
        ((ops->suspend == 0) != (ops->resume == 0)))
        return PROS_DML_EINVAL;
    if (!group_storage_uninitialized(group))
        return PROS_DML_ESTATE;
    if (!group_catalog_valid(catalog))
        return PROS_DML_EINVAL;

    group->magic = PROS_DML_SESSION_GROUP_MAGIC;
    group->supported_features = catalog->supported_features;
    group->next_session_handle = 1u;
    group->ops = *ops;
    group->context = context;

    for (uint32_t i = 0u; i < PROS_DML_MAX_SESSIONS; ++i) {
        struct pros_dml_session_group_slot *slot = &group->slots[i];
        int rc = pros_dml_init(&slot->manager, group->supported_features);
        if (rc != PROS_DML_OK) {
            group_zero(group);
            return rc;
        }
        for (uint32_t j = 0u; j < catalog->count; ++j) {
            rc = pros_dml_register(&slot->manager,
                                   &catalog->entries[j].manifest);
            if (rc != PROS_DML_OK) {
                group_zero(group);
                return rc;
            }
        }
        rc = pros_dml_runtime_init(&slot->runtime, &slot->manager,
                                   &group->ops, group->context);
        if (rc != PROS_DML_OK) {
            group_zero(group);
            return rc;
        }
        slot->state = PROS_DML_GROUP_SESSION_STOPPED;
    }
    return PROS_DML_OK;
}

int pros_dml_session_group_start(
    struct pros_dml_session_group *group,
    const char *desktop_id,
    uint64_t *session_handle_out)
{
    if (session_handle_out)
        *session_handle_out = PROS_DML_INVALID_SESSION_HANDLE;
    if (!group || !session_handle_out || !group_id_valid(desktop_id))
        return PROS_DML_EINVAL;
    if (!group_enter(group))
        return PROS_DML_ESTATE;
    if (!group_valid_locked(group)) {
        group_leave(group);
        return PROS_DML_EINVAL;
    }
    if (group->power_state != PROS_DML_GROUP_POWER_ACTIVE) {
        group_leave(group);
        return PROS_DML_ESTATE;
    }
    if (group->next_session_handle == UINT64_MAX ||
        group->active_count >= PROS_DML_MAX_SESSIONS) {
        group_leave(group);
        return PROS_DML_ENOSPC;
    }

    uint32_t index = PROS_DML_MAX_SESSIONS;
    for (uint32_t i = 0u; i < PROS_DML_MAX_SESSIONS; ++i) {
        if (group->slots[i].state == PROS_DML_GROUP_SESSION_STOPPED) {
            index = i;
            break;
        }
    }
    if (index == PROS_DML_MAX_SESSIONS) {
        group_leave(group);
        return PROS_DML_ENOSPC;
    }

    struct pros_dml_session_group_slot *slot = &group->slots[index];
    uint64_t handle = group->next_session_handle++;
    for (uint32_t i = 0u; i < PROS_DML_ID_MAX; ++i) {
        slot->desktop_id[i] = desktop_id[i];
        if (desktop_id[i] == '\0') {
            for (++i; i < PROS_DML_ID_MAX; ++i)
                slot->desktop_id[i] = '\0';
            break;
        }
    }
    slot->session_handle = handle;
    slot->state = PROS_DML_GROUP_SESSION_STARTING;
    slot->restart_attempts = 0u;
    slot->last_failure_tick = 0u;
    slot->last_restart_tick = 0u;

    int rc = pros_dml_runtime_start(&slot->runtime, desktop_id);
    if (rc == PROS_DML_OK) {
        slot->state = PROS_DML_GROUP_SESSION_RUNNING;
        ++group->active_count;
        *session_handle_out = handle;
        group_leave(group);
        return PROS_DML_OK;
    }

    if (slot->runtime.active_count != 0u) {
        slot->state = PROS_DML_GROUP_SESSION_FAILED;
        ++group->active_count;
        *session_handle_out = handle;
    } else {
        slot->state = PROS_DML_GROUP_SESSION_STOPPED;
        slot->session_handle = 0u;
        for (uint32_t i = 0u; i < PROS_DML_ID_MAX; ++i)
            slot->desktop_id[i] = '\0';
    }
    group_leave(group);
    return rc;
}

static int group_stop_slot_locked(
    struct pros_dml_session_group *group, uint32_t index)
{
    struct pros_dml_session_group_slot *slot = &group->slots[index];
    if (slot->state != PROS_DML_GROUP_SESSION_RUNNING &&
        slot->state != PROS_DML_GROUP_SESSION_SUSPENDING &&
        slot->state != PROS_DML_GROUP_SESSION_SUSPENDED &&
        slot->state != PROS_DML_GROUP_SESSION_RESUMING &&
        slot->state != PROS_DML_GROUP_SESSION_FAILED)
        return PROS_DML_ESTATE;
    if (slot->state == PROS_DML_GROUP_SESSION_FAILED &&
        slot->runtime.active_count == 0u) {
        slot->state = PROS_DML_GROUP_SESSION_STOPPED;
        --group->active_count;
        return PROS_DML_OK;
    }
    enum pros_dml_group_power_state prior_power_state = group->power_state;
    slot->state = PROS_DML_GROUP_SESSION_STOPPING;
    int rc = pros_dml_runtime_stop(&slot->runtime);
    if (rc == PROS_DML_OK) {
        slot->state = PROS_DML_GROUP_SESSION_STOPPED;
        --group->active_count;
    } else {
        slot->state = PROS_DML_GROUP_SESSION_FAILED;
        /* A failed stop must not leave a live slot reported as fully suspended. */
        if (prior_power_state == PROS_DML_GROUP_POWER_SUSPENDED)
            group->power_state = PROS_DML_GROUP_POWER_RESUMING;
    }
    return rc;
}

int pros_dml_session_group_stop(
    struct pros_dml_session_group *group,
    uint64_t session_handle)
{
    if (!group || session_handle == PROS_DML_INVALID_SESSION_HANDLE)
        return PROS_DML_EINVAL;
    if (!group_enter(group))
        return PROS_DML_ESTATE;
    if (!group_valid_locked(group)) {
        group_leave(group);
        return PROS_DML_EINVAL;
    }
    int index = group_find_slot(group, session_handle);
    if (index < 0) {
        group_leave(group);
        return PROS_DML_ESTALE;
    }

    int rc = group_stop_slot_locked(group, (uint32_t)index);
    group_leave(group);
    return rc;
}

int pros_dml_session_group_stop_all(
    struct pros_dml_session_group *group)
{
    int first_error = PROS_DML_OK;
    if (!group)
        return PROS_DML_EINVAL;
    if (!group_enter(group))
        return PROS_DML_ESTATE;
    if (!group_valid_locked(group)) {
        group_leave(group);
        return PROS_DML_EINVAL;
    }

    /*
     * A supervisor exit is a stop/reap operation, never a cooperative
     * suspend. Visit consumers/most recently started slots first. Continue
     * after an individual failure so every other owned child gets cleanup.
     */
    for (uint32_t i = PROS_DML_MAX_SESSIONS; i > 0u; --i) {
        struct pros_dml_session_group_slot *slot = &group->slots[i - 1u];
        if (slot->state == PROS_DML_GROUP_SESSION_STOPPED)
            continue;
        int rc = group_stop_slot_locked(group, i - 1u);
        if (rc != PROS_DML_OK && first_error == PROS_DML_OK)
            first_error = rc;
    }

    if (group->active_count == 0u && first_error == PROS_DML_OK)
        group->power_state = PROS_DML_GROUP_POWER_ACTIVE;
    group_leave(group);
    return first_error;
}

int pros_dml_session_group_set_restart_policy(
    struct pros_dml_session_group *group,
    uint32_t max_restarts,
    uint64_t cooldown_ticks)
{
    if (!group || max_restarts > 3u ||
        (max_restarts == 0u && cooldown_ticks != 0u) ||
        (max_restarts != 0u && cooldown_ticks == 0u))
        return PROS_DML_EINVAL;
    if (!group_enter(group))
        return PROS_DML_ESTATE;
    if (!group_valid_locked(group) ||
        group->power_state != PROS_DML_GROUP_POWER_ACTIVE ||
        group->active_count != 0u) {
        group_leave(group);
        return PROS_DML_ESTATE;
    }
    for (uint32_t i = 0u; i < PROS_DML_MAX_SESSIONS; ++i) {
        if (group->slots[i].state != PROS_DML_GROUP_SESSION_STOPPED) {
            group_leave(group);
            return PROS_DML_ESTATE;
        }
    }
    group->restart_limit = max_restarts;
    group->restart_cooldown_ticks = cooldown_ticks;
    for (uint32_t i = 0u; i < PROS_DML_MAX_SESSIONS; ++i) {
        group->slots[i].restart_attempts = 0u;
        group->slots[i].last_failure_tick = 0u;
        group->slots[i].last_restart_tick = 0u;
    }
    group_leave(group);
    return PROS_DML_OK;
}

int pros_dml_session_group_monitor(
    struct pros_dml_session_group *group,
    uint64_t now_ticks,
    uint32_t *crashed_count_out)
{
    uint32_t crashed = 0u;
    int failure = PROS_DML_OK;
    if (crashed_count_out)
        *crashed_count_out = 0u;
    if (!group || !crashed_count_out)
        return PROS_DML_EINVAL;
    if (!group_enter(group))
        return PROS_DML_ESTATE;
    if (!group_valid_locked(group)) {
        group_leave(group);
        return PROS_DML_EINVAL;
    }
    if (group->power_state != PROS_DML_GROUP_POWER_ACTIVE) {
        group_leave(group);
        return PROS_DML_ESTATE;
    }
    int time_rc = group_accept_monotonic_ticks_locked(group, now_ticks);
    if (time_rc != PROS_DML_OK) {
        group_leave(group);
        return time_rc;
    }

    for (uint32_t i = 0u; i < PROS_DML_MAX_SESSIONS; ++i) {
        struct pros_dml_session_group_slot *slot = &group->slots[i];
        if (slot->state != PROS_DML_GROUP_SESSION_RUNNING)
            continue;
        int rc = pros_dml_runtime_poll(&slot->runtime);
        if (rc == PROS_DML_ECHILD_EXITED) {
            slot->state = PROS_DML_GROUP_SESSION_FAILED;
            slot->last_failure_tick = now_ticks;
            ++crashed;
        } else if (rc != PROS_DML_OK && failure == PROS_DML_OK) {
            failure = rc;
        }
    }
    *crashed_count_out = crashed;
    group_leave(group);
    if (failure != PROS_DML_OK)
        return failure;
    return crashed != 0u ? PROS_DML_ECHILD_EXITED : PROS_DML_OK;
}

static int group_restart_failed_locked(
    struct pros_dml_session_group *group,
    uint32_t index,
    uint64_t now_ticks,
    uint64_t *new_session_handle_out)
{
    char desktop_id[PROS_DML_ID_MAX] = {0};
    struct pros_dml_session_group_slot *slot;
    int rc;

    if (!group || index >= PROS_DML_MAX_SESSIONS ||
        !new_session_handle_out)
        return PROS_DML_EINVAL;
    *new_session_handle_out = 0u;
    slot = &group->slots[index];
    if (slot->state != PROS_DML_GROUP_SESSION_FAILED)
        return PROS_DML_ESTATE;
    if (group->restart_limit == 0u)
        return PROS_DML_EFEATURE;
    if (slot->restart_attempts >= group->restart_limit)
        return PROS_DML_ENOSPC;
    if (now_ticks < slot->last_failure_tick ||
        now_ticks - slot->last_failure_tick < group->restart_cooldown_ticks ||
        now_ticks < slot->last_restart_tick ||
        (slot->last_restart_tick != 0u &&
         now_ticks - slot->last_restart_tick <
             group->restart_cooldown_ticks))
        return PROS_DML_EAGAIN;
    if (!group_id_storage_valid(slot->desktop_id))
        return PROS_DML_EINVAL;
    for (uint32_t i = 0u; i < PROS_DML_ID_MAX; ++i) {
        desktop_id[i] = slot->desktop_id[i];
        if (desktop_id[i] == '\0')
            break;
    }

    /* Reap/close every dependency in reverse order before publishing a retry. */
    rc = pros_dml_runtime_stop(&slot->runtime);
    if (rc != PROS_DML_OK)
        return rc;
    slot->state = PROS_DML_GROUP_SESSION_STOPPED;
    --group->active_count;
    if (group->next_session_handle == UINT64_MAX)
        return PROS_DML_ENOSPC;

    uint64_t new_handle = group->next_session_handle++;
    slot->session_handle = new_handle;
    slot->state = PROS_DML_GROUP_SESSION_STARTING;
    ++slot->restart_attempts;
    slot->last_restart_tick = now_ticks;
    slot->last_failure_tick = 0u;

    rc = pros_dml_runtime_start(&slot->runtime, desktop_id);
    if (rc == PROS_DML_OK) {
        slot->state = PROS_DML_GROUP_SESSION_RUNNING;
        ++group->active_count;
        *new_session_handle_out = new_handle;
        return PROS_DML_OK;
    }

    /* Keep a failed-attempt record addressable so stop can release the slot. */
    slot->state = PROS_DML_GROUP_SESSION_FAILED;
    slot->last_failure_tick = now_ticks;
    ++group->active_count;
    *new_session_handle_out = new_handle;
    return rc;
}

int pros_dml_session_group_restart_failed(
    struct pros_dml_session_group *group,
    uint64_t failed_session_handle,
    uint64_t now_ticks,
    uint64_t *new_session_handle_out)
{
    if (new_session_handle_out)
        *new_session_handle_out = 0u;
    if (!group || !new_session_handle_out || failed_session_handle == 0u)
        return PROS_DML_EINVAL;
    if (!group_enter(group))
        return PROS_DML_ESTATE;
    if (!group_valid_locked(group)) {
        group_leave(group);
        return PROS_DML_EINVAL;
    }
    if (group->power_state != PROS_DML_GROUP_POWER_ACTIVE) {
        group_leave(group);
        return PROS_DML_ESTATE;
    }
    int index = group_find_slot(group, failed_session_handle);
    if (index < 0) {
        group_leave(group);
        return PROS_DML_ESTALE;
    }
    if (group->slots[index].state != PROS_DML_GROUP_SESSION_FAILED) {
        group_leave(group);
        return PROS_DML_ESTATE;
    }
    int time_rc = group_accept_monotonic_ticks_locked(group, now_ticks);
    if (time_rc != PROS_DML_OK) {
        group_leave(group);
        return time_rc;
    }
    int rc = group_restart_failed_locked(
        group, (uint32_t)index, now_ticks, new_session_handle_out);
    group_leave(group);
    return rc;
}

int pros_dml_session_group_supervise(
    struct pros_dml_session_group *group,
    uint64_t now_ticks,
    struct pros_dml_session_group_report *report_out)
{
    int failure = PROS_DML_OK;
    if (!group || !report_out ||
        !group_output_disjoint(group, report_out, sizeof(*report_out)))
        return PROS_DML_EINVAL;
    *report_out = (struct pros_dml_session_group_report){0};
    if (!group_enter(group))
        return PROS_DML_ESTATE;
    if (!group_valid_locked(group)) {
        group_leave(group);
        return PROS_DML_EINVAL;
    }
    if (group->power_state != PROS_DML_GROUP_POWER_ACTIVE) {
        group_leave(group);
        return PROS_DML_ESTATE;
    }
    int time_rc = group_accept_monotonic_ticks_locked(group, now_ticks);
    if (time_rc != PROS_DML_OK) {
        group_leave(group);
        return time_rc;
    }

    /* Poll and mark crashes while holding the same group gate used by stop. */
    for (uint32_t i = 0u; i < PROS_DML_MAX_SESSIONS; ++i) {
        struct pros_dml_session_group_slot *slot = &group->slots[i];
        if (slot->state != PROS_DML_GROUP_SESSION_RUNNING)
            continue;
        int rc = pros_dml_runtime_poll(&slot->runtime);
        if (rc == PROS_DML_ECHILD_EXITED) {
            slot->state = PROS_DML_GROUP_SESSION_FAILED;
            slot->last_failure_tick = now_ticks;
            ++report_out->crashed_count;
        } else if (rc != PROS_DML_OK && failure == PROS_DML_OK) {
            failure = rc;
        }
    }

    /*
     * Restart only after the configured cooldown and within the bounded
     * attempt budget. Each slot is visited once per tick, so a failed restart
     * cannot spin in a tight loop or be retried repeatedly in the same tick.
     */
    for (uint32_t i = 0u; i < PROS_DML_MAX_SESSIONS; ++i) {
        struct pros_dml_session_group_slot *slot = &group->slots[i];
        uint64_t previous_handle = slot->session_handle;
        uint64_t replacement_handle = 0u;
        if (slot->state != PROS_DML_GROUP_SESSION_FAILED ||
            group->restart_limit == 0u)
            continue;
        if (slot->restart_attempts >= group->restart_limit) {
            ++report_out->restart_budget_exhausted_count;
            continue;
        }
        int rc = group_restart_failed_locked(group, i, now_ticks,
                                             &replacement_handle);
        if (replacement_handle != 0u &&
            report_out->restart_result_count < PROS_DML_MAX_SESSIONS) {
            struct pros_dml_session_group_restart_result *result =
                &report_out->restart_results[
                    report_out->restart_result_count++];
            result->previous_session_handle = previous_handle;
            result->current_session_handle = replacement_handle;
            result->status = rc;
            result->reserved = 0u;
        }
        if (rc == PROS_DML_OK) {
            ++report_out->restarted_count;
        } else if (rc == PROS_DML_EAGAIN) {
            ++report_out->cooldown_pending_count;
        } else if (rc == PROS_DML_ENOSPC &&
                   slot->restart_attempts >= group->restart_limit) {
            ++report_out->restart_budget_exhausted_count;
        } else if (failure == PROS_DML_OK) {
            failure = rc;
        }
    }

    group_leave(group);
    return failure;
}

int pros_dml_session_group_get_state(
    struct pros_dml_session_group *group,
    uint64_t session_handle,
    enum pros_dml_group_session_state *state_out)
{
    if (state_out)
        *state_out = PROS_DML_GROUP_SESSION_STOPPED;
    if (!group || !state_out ||
        session_handle == PROS_DML_INVALID_SESSION_HANDLE)
        return PROS_DML_EINVAL;
    if (!group_enter(group))
        return PROS_DML_ESTATE;
    if (!group_valid_locked(group)) {
        group_leave(group);
        return PROS_DML_EINVAL;
    }
    int index = group_find_slot(group, session_handle);
    if (index < 0) {
        group_leave(group);
        return PROS_DML_ESTALE;
    }
    *state_out = (enum pros_dml_group_session_state)
        group->slots[(uint32_t)index].state;
    group_leave(group);
    return PROS_DML_OK;
}

int pros_dml_session_group_event_next(
    struct pros_dml_session_group *group,
    uint64_t session_handle,
    struct pros_dml_runtime_event *event_out)
{
    if (!group || !event_out ||
        session_handle == PROS_DML_INVALID_SESSION_HANDLE)
        return PROS_DML_EINVAL;
    if (!group_enter(group))
        return PROS_DML_ESTATE;
    if (!group_valid_locked(group)) {
        group_leave(group);
        return PROS_DML_EINVAL;
    }
    int index = group_find_slot(group, session_handle);
    if (index < 0) {
        group_leave(group);
        return PROS_DML_ESTALE;
    }
    int rc = pros_dml_runtime_event_next(
        &group->slots[(uint32_t)index].runtime, event_out);
    group_leave(group);
    return rc;
}

int pros_dml_session_group_prepare_suspend(
    struct pros_dml_session_group *group)
{
    if (!group)
        return PROS_DML_EINVAL;
    if (!group_enter(group))
        return PROS_DML_ESTATE;
    if (!group_valid_locked(group) ||
        (group->power_state != PROS_DML_GROUP_POWER_ACTIVE &&
         group->power_state != PROS_DML_GROUP_POWER_SUSPENDING &&
         group->power_state != PROS_DML_GROUP_POWER_RESUMING)) {
        group_leave(group);
        return PROS_DML_ESTATE;
    }

    int cooperative = group_cooperative_power_ops(group);
    group->power_state = PROS_DML_GROUP_POWER_SUSPENDING;
    for (uint32_t i = PROS_DML_MAX_SESSIONS; i > 0u; --i) {
        struct pros_dml_session_group_slot *slot = &group->slots[i - 1u];
        if (slot->state == PROS_DML_GROUP_SESSION_STOPPED ||
            slot->state == PROS_DML_GROUP_SESSION_SUSPENDED)
            continue;

        int rc;
        if (cooperative &&
            slot->state == PROS_DML_GROUP_SESSION_RESUMING) {
            rc = pros_dml_runtime_resume(&slot->runtime);
            if (rc != PROS_DML_OK) {
                group_leave(group);
                return rc;
            }
            slot->state = PROS_DML_GROUP_SESSION_RUNNING;
        }

        if (cooperative &&
            (slot->state == PROS_DML_GROUP_SESSION_RUNNING ||
             slot->state == PROS_DML_GROUP_SESSION_SUSPENDING)) {
            slot->state = PROS_DML_GROUP_SESSION_SUSPENDING;
            rc = pros_dml_runtime_suspend(&slot->runtime);
            if (rc != PROS_DML_OK) {
                group_leave(group);
                return rc;
            }
            slot->state = PROS_DML_GROUP_SESSION_SUSPENDED;
            continue;
        }

        if (slot->state == PROS_DML_GROUP_SESSION_FAILED || !cooperative) {
            rc = group_stop_slot_locked(group, i - 1u);
            if (rc != PROS_DML_OK) {
                if (!cooperative)
                    group->power_state = PROS_DML_GROUP_POWER_ACTIVE;
                group_leave(group);
                return rc;
            }
            continue;
        }

        group_leave(group);
        return PROS_DML_ESTATE;
    }

    if (cooperative) {
        for (uint32_t i = 0u; i < PROS_DML_MAX_SESSIONS; ++i) {
            const struct pros_dml_session_group_slot *slot = &group->slots[i];
            if (slot->state != PROS_DML_GROUP_SESSION_STOPPED &&
                slot->state != PROS_DML_GROUP_SESSION_SUSPENDED) {
                group_leave(group);
                return PROS_DML_EBACKEND;
            }
        }
        group->power_state = PROS_DML_GROUP_POWER_SUSPENDED;
        group_leave(group);
        return PROS_DML_OK;
    }

    if (group->active_count != 0u) {
        group->power_state = PROS_DML_GROUP_POWER_ACTIVE;
        group_leave(group);
        return PROS_DML_EBACKEND;
    }
    group->power_state = PROS_DML_GROUP_POWER_SUSPENDED;
    group_leave(group);
    return PROS_DML_OK;
}

int pros_dml_session_group_resume(
    struct pros_dml_session_group *group)
{
    if (!group)
        return PROS_DML_EINVAL;
    if (!group_enter(group))
        return PROS_DML_ESTATE;
    if (!group_valid_locked(group) ||
        (group->power_state != PROS_DML_GROUP_POWER_SUSPENDED &&
         group->power_state != PROS_DML_GROUP_POWER_RESUMING)) {
        group_leave(group);
        return PROS_DML_ESTATE;
    }

    if (!group_cooperative_power_ops(group)) {
        if (group->active_count != 0u) {
            group_leave(group);
            return PROS_DML_ESTATE;
        }
        group->power_state = PROS_DML_GROUP_POWER_ACTIVE;
        group_leave(group);
        return PROS_DML_OK;
    }

    group->power_state = PROS_DML_GROUP_POWER_RESUMING;
    for (uint32_t i = 0u; i < PROS_DML_MAX_SESSIONS; ++i) {
        struct pros_dml_session_group_slot *slot = &group->slots[i];
        if (slot->state == PROS_DML_GROUP_SESSION_STOPPED ||
            slot->state == PROS_DML_GROUP_SESSION_RUNNING)
            continue;
        if (slot->state != PROS_DML_GROUP_SESSION_SUSPENDED &&
            slot->state != PROS_DML_GROUP_SESSION_RESUMING) {
            group_leave(group);
            return PROS_DML_ESTATE;
        }
        slot->state = PROS_DML_GROUP_SESSION_RESUMING;
        int rc = pros_dml_runtime_resume(&slot->runtime);
        if (rc != PROS_DML_OK) {
            group_leave(group);
            return rc;
        }
        slot->state = PROS_DML_GROUP_SESSION_RUNNING;
    }
    group->power_state = PROS_DML_GROUP_POWER_ACTIVE;
    group_leave(group);
    return PROS_DML_OK;
}

int pros_dml_session_group_active_count(
    struct pros_dml_session_group *group,
    uint32_t *active_count_out)
{
    if (active_count_out)
        *active_count_out = 0u;
    if (!group || !active_count_out)
        return PROS_DML_EINVAL;
    if (!group_enter(group))
        return PROS_DML_ESTATE;
    if (!group_valid_locked(group)) {
        group_leave(group);
        return PROS_DML_EINVAL;
    }
    *active_count_out = group->active_count;
    group_leave(group);
    return PROS_DML_OK;
}
