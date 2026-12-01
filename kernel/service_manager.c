#include "service_manager.h"

static struct pros_service services[PROS_SERVICE_MAX];
static uint32_t service_count;

static int service_name_valid(const char *name)
{
    if (!name || name[0] == '\0')
        return 0;
    for (uint32_t i = 0; i < PROS_SERVICE_NAME_MAX; ++i) {
        if (name[i] == '\0')
            return 1;
        if (name[i] == '/' || name[i] == ' ')
            return 0;
    }
    return 0;
}

static void service_name_copy(char destination[PROS_SERVICE_NAME_MAX],
                              const char *source)
{
    for (uint32_t i = 0; i < PROS_SERVICE_NAME_MAX; ++i) {
        destination[i] = source[i];
        if (source[i] == '\0')
            return;
    }
}

static int service_name_equal(const char *a, const char *b)
{
    if (!a || !b)
        return 0;
    while (*a && *b) {
        if (*a != *b)
            return 0;
        ++a;
        ++b;
    }
    return *a == *b;
}

static int service_find(const char *name)
{
    if (!service_name_valid(name))
        return -1;
    for (uint32_t i = 0; i < service_count; ++i)
        if (services[i].registered &&
            services[i].definition.name &&
            service_name_equal(services[i].definition.name, name))
            return (int)i;
    return -1;
}

static int service_start_index(uint32_t index, uint8_t *visiting,
                               uint32_t *started_order,
                               uint32_t *started_count)
{
    struct pros_service *service;
    if (index >= service_count || !visiting || !started_order ||
        !started_count || *started_count > PROS_SERVICE_MAX)
        return PROS_SERVICE_EINVAL;
    service = &services[index];

    if (service->state == PROS_SERVICE_RUNNING && service->active)
        return PROS_SERVICE_OK;
    if (service->active)
        return PROS_SERVICE_EBUSY;
    if (service->state == PROS_SERVICE_STARTING)
        return PROS_SERVICE_ELOOP;
    if (visiting[index])
        return PROS_SERVICE_ELOOP;
    if (!service->definition.start)
        return PROS_SERVICE_EINVAL;

    visiting[index] = 1u;
    service->state = PROS_SERVICE_STARTING;

    for (uint32_t d = 0; d < service->definition.dependency_count; ++d) {
        int dep = service_find(service->definition.dependencies[d]);
        int rc;
        if (dep < 0) {
            service->state = PROS_SERVICE_FAILED;
            visiting[index] = 0u;
            return PROS_SERVICE_ENOENT;
        }
        rc = service_start_index((uint32_t)dep, visiting,
                                 started_order, started_count);
        if (rc != PROS_SERVICE_OK) {
            service->state = PROS_SERVICE_FAILED;
            visiting[index] = 0u;
            return rc;
        }
    }

    {
        uint32_t limit = service->definition.max_retries;
        if (limit > PROS_SERVICE_MAX_RETRIES)
            limit = PROS_SERVICE_MAX_RETRIES;

        for (uint32_t attempt = 0; attempt <= limit; ++attempt) {
            int rc = service->definition.start(service->definition.context);
            if (rc == 0) {
                service->active = 1u;
                service->state = PROS_SERVICE_RUNNING;
                if (*started_count >= PROS_SERVICE_MAX) {
                    service->state = PROS_SERVICE_FAILED;
                    service->active = 0u;
                    visiting[index] = 0u;
                    return PROS_SERVICE_ENOSPC;
                }
                started_order[(*started_count)++] = index;
                visiting[index] = 0u;
                return PROS_SERVICE_OK;
            }
            if (service->restart_count != UINT32_MAX)
                ++service->restart_count;
            if (attempt == limit)
                break;
        }
    }

    /* A failed start callback must release any resources it acquired itself. */
    service->state = PROS_SERVICE_FAILED;
    service->active = 0u;
    visiting[index] = 0u;
    return PROS_SERVICE_EFAILED;
}

static int service_stop_index(uint32_t index, uint8_t *visiting)
{
    enum pros_service_state previous_state;
    if (index >= service_count || !visiting)
        return PROS_SERVICE_EINVAL;
    if (services[index].state == PROS_SERVICE_STOPPED ||
        services[index].state == PROS_SERVICE_DEFINED)
        return PROS_SERVICE_OK;
    if (!services[index].active) {
        services[index].state = PROS_SERVICE_STOPPED;
        return PROS_SERVICE_OK;
    }
    if (visiting[index])
        return PROS_SERVICE_ELOOP;
    if (!services[index].definition.stop)
        return PROS_SERVICE_EINVAL;

    previous_state = services[index].state;
    visiting[index] = 1u;
    services[index].state = PROS_SERVICE_STOPPING;

    /* Stop only live dependants, preserving dependency shutdown ordering. */
    for (uint32_t i = 0; i < service_count; ++i) {
        if (!services[i].registered || !services[i].active)
            continue;
        for (uint32_t d = 0; d < services[i].definition.dependency_count; ++d) {
            const char *dep = services[i].definition.dependencies[d];
            if (dep && service_name_equal(dep, services[index].definition.name)) {
                int rc = service_stop_index(i, visiting);
                if (rc != PROS_SERVICE_OK) {
                    /* The parent is still live; preserve its prior state. */
                    services[index].state = previous_state;
                    visiting[index] = 0u;
                    return rc;
                }
            }
        }
    }

    if (services[index].definition.stop(services[index].definition.context) != 0) {
        services[index].state = PROS_SERVICE_FAILED;
        visiting[index] = 0u;
        return PROS_SERVICE_EFAILED;
    }

    services[index].active = 0u;
    services[index].state = PROS_SERVICE_STOPPED;
    visiting[index] = 0u;
    return PROS_SERVICE_OK;
}

static int service_start_rollback(const uint32_t *started_order,
                                  uint32_t started_count)
{
    if (!started_order || started_count > PROS_SERVICE_MAX)
        return PROS_SERVICE_EINVAL;
    while (started_count > 0u) {
        struct pros_service *service =
            &services[started_order[--started_count]];
        if (!service->active)
            continue;
        if (service->definition.stop(service->definition.context) != 0) {
            service->state = PROS_SERVICE_FAILED;
            /* Keep dependencies alive if a dependant could not be stopped. */
            return PROS_SERVICE_EFAILED;
        }
        service->active = 0u;
        service->state = PROS_SERVICE_STOPPED;
    }
    return PROS_SERVICE_OK;
}

int service_manager_init(void)
{
    /*
     * Reinitialization must never discard live callback/context ownership.
     * The single owner must stop all active services before resetting.
     */
    for (uint32_t i = 0; i < service_count; ++i)
        if (services[i].active)
            return PROS_SERVICE_EBUSY;

    for (uint32_t i = 0; i < PROS_SERVICE_MAX; ++i)
        services[i] = (struct pros_service){0};
    service_count = 0;
    return PROS_SERVICE_OK;
}

int service_register(const struct pros_service_definition *definition)
{
    struct pros_service *service;

    if (!definition || !service_name_valid(definition->name) ||
        !definition->start || !definition->stop ||
        definition->dependency_count > PROS_SERVICE_MAX_DEPS)
        return PROS_SERVICE_EINVAL;
    if (service_find(definition->name) >= 0)
        return PROS_SERVICE_EBUSY;
    for (uint32_t d = 0; d < definition->dependency_count; ++d) {
        const char *dependency = definition->dependencies[d];
        if (!service_name_valid(dependency) ||
            service_name_equal(dependency, definition->name))
            return PROS_SERVICE_EINVAL;
        for (uint32_t previous = 0; previous < d; ++previous) {
            if (service_name_equal(dependency,
                                   definition->dependencies[previous]))
                return PROS_SERVICE_EINVAL;
        }
    }
    if (service_count >= PROS_SERVICE_MAX)
        return PROS_SERVICE_ENOSPC;

    service = &services[service_count];
    *service = (struct pros_service){0};
    service->definition = *definition;

    /*
     * Copy all identifiers into manager-owned storage. The callbacks and
     * context remain caller-owned and must outlive the registered service.
     */
    service_name_copy(service->name_storage, definition->name);
    service->definition.name = service->name_storage;
    for (uint32_t d = 0; d < PROS_SERVICE_MAX_DEPS; ++d) {
        service->definition.dependencies[d] = 0;
        if (d < definition->dependency_count) {
            service_name_copy(service->dependency_storage[d],
                              definition->dependencies[d]);
            service->definition.dependencies[d] =
                service->dependency_storage[d];
        }
    }

    service->state = PROS_SERVICE_DEFINED;
    service->restart_count = 0;
    service->registered = 1u;
    ++service_count;
    return PROS_SERVICE_OK;
}

int service_start(const char *name)
{
    int index = service_find(name);
    uint8_t visiting[PROS_SERVICE_MAX] = {0};
    uint32_t started_order[PROS_SERVICE_MAX] = {0};
    uint32_t started_count = 0u;
    int rc;
    if (index < 0)
        return PROS_SERVICE_ENOENT;
    rc = service_start_index((uint32_t)index, visiting,
                             started_order, &started_count);
    if (rc != PROS_SERVICE_OK &&
        service_start_rollback(started_order, started_count) !=
            PROS_SERVICE_OK)
        return PROS_SERVICE_EFAILED;
    return rc;
}

int service_stop(const char *name)
{
    int index = service_find(name);
    uint8_t visiting[PROS_SERVICE_MAX] = {0};
    if (index < 0)
        return PROS_SERVICE_ENOENT;
    return service_stop_index((uint32_t)index, visiting);
}

int service_restart(const char *name)
{
    int rc = service_stop(name);
    if (rc != PROS_SERVICE_OK)
        return rc;
    return service_start(name);
}

int service_start_all(void)
{
    uint32_t started_order[PROS_SERVICE_MAX] = {0};
    uint32_t started_count = 0u;
    for (uint32_t i = 0; i < service_count; ++i) {
        uint8_t visiting[PROS_SERVICE_MAX] = {0};
        int rc = service_start_index(i, visiting, started_order,
                                     &started_count);
        if (rc != PROS_SERVICE_OK) {
            if (service_start_rollback(started_order, started_count) !=
                PROS_SERVICE_OK)
                return PROS_SERVICE_EFAILED;
            return rc;
        }
    }
    return PROS_SERVICE_OK;
}

int service_stop_all(void)
{
    for (uint32_t i = service_count; i > 0; --i) {
        int rc = service_stop(services[i - 1u].definition.name);
        if (rc != PROS_SERVICE_OK)
            return rc;
    }
    return PROS_SERVICE_OK;
}

int service_status(const char *name, enum pros_service_state *state,
                   uint32_t *restart_count)
{
    int index = service_find(name);
    if (index < 0 || !state || !restart_count)
        return PROS_SERVICE_EINVAL;
    *state = services[index].state;
    *restart_count = services[index].restart_count;
    return PROS_SERVICE_OK;
}

static int sm_test_start(void *context)
{
    uint32_t *value = (uint32_t *)context;
    if (!value)
        return -1;
    ++*value;
    return 0;
}

static int sm_test_fail(void *context)
{
    (void)context;
    return -1;
}

static int sm_test_stop(void *context)
{
    uint32_t *value = (uint32_t *)context;
    if (!value)
        return -1;
    if (*value == 0)
        return -1;
    --*value;
    return 0;
}

struct sm_lifecycle_test_context {
    uint32_t starts;
    uint32_t stop_attempts;
    uint32_t stop_successes;
    uint8_t fail_start;
    uint8_t fail_stop;
};

static int sm_lifecycle_test_start(void *context)
{
    struct sm_lifecycle_test_context *test =
        (struct sm_lifecycle_test_context *)context;
    if (!test)
        return -1;
    ++test->starts;
    return test->fail_start ? -1 : 0;
}

static int sm_lifecycle_test_stop(void *context)
{
    struct sm_lifecycle_test_context *test =
        (struct sm_lifecycle_test_context *)context;
    if (!test)
        return -1;
    ++test->stop_attempts;
    if (test->fail_stop)
        return -1;
    ++test->stop_successes;
    return 0;
}

int service_manager_selftest(void)
{
    uint32_t a = 0, b = 0;
    enum pros_service_state state;
    uint32_t retries;

    if (service_manager_init() != PROS_SERVICE_OK)
        return -1;

    {
        const struct pros_service_definition bad_self = {
            .name = "bad-self", .start = sm_test_start, .stop = sm_test_stop,
            .context = &a, .dependency_count = 1,
            .dependencies = {"bad-self"}, .max_retries = 0
        };
        const struct pros_service_definition bad_name = {
            .name = "bad/name", .start = sm_test_start, .stop = sm_test_stop,
            .context = &a, .dependency_count = 0, .max_retries = 0
        };
        const struct pros_service_definition duplicate_deps = {
            .name = "duplicate-deps", .start = sm_test_start,
            .stop = sm_test_stop, .context = &a, .dependency_count = 2,
            .dependencies = {"base", "base"}, .max_retries = 0
        };
        if (service_register(&bad_self) != PROS_SERVICE_EINVAL ||
            service_register(&bad_name) != PROS_SERVICE_EINVAL ||
            service_register(&duplicate_deps) != PROS_SERVICE_EINVAL)
            return -14;
    }

    {
        const struct pros_service_definition base = {
            .name = "base", .start = sm_test_start, .stop = sm_test_stop,
            .context = &a, .dependency_count = 0, .max_retries = 0
        };
        const struct pros_service_definition child = {
            .name = "child", .start = sm_test_start, .stop = sm_test_stop,
            .context = &b, .dependency_count = 1,
            .dependencies = {"base"}, .max_retries = 1
        };
        if (service_register(&base) != PROS_SERVICE_OK ||
            service_register(&child) != PROS_SERVICE_OK ||
            service_register(&base) != PROS_SERVICE_EBUSY)
            return -2;
    }

    if (service_start("child") != PROS_SERVICE_OK || a != 1 || b != 1)
        return -3;
    if (service_status("child", &state, &retries) != PROS_SERVICE_OK ||
        state != PROS_SERVICE_RUNNING || retries != 0)
        return -4;
    if (service_stop("base") != PROS_SERVICE_OK || a != 0 || b != 0)
        return -5;
    if (service_start("missing") != PROS_SERVICE_ENOENT)
        return -6;
    if (service_restart("child") != PROS_SERVICE_OK ||
        service_status("child", &state, &retries) != PROS_SERVICE_OK ||
        state != PROS_SERVICE_RUNNING || a != 1u || b != 1u)
        return -7;
    if (service_manager_init() != PROS_SERVICE_EBUSY ||
        service_status("child", &state, &retries) != PROS_SERVICE_OK ||
        state != PROS_SERVICE_RUNNING || a != 1u || b != 1u)
        return -23;
    if (service_stop("base") != PROS_SERVICE_OK || a != 0u || b != 0u)
        return -24;

    if (service_manager_init() != PROS_SERVICE_OK)
        return -8;
    {
        const struct pros_service_definition loop_a = {
            .name = "loop-a", .start = sm_test_start, .stop = sm_test_stop,
            .context = &a, .dependency_count = 1,
            .dependencies = {"loop-b"}, .max_retries = 0
        };
        const struct pros_service_definition loop_b = {
            .name = "loop-b", .start = sm_test_start, .stop = sm_test_stop,
            .context = &b, .dependency_count = 1,
            .dependencies = {"loop-a"}, .max_retries = 0
        };
        if (service_register(&loop_a) != PROS_SERVICE_OK ||
            service_register(&loop_b) != PROS_SERVICE_OK ||
            service_start("loop-a") != PROS_SERVICE_ELOOP)
            return -9;
    }

    /*
     * Registration must own service/dependency identifiers, even when the
     * caller supplied mutable stack buffers that change after registration.
     */
    if (service_manager_init() != PROS_SERVICE_OK)
        return -15;
    {
        char temporary_name[PROS_SERVICE_NAME_MAX] = "temporary";
        char dependency_name[PROS_SERVICE_NAME_MAX] = "base";
        const struct pros_service_definition base = {
            .name = "base", .start = sm_test_start, .stop = sm_test_stop,
            .context = &a, .dependency_count = 0, .max_retries = 0
        };
        struct pros_service_definition temporary = {
            .name = temporary_name, .start = sm_test_start,
            .stop = sm_test_stop, .context = &b, .dependency_count = 1,
            .dependencies = {dependency_name}, .max_retries = 0
        };
        a = 0;
        b = 0;
        if (service_register(&base) != PROS_SERVICE_OK ||
            service_register(&temporary) != PROS_SERVICE_OK)
            return -16;
        temporary_name[0] = 'X';
        dependency_name[0] = 'X';
        if (service_start("temporary") != PROS_SERVICE_OK ||
            a != 1u || b != 1u ||
            service_stop("base") != PROS_SERVICE_OK || a != 0u || b != 0u)
            return -17;
    }

    /* Missing dependencies must fail closed rather than partially starting. */
    if (service_manager_init() != PROS_SERVICE_OK)
        return -10;
    {
        const struct pros_service_definition missing_dep = {
            .name = "missing-dep", .start = sm_test_start, .stop = sm_test_stop,
            .context = &a, .dependency_count = 1,
            .dependencies = {"does-not-exist"}, .max_retries = 0
        };
        if (service_register(&missing_dep) != PROS_SERVICE_OK ||
            service_start("missing-dep") != PROS_SERVICE_ENOENT ||
            service_status("missing-dep", &state, &retries) != PROS_SERVICE_OK ||
            state != PROS_SERVICE_FAILED || a != 0)
            return -11;
    }

    /* Retry exhaustion is bounded: max_retries=2 means exactly three starts. */
    if (service_manager_init() != PROS_SERVICE_OK)
        return -12;
    {
        const struct pros_service_definition failing = {
            .name = "failing", .start = sm_test_fail, .stop = sm_test_stop,
            .context = &a, .dependency_count = 0, .max_retries = 2
        };
        if (service_register(&failing) != PROS_SERVICE_OK ||
            service_start("failing") != PROS_SERVICE_EFAILED ||
            service_status("failing", &state, &retries) != PROS_SERVICE_OK ||
            state != PROS_SERVICE_FAILED || retries != 3u)
            return -13;
    }

    if (service_manager_init() != PROS_SERVICE_OK)
        return -21;
    {
        struct sm_lifecycle_test_context base_context = {0};
        struct sm_lifecycle_test_context child_context = {
            .fail_start = 1u
        };
        const struct pros_service_definition base = {
            .name = "rollback-base", .start = sm_lifecycle_test_start,
            .stop = sm_lifecycle_test_stop, .context = &base_context,
            .dependency_count = 0, .max_retries = 0
        };
        const struct pros_service_definition child = {
            .name = "rollback-child", .start = sm_lifecycle_test_start,
            .stop = sm_lifecycle_test_stop, .context = &child_context,
            .dependency_count = 1,
            .dependencies = {"rollback-base"}, .max_retries = 0
        };
        if (service_manager_init() != PROS_SERVICE_OK ||
            service_register(&base) != PROS_SERVICE_OK ||
            service_register(&child) != PROS_SERVICE_OK ||
            service_start_all() != PROS_SERVICE_EFAILED ||
            service_status("rollback-base", &state, &retries) !=
                PROS_SERVICE_OK || state != PROS_SERVICE_STOPPED ||
            service_status("rollback-child", &state, &retries) !=
                PROS_SERVICE_OK || state != PROS_SERVICE_FAILED ||
            base_context.starts != 1u ||
            base_context.stop_successes != 1u ||
            child_context.stop_attempts != 0u)
            return -18;
    }

    {
        struct sm_lifecycle_test_context base_context = {0};
        struct sm_lifecycle_test_context child_context = {
            .fail_stop = 1u
        };
        const struct pros_service_definition base = {
            .name = "stop-base", .start = sm_lifecycle_test_start,
            .stop = sm_lifecycle_test_stop, .context = &base_context,
            .dependency_count = 0, .max_retries = 0
        };
        const struct pros_service_definition child = {
            .name = "stop-child", .start = sm_lifecycle_test_start,
            .stop = sm_lifecycle_test_stop, .context = &child_context,
            .dependency_count = 1,
            .dependencies = {"stop-base"}, .max_retries = 0
        };
        if (service_manager_init() != PROS_SERVICE_OK ||
            service_register(&base) != PROS_SERVICE_OK ||
            service_register(&child) != PROS_SERVICE_OK ||
            service_start("stop-child") != PROS_SERVICE_OK ||
            service_stop("stop-base") != PROS_SERVICE_EFAILED ||
            service_status("stop-base", &state, &retries) !=
                PROS_SERVICE_OK || state != PROS_SERVICE_RUNNING ||
            service_status("stop-child", &state, &retries) !=
                PROS_SERVICE_OK || state != PROS_SERVICE_FAILED ||
            base_context.stop_attempts != 0u ||
            child_context.stop_attempts != 1u ||
            child_context.stop_successes != 0u)
            return -19;

        child_context.fail_stop = 0u;
        if (service_stop("stop-base") != PROS_SERVICE_OK ||
            service_status("stop-base", &state, &retries) !=
                PROS_SERVICE_OK || state != PROS_SERVICE_STOPPED ||
            service_status("stop-child", &state, &retries) !=
                PROS_SERVICE_OK || state != PROS_SERVICE_STOPPED ||
            base_context.stop_successes != 1u ||
            child_context.stop_successes != 1u)
            return -20;
    }

    /* Do not leave test registrations pointing at expired stack contexts. */
    if (service_manager_init() != PROS_SERVICE_OK ||
        service_start("stop-base") != PROS_SERVICE_ENOENT)
        return -22;
    return PROS_SERVICE_OK;
}
