#include "desktop_plan.h"

#include <string.h>

struct plan_context {
    const struct pros_dml_manager *manager;
    uint8_t visiting[PROS_DML_MAX_DESKTOPS];
    uint8_t visited[PROS_DML_MAX_DESKTOPS];
    char staged[PROS_DML_MAX_DESKTOPS][PROS_DML_ID_MAX];
    uint32_t count;
};

static int plan_manager_valid(const struct pros_dml_manager *manager)
{
    return manager && manager->magic == PROS_DML_MANAGER_MAGIC &&
           manager->count <= PROS_DML_MAX_DESKTOPS;
}

static int plan_id_valid(const char *id)
{
    uint32_t length = 0;

    if (!id || id[0] == '\0')
        return 0;
    for (; length < PROS_DML_ID_MAX; ++length) {
        char c = id[length];

        if (c == '\0')
            break;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
            return 0;
    }
    if (length == 0u || length >= PROS_DML_ID_MAX)
        return 0;
    return !(length == 1u && id[0] == '.') &&
           !(length == 2u && id[0] == '.' && id[1] == '.');
}

static int plan_id_equal(const char *a, const char *b)
{
    uint32_t i = 0;

    while (i < PROS_DML_ID_MAX && a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i])
            return 0;
        ++i;
    }
    return i < PROS_DML_ID_MAX && a[i] == b[i];
}

static int plan_find(const struct pros_dml_manager *manager, const char *id)
{
    for (uint32_t i = 0; i < manager->count; ++i) {
        if (manager->entries[i].registered &&
            plan_id_equal(manager->entries[i].manifest.id, id))
            return (int)i;
    }
    return -1;
}

static int plan_visit(struct plan_context *context, uint32_t index)
{
    const struct pros_dml_manifest *manifest;

    if (index >= context->manager->count ||
        index >= PROS_DML_MAX_DESKTOPS ||
        !context->manager->entries[index].registered)
        return PROS_DML_EINVAL;
    if (context->visiting[index])
        return PROS_DML_ELOOP;
    if (context->visited[index])
        return PROS_DML_OK;

    manifest = &context->manager->entries[index].manifest;
    if (manifest->dependency_count > PROS_DML_MAX_DEPENDENCIES ||
        !plan_id_valid(manifest->id))
        return PROS_DML_EINVAL;

    context->visiting[index] = 1u;
    for (uint32_t d = 0; d < manifest->dependency_count; ++d) {
        int dependency;

        if (!plan_id_valid(manifest->dependencies[d]) ||
            plan_id_equal(manifest->id, manifest->dependencies[d])) {
            context->visiting[index] = 0u;
            return PROS_DML_EINVAL;
        }
        dependency = plan_find(context->manager, manifest->dependencies[d]);
        if (dependency < 0) {
            context->visiting[index] = 0u;
            return PROS_DML_ENODEP;
        }
        {
            int rc = plan_visit(context, (uint32_t)dependency);
            if (rc != PROS_DML_OK) {
                context->visiting[index] = 0u;
                return rc;
            }
        }
    }

    context->visiting[index] = 0u;
    context->visited[index] = 1u;
    if (context->count >= PROS_DML_MAX_DESKTOPS)
        return PROS_DML_ENOSPC;
    (void)memcpy(context->staged[context->count],
                 manifest->id, PROS_DML_ID_MAX);
    ++context->count;
    return PROS_DML_OK;
}

int pros_dml_plan(const struct pros_dml_manager *manager,
                  const char *desktop_id,
                  char out_ids[][PROS_DML_ID_MAX],
                  uint32_t capacity,
                  uint32_t *out_count)
{
    struct plan_context context = {0};
    int index;
    int rc;

    if (!out_count)
        return PROS_DML_EINVAL;
    *out_count = 0u;
    if (!plan_manager_valid(manager) || !plan_id_valid(desktop_id) ||
        !out_ids)
        return PROS_DML_EINVAL;

    index = plan_find(manager, desktop_id);
    if (index < 0)
        return PROS_DML_ENOENT;

    context.manager = manager;
    rc = plan_visit(&context, (uint32_t)index);
    if (rc != PROS_DML_OK)
        return rc;
    if (capacity < context.count)
        return PROS_DML_ENOSPC;

    (void)memcpy(out_ids, context.staged,
                 context.count * sizeof(context.staged[0]));
    *out_count = context.count;
    return PROS_DML_OK;
}
