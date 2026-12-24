#include "dml_session_group.h"

static int group_storage_uninitialized(
    const struct pros_dml_session_group *group)
{
    if (!group || group->magic != 0u || group->operation_active != 0u ||
        group->supported_features != 0u || group->active_count != 0u ||
        group->next_session_handle != 0u || group->ops.start ||
        group->ops.stop || group->context)
        return 0;
    for (uint32_t i = 0u; i < PROS_DML_MAX_SESSIONS; ++i) {
        const struct pros_dml_session_group_slot *slot = &group->slots[i];
        if (slot->manager.magic != 0u || slot->runtime.magic != 0u ||
            slot->session_handle != 0u || slot->state != 0u)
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

static int group_valid_locked(const struct pros_dml_session_group *group)
{
    uint32_t active = 0u;
    if (!group || group->magic != PROS_DML_SESSION_GROUP_MAGIC ||
        group->operation_active != 1u ||
        group->next_session_handle == 0u ||
        group->active_count > PROS_DML_MAX_SESSIONS ||
        !group->ops.start || !group->ops.stop)
        return 0;

    for (uint32_t i = 0u; i < PROS_DML_MAX_SESSIONS; ++i) {
        const struct pros_dml_session_group_slot *slot = &group->slots[i];
        if (slot->state > PROS_DML_GROUP_SESSION_FAILED ||
            slot->manager.magic != PROS_DML_MANAGER_MAGIC ||
            slot->manager.count > PROS_DML_MAX_DESKTOPS ||
            slot->runtime.magic != PROS_DML_RUNTIME_MAGIC)
            return 0;
        if (slot->state == PROS_DML_GROUP_SESSION_STOPPED) {
            if (slot->session_handle != 0u)
                return 0;
        } else {
            if (slot->session_handle == 0u)
                return 0;
            ++active;
        }
    }
    return active == group->active_count;
}

static int group_find_slot(const struct pros_dml_session_group *group,
                           uint64_t session_handle)
{
    if (session_handle == PROS_DML_INVALID_SESSION_HANDLE)
        return -1;
    for (uint32_t i = 0u; i < PROS_DML_MAX_SESSIONS; ++i)
        if (group->slots[i].session_handle == session_handle &&
            group->slots[i].state != PROS_DML_GROUP_SESSION_STOPPED)
            return (int)i;
    return -1;
}

int pros_dml_session_group_init(
    struct pros_dml_session_group *group,
    const struct pros_dml_manager *catalog,
    const struct pros_dml_runtime_ops *ops,
    void *context)
{
    if (!group || !catalog || !ops || !ops->start || !ops->stop)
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
    slot->session_handle = handle;
    slot->state = PROS_DML_GROUP_SESSION_STARTING;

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
    }
    group_leave(group);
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

    struct pros_dml_session_group_slot *slot = &group->slots[(uint32_t)index];
    if (slot->state != PROS_DML_GROUP_SESSION_RUNNING &&
        slot->state != PROS_DML_GROUP_SESSION_FAILED) {
        group_leave(group);
        return PROS_DML_ESTATE;
    }
    slot->state = PROS_DML_GROUP_SESSION_STOPPING;
    int rc = pros_dml_runtime_stop(&slot->runtime);
    if (rc == PROS_DML_OK) {
        slot->state = PROS_DML_GROUP_SESSION_STOPPED;
        slot->session_handle = 0u;
        --group->active_count;
    } else {
        slot->state = PROS_DML_GROUP_SESSION_FAILED;
    }
    group_leave(group);
    return rc;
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
