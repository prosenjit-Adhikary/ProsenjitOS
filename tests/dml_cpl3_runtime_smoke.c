#include "dml_runtime.h"
#include "dml_session_control.h"

static uint32_t started;
static uint32_t stopped;

/* The CPL3 initial stack is one page. These fixed-size registries are process
 * lifetime state, not automatic locals; keeping them in BSS avoids a multi-KB
 * stack frame before the smoke test has exercised any runtime behavior. */
static struct pros_dml_manager smoke_manager;
static struct pros_dml_runtime smoke_runtime;

static int smoke_start(const struct pros_dml_manifest *manifest,
                       uint64_t *handle, void *context)
{
    (void)context;
    if (!manifest || !handle || started != 0u)
        return -1;
    ++started;
    *handle = 0xD001u;
    return 0;
}

static int smoke_stop(const struct pros_dml_manifest *manifest,
                      uint64_t handle, void *context)
{
    (void)context;
    if (!manifest || handle != 0xD001u || started != 1u || stopped != 0u)
        return -1;
    ++stopped;
    return 0;
}

static int same_text(const char *left, const char *right)
{
    uint32_t i = 0u;
    if (!left || !right)
        return 0;
    while (left[i] && right[i] && left[i] == right[i])
        ++i;
    return left[i] == right[i];
}

static int smoke_shutdown(void *context)
{
    (void)context;
    return 0;
}

int dml_cpl3_smoke_main(uint64_t control_receive_handle,
                        uint64_t control_send_handle)
{
    struct pros_dml_runtime_ops ops = { smoke_start, smoke_stop };
    struct pros_dml_manifest manifest = {0};
    struct pros_dml_runtime_event event;
    const char *active_id = 0;
    uint32_t expected[] = {
        PROS_DML_EVENT_SESSION_STARTING,
        PROS_DML_EVENT_SESSION_STARTED,
        PROS_DML_EVENT_SESSION_STOPPING,
        PROS_DML_EVENT_SESSION_STOPPED
    };

    if (pros_dml_init(&smoke_manager, 0u) != PROS_DML_OK)
        return 1;
    manifest.struct_size = sizeof(manifest);
    manifest.abi_version = PROS_DML_ABI_VERSION;
    manifest.version_major = 1u;
    manifest.required_features = 0u;
    manifest.dependency_count = 0u;
    manifest.id[0] = 's'; manifest.id[1] = 'm';
    manifest.id[2] = 'o'; manifest.id[3] = 'k';
    manifest.id[4] = 'e'; manifest.id[5] = '\0';
    manifest.entry_point[0] = 'b'; manifest.entry_point[1] = 'i';
    manifest.entry_point[2] = 'n'; manifest.entry_point[3] = '/';
    manifest.entry_point[4] = 'a'; manifest.entry_point[5] = 'p';
    manifest.entry_point[6] = 'p'; manifest.entry_point[7] = '\0';

    if (pros_dml_register(&smoke_manager, &manifest) != PROS_DML_OK ||
        pros_dml_runtime_init(&smoke_runtime, &smoke_manager, &ops, 0) != PROS_DML_OK ||
        pros_dml_runtime_start(&smoke_runtime, "smoke") != PROS_DML_OK ||
        started != 1u ||
        pros_dml_runtime_active(&smoke_runtime, &active_id) != PROS_DML_OK ||
        !same_text(active_id, "smoke") ||
        pros_dml_runtime_stop(&smoke_runtime) != PROS_DML_OK ||
        stopped != 1u ||
        pros_dml_runtime_active(&smoke_runtime, &active_id) != PROS_DML_ENOENT)
        return 2;

    for (uint32_t i = 0u; i < sizeof(expected) / sizeof(expected[0]); ++i) {
        if (pros_dml_runtime_event_next(&smoke_runtime, &event) != PROS_DML_OK ||
            event.type != expected[i] || event.sequence != (uint64_t)i + 1u ||
            !same_text(event.desktop_id, "smoke"))
            return 3;
    }
    if (pros_dml_runtime_event_next(&smoke_runtime, &event) != PROS_DML_ENOENT)
        return 4;

    /* The kernel-only VFS smoke launch has no control handles. A real V2
     * child receives both capabilities and must complete STOP/ACK before
     * exiting, exercising the actual CPL3 helper rather than mock transport. */
    if ((control_receive_handle == 0u) != (control_send_handle == 0u) ||
        (control_receive_handle != 0u &&
         control_receive_handle == control_send_handle))
        return 5;
    if (control_receive_handle != 0u) {
        struct pros_dml_session_control_state control_state = {0};
        int control_rc;
        do {
            control_rc = pros_dml_session_control_poll(
                control_receive_handle, control_send_handle,
                &control_state, smoke_shutdown, 0);
        } while (control_rc == 0);
        if (control_rc != 1)
            return 6;
        /* The public V2 ABI smoke test pins this child's exit status to 38. */
        return 38;
    }
    return 0;
}
