#include "dml_runtime.h"
#include "dml_session_group.h"
#include "dml_native_backend.h"
#include "dml_session_control.h"
#include "abi/process.h"

static uint32_t started;
static uint32_t stopped;

/* The CPL3 initial stack is one page. These fixed-size registries are process
 * lifetime state, not automatic locals; keeping them in BSS avoids a multi-KB
 * stack frame before the smoke test has exercised any runtime behavior. */
static struct pros_dml_manager smoke_manager;
static struct pros_dml_runtime smoke_runtime;
static struct pros_dml_native_backend native_backend;
static struct pros_dml_manager native_manager;
static struct pros_dml_session_group native_group;
static uint32_t smoke_native_syscall_count;
static uint32_t smoke_deny_calls;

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

static int smoke_deny_executable(
    const char *absolute_path, const struct pros_dml_manifest *manifest,
    void *context)
{
    (void)absolute_path;
    (void)manifest;
    (void)context;
    if (smoke_deny_calls != UINT32_MAX)
        ++smoke_deny_calls;
    return 0;
}

/* Count every real CPL3 syscall issued by the native adapter. */
static uint64_t smoke_counting_invoke(
    uint64_t number, uint64_t arg1, uint64_t arg2,
    uint64_t arg3, uint64_t arg4, uint64_t *rdx_out, void *context)
{
    register uint64_t rax __asm__("rax") = number;
    register uint64_t rdi __asm__("rdi") = arg1;
    register uint64_t rsi __asm__("rsi") = arg2;
    register uint64_t rdx __asm__("rdx") = arg3;
    register uint64_t rcx __asm__("rcx") = arg4;
    (void)context;
    if (smoke_native_syscall_count != UINT32_MAX)
        ++smoke_native_syscall_count;
    __asm__ volatile ("int $0x80"
                      : "+a"(rax), "+d"(rdx), "+c"(rcx)
                      : "D"(rdi), "S"(rsi)
                      : "r8", "r9", "r10", "r11", "memory", "cc");
    if (rdx_out)
        *rdx_out = rdx;
    return rax;
}

static uint64_t smoke_counting_invoke_timeout(
    uint64_t number, uint64_t arg1, uint64_t arg2,
    uint64_t arg3, uint64_t arg4, uint64_t timeout_ms,
    uint64_t *rdx_out, void *context)
{
    register uint64_t rax __asm__("rax") = number;
    register uint64_t rdi __asm__("rdi") = arg1;
    register uint64_t rsi __asm__("rsi") = arg2;
    register uint64_t rdx __asm__("rdx") = arg3;
    register uint64_t rcx __asm__("rcx") = arg4;
    register uint64_t r8 __asm__("r8") = timeout_ms;
    (void)context;
    if (smoke_native_syscall_count != UINT32_MAX)
        ++smoke_native_syscall_count;
    __asm__ volatile ("int $0x80"
                      : "+a"(rax), "+d"(rdx), "+c"(rcx), "+r"(r8)
                      : "D"(rdi), "S"(rsi)
                      : "r9", "r10", "r11", "memory", "cc");
    if (rdx_out)
        *rdx_out = rdx;
    return rax;
}

/*
 * Test-only preflight for the immutable in-memory VFS fixture. This callback
 * does not grant trust: PROCESS_SPAWN still performs authoritative admission
 * against the exact VFS snapshot in the kernel.
 */
/*
 * CPL3 negative-path fixture: answer each STOP with a malformed ACK followed
 * by the correct ACK. The backend must reject the first response, retain its
 * process/endpoint ownership, then accept the queued valid response on retry.
 * Yield before exit so the parent can observe the retry while the child lives.
 */
static int smoke_send_malformed_then_valid_ack(
    uint64_t control_receive_handle,
    uint64_t control_send_handle)
{
    struct pros_dml_session_control_message stop = {0};
    struct pros_dml_session_control_message ack = {0};
    uint32_t received = 0u;
    uint32_t saw_power_control = 0u;
    uint64_t last_control_nonce = 0u;
    uint64_t rdx_out = 0u;
    /*
     * The child may be scheduled immediately after publication, before its
     * parent has sent a command. Use blocking IPC_RECEIVE so the kernel
     * atomically registers the waiter and yields to the parent. The same real
     * CPL3 endpoint handles SUSPEND/RESUME first and then STOP.
     */
    uint64_t result;
    for (;;) {
        received = 0u;
        result = smoke_counting_invoke(
            PROS_DML_SYS_IPC_RECEIVE, control_receive_handle,
            (uint64_t)(uintptr_t)&stop, (uint64_t)sizeof(stop),
            (uint64_t)(uintptr_t)&received, &rdx_out, 0);
        if (result != sizeof(stop) || received != sizeof(stop) ||
            stop.magic != PROS_DML_SESSION_CONTROL_MAGIC ||
            stop.version != PROS_DML_SESSION_CONTROL_VERSION ||
            stop.nonce == 0u)
            return -1;

        if (stop.command == PROS_DML_SESSION_CONTROL_STOP)
            break;
        if (stop.command != PROS_DML_SESSION_CONTROL_SUSPEND &&
            stop.command != PROS_DML_SESSION_CONTROL_RESUME)
            return -1;
        if ((last_control_nonce != 0u &&
             stop.nonce != last_control_nonce + 1u) ||
            stop.nonce <= last_control_nonce)
            return -1;

        /* ACK the exact v2 request only after accepting its transition. */
        ack.magic = PROS_DML_SESSION_CONTROL_MAGIC;
        ack.version = PROS_DML_SESSION_CONTROL_VERSION;
        ack.command = PROS_DML_SESSION_CONTROL_ACK;
        ack.nonce = stop.nonce;
        result = smoke_counting_invoke(
            PROS_DML_SYS_IPC_SEND, control_send_handle,
            (uint64_t)(uintptr_t)&ack, (uint64_t)sizeof(ack), 0u,
            &rdx_out, 0);
        if (result != PROSENJIT_SYSCALL_OK)
            return -8;
        last_control_nonce = stop.nonce;
        saw_power_control = 1u;
    }
    if (saw_power_control != 0u &&
        stop.nonce != last_control_nonce + 1u)
        return -9;

    /*
     * The native backend allocates monotonically increasing runtime handles.
     * Handle 1 is the crash-before-ACK fixture: exit immediately after STOP.
     * The parent must detect/reap this independent child exit, report failure,
     * retain the slot for one explicit cleanup retry, then release ownership.
     */
    if (saw_power_control == 0u && (stop.nonce == 1u) {
        /* Publish a malformed response, never a valid ACK, then crash. */
        ack.magic = PROS_DML_SESSION_CONTROL_MAGIC ^ 1u;
        ack.version = PROS_DML_SESSION_CONTROL_VERSION;
        ack.command = PROS_DML_SESSION_CONTROL_ACK;
        ack.nonce = stop.nonce;
        result = smoke_counting_invoke(
            PROS_DML_SYS_IPC_SEND, control_send_handle,
            (uint64_t)(uintptr_t)&ack, (uint64_t)sizeof(ack), 0u,
            &rdx_out, 0);
        if (result != PROSENJIT_SYSCALL_OK)
            return -5;
        return 38;
    }

    if (saw_power_control == 0u && (stop.nonce == 3u) {
        /*
         * Deliberately withhold ACK, then block on a second receive. This
         * leaves the child alive but non-runnable while the parent exhausts
         * its bounded STOP poll budget; the supervisor must then terminate
         * the blocked child and retry reap/handle cleanup.
         */
        struct pros_dml_session_control_message unexpected = {0};
        uint32_t unexpected_received = 0u;
        result = smoke_counting_invoke(
            PROS_DML_SYS_IPC_RECEIVE, control_receive_handle,
            (uint64_t)(uintptr_t)&unexpected, (uint64_t)sizeof(unexpected),
            (uint64_t)(uintptr_t)&unexpected_received, &rdx_out, 0);
        return result == sizeof(unexpected) ? -6 : -7;
    }

    if (saw_power_control == 0u && (stop.nonce == 4u || stop.nonce == 5u) {
        /*
         * Do not ACK. Touch a canonical user address that is deliberately
         * outside this process's mappings; the kernel must reap this process
         * locally from the CPL3 page-fault path instead of halting the OS.
         */
        volatile uint64_t *unmapped =
            (volatile uint64_t *)(uintptr_t)0x0000700000000000ULL;
        uint64_t unexpected_value = *unmapped;
        return (int)(unexpected_value & 0x7Fu);
    }

    /*
     * Runtime handle 6 is the post-monitor restart fixture. It must perform
     * one clean STOP/ACK so the restart path proves recovery independently
     * of the malformed-ACK retry scenario already exercised by handles 1/2.
     */
    int clean_restart_ack =
        saw_power_control != 0u || stop.nonce == 6u;
    ack.magic = clean_restart_ack
        ? PROS_DML_SESSION_CONTROL_MAGIC
        : (PROS_DML_SESSION_CONTROL_MAGIC ^ 1u);
    ack.version = PROS_DML_SESSION_CONTROL_VERSION;
    ack.command = PROS_DML_SESSION_CONTROL_ACK;
    ack.nonce = stop.nonce;
    result = smoke_counting_invoke(
        PROS_DML_SYS_IPC_SEND, control_send_handle,
        (uint64_t)(uintptr_t)&ack, (uint64_t)sizeof(ack), 0u,
        &rdx_out, 0);
    if (result != PROSENJIT_SYSCALL_OK)
        return -2;

    if (!clean_restart_ack) {
        ack.magic = PROS_DML_SESSION_CONTROL_MAGIC;
        result = smoke_counting_invoke(
            PROS_DML_SYS_IPC_SEND, control_send_handle,
            (uint64_t)(uintptr_t)&ack, (uint64_t)sizeof(ack), 0u,
            &rdx_out, 0);
        if (result != PROSENJIT_SYSCALL_OK)
            return -3;
    }

    for (uint32_t i = 0u; i < 8u; ++i) {
        result = smoke_counting_invoke(
            PROS_DML_SYS_SCHED_YIELD, 0u, 0u, 0u, 0u, &rdx_out, 0);
        if (result != PROSENJIT_SYSCALL_OK &&
            result != PROS_DML_SYSCALL_INTERNAL_BLOCK)
            return -4;
    }
    return 0;
}

static int smoke_verify_executable(
    const char *absolute_path, const struct pros_dml_manifest *manifest,
    void *context)
{
    (void)context;
    return absolute_path && manifest &&
           same_text(absolute_path, "/system/desktops/smoke/bin/app") &&
           same_text(manifest->id, "smoke") &&
           (manifest->required_features &
            PROS_DML_FEATURE_SESSION_CONTROL_V2) != 0u;
}

int dml_cpl3_smoke_main(uint64_t control_receive_handle,
                        uint64_t control_send_handle)
{
    /*
     * The monotonic clock is a read-only user ABI: verify a nonzero reported
     * rate and nondecreasing ticks on the real CPL3 INT 0x80 path.
     */
    register uint64_t clock_rax __asm__("rax") =
        PROSENJIT_SYS_CLOCK_MONOTONIC;
    register uint64_t clock_rdx __asm__("rdx") = 0u;
    __asm__ volatile ("int $0x80"
        : "+a"(clock_rax), "+d"(clock_rdx)
        :
        : "r8", "r9", "r10", "r11", "memory", "cc");
    uint64_t first_tick = clock_rax;
    uint64_t clock_hz = clock_rdx;
    if (clock_hz == 0u)
        return 40;

    clock_rax = PROSENJIT_SYS_CLOCK_MONOTONIC;
    clock_rdx = 0u;
    __asm__ volatile ("int $0x80"
        : "+a"(clock_rax), "+d"(clock_rdx)
        :
        : "r8", "r9", "r10", "r11", "memory", "cc");
    if (clock_rdx != clock_hz || clock_rax < first_tick)
        return 41;

    struct pros_dml_runtime_ops ops = { smoke_start, smoke_stop, 0, 0, 0 };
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
        struct pros_dml_session_control_state forged_state = {0};
        /*
         * A forged generation/slot must be rejected by the kernel without
         * running shutdown or consuming the child's real control endpoint.
         */
        if (pros_dml_session_control_poll(
                ~(uint64_t)0u, control_send_handle, &forged_state,
                smoke_shutdown, 0) != -2 ||
            forged_state.shutdown_complete != 0u ||
            forged_state.ack_sent != 0u)
            return 39;
        /*
         * Both live children exercise the real kernel IPC path with a malformed
         * ACK followed by a valid retry. This is deliberately not a host mock:
         * the native backend must preserve ownership after rejecting the first
         * response and complete STOP/WAIT/close only after the second.
         */
        if (smoke_send_malformed_then_valid_ack(
                control_receive_handle, control_send_handle) != 0)
            return 6;
        /* Native backend integration pins the child exit status to 38. */
        return 38;
    }

    /*
     * Exercise the real native backend from CPL3. It creates the control
     * channel, spawns this same ELF through the nested trusted VFS fixture,
     * performs STOP/ACK, waits for the child to exit, and closes both parent
     * endpoint capabilities. The child path above services the real request.
     */
    {
        struct pros_dml_runtime_ops native_ops =
            pros_dml_native_backend_runtime_ops();
        uint64_t rejected_handle = 0u;

        /* The native backend requires session-control capability before
         * it reaches the verifier. Set it here so this case tests the
         * rejecting verifier (not the earlier feature gate). */
        manifest.required_features = PROS_DML_FEATURE_SESSION_CONTROL_V2;
        /* A rejecting package preflight must fail before any kernel syscall. */
        smoke_native_syscall_count = 0u;
        smoke_deny_calls = 0u;
        if (pros_dml_native_backend_init(
                &native_backend, "/system/desktops", 0u,
                smoke_deny_executable, 0, smoke_counting_invoke, 0) !=
                PROS_DML_OK ||
            native_ops.start(&manifest, &rejected_handle,
                             &native_backend) != PROS_DML_EUNTRUSTED ||
            rejected_handle != 0u || smoke_native_syscall_count != 0u ||
            smoke_deny_calls != 1u ||
            pros_dml_native_backend_active_count(&native_backend) != 0u)
            return 7;

        /* Missing SESSION_CONTROL must also fail before issuing syscalls. */
        if (pros_dml_native_backend_init(
                &native_backend, "/system/desktops", 0u,
                smoke_verify_executable, 0, smoke_counting_invoke, 0) !=
                PROS_DML_OK)
            return 8;
        manifest.required_features = 0u;
        if (native_ops.start(&manifest, &rejected_handle,
                             &native_backend) != PROS_DML_EFEATURE ||
            rejected_handle != 0u || smoke_native_syscall_count != 0u ||
            pros_dml_native_backend_active_count(&native_backend) != 0u)
            return 9;
        manifest.required_features = PROS_DML_FEATURE_SESSION_CONTROL_V2;

        uint64_t first_session = 0u;
        uint64_t second_session = 0u;
        uint64_t power_session = 0u;
        uint64_t timeout_session = 0u;
        uint64_t fault_session = 0u;
        uint64_t monitor_session = 0u;
        uint64_t restarted_session = 0u;
        uint32_t crashed_sessions = 0u;
        uint32_t active_sessions = 0u;
        enum pros_dml_group_session_state first_state;
        enum pros_dml_group_session_state second_state;
        enum pros_dml_group_session_state timeout_state;
        enum pros_dml_group_session_state fault_state;
        const uint32_t expected_crash_events[] = {
            PROS_DML_EVENT_SESSION_STARTING,
            PROS_DML_EVENT_SESSION_STARTED,
            PROS_DML_EVENT_SESSION_STOPPING,
            PROS_DML_EVENT_SESSION_STOP_FAILED,
            PROS_DML_EVENT_SESSION_STOPPING,
            PROS_DML_EVENT_SESSION_STOP_FAILED,
            PROS_DML_EVENT_SESSION_STOPPING,
            PROS_DML_EVENT_SESSION_STOPPED
        };
        const uint32_t expected_retry_events[] = {
            PROS_DML_EVENT_SESSION_STARTING,
            PROS_DML_EVENT_SESSION_STARTED,
            PROS_DML_EVENT_SESSION_STOPPING,
            PROS_DML_EVENT_SESSION_STOP_FAILED,
            PROS_DML_EVENT_SESSION_STOPPING,
            PROS_DML_EVENT_SESSION_STOPPED
        };
        const uint32_t expected_timeout_events[] = {
            PROS_DML_EVENT_SESSION_STARTING,
            PROS_DML_EVENT_SESSION_STARTED,
            PROS_DML_EVENT_SESSION_STOPPING,
            PROS_DML_EVENT_SESSION_STOP_FAILED,
            PROS_DML_EVENT_SESSION_STOPPING,
            PROS_DML_EVENT_SESSION_STOP_FAILED,
            PROS_DML_EVENT_SESSION_STOPPING,
            PROS_DML_EVENT_SESSION_STOPPED
        };
        const uint32_t expected_fault_events[] = {
            PROS_DML_EVENT_SESSION_STARTING,
            PROS_DML_EVENT_SESSION_STARTED,
            PROS_DML_EVENT_SESSION_STOPPING,
            PROS_DML_EVENT_SESSION_STOP_FAILED,
            PROS_DML_EVENT_SESSION_STOPPING,
            PROS_DML_EVENT_SESSION_STOPPED
        };
        const uint32_t expected_monitor_restart_events[] = {
            PROS_DML_EVENT_SESSION_STARTING,
            PROS_DML_EVENT_SESSION_STARTED,
            PROS_DML_EVENT_SESSION_CRASHED,
            PROS_DML_EVENT_SESSION_STOPPING,
            PROS_DML_EVENT_SESSION_STOPPED,
            PROS_DML_EVENT_SESSION_STARTING,
            PROS_DML_EVENT_SESSION_STARTED,
            PROS_DML_EVENT_SESSION_STOPPING,
            PROS_DML_EVENT_SESSION_STOPPED
        };

        if (pros_dml_init(&native_manager,
                           PROS_DML_FEATURE_SESSION_CONTROL_V2) != PROS_DML_OK ||
            pros_dml_register(&native_manager, &manifest) != PROS_DML_OK ||
            pros_dml_session_group_init(&native_group, &native_manager,
                                        &native_ops, &native_backend) !=
                PROS_DML_OK ||
            pros_dml_session_group_start(&native_group, "smoke",
                                         &first_session) != PROS_DML_OK ||
            pros_dml_session_group_start(&native_group, "smoke",
                                         &second_session) != PROS_DML_OK ||
            first_session == 0u || second_session == 0u ||
            first_session == second_session ||
            pros_dml_session_group_active_count(&native_group,
                                                &active_sessions) !=
                PROS_DML_OK || active_sessions != 2u ||
            pros_dml_native_backend_active_count(&native_backend) != 2u)
            return 10;

        if (pros_dml_session_group_stop(&native_group, first_session) !=
                PROS_DML_EBACKEND ||
            pros_dml_session_group_get_state(&native_group, first_session,
                                             &first_state) != PROS_DML_OK ||
            first_state != PROS_DML_GROUP_SESSION_FAILED ||
            pros_dml_native_backend_active_count(&native_backend) != 2u ||
            pros_dml_session_group_stop(&native_group, first_session) !=
                PROS_DML_ECHILD_EXITED ||
            pros_dml_session_group_get_state(&native_group, first_session,
                                             &first_state) != PROS_DML_OK ||
            first_state != PROS_DML_GROUP_SESSION_FAILED ||
            pros_dml_native_backend_active_count(&native_backend) != 2u ||
            pros_dml_session_group_stop(&native_group, first_session) !=
                PROS_DML_OK ||
            pros_dml_session_group_active_count(&native_group,
                                                &active_sessions) !=
                PROS_DML_OK || active_sessions != 1u ||
            pros_dml_native_backend_active_count(&native_backend) != 1u ||
            pros_dml_session_group_get_state(&native_group, first_session,
                                             &first_state) != PROS_DML_OK ||
            first_state != PROS_DML_GROUP_SESSION_STOPPED ||
            pros_dml_session_group_get_state(&native_group, second_session,
                                             &second_state) != PROS_DML_OK ||
            second_state != PROS_DML_GROUP_SESSION_RUNNING)
            return 11;

        if (pros_dml_session_group_stop(&native_group, second_session) !=
                PROS_DML_EBACKEND ||
            pros_dml_session_group_get_state(&native_group, second_session,
                                             &second_state) != PROS_DML_OK ||
            second_state != PROS_DML_GROUP_SESSION_FAILED ||
            pros_dml_native_backend_active_count(&native_backend) != 1u ||
            pros_dml_session_group_stop(&native_group, second_session) !=
                PROS_DML_OK ||
            pros_dml_session_group_active_count(&native_group,
                                                &active_sessions) !=
                PROS_DML_OK || active_sessions != 0u ||
            pros_dml_native_backend_active_count(&native_backend) != 0u ||
            pros_dml_session_group_get_state(&native_group, second_session,
                                             &second_state) != PROS_DML_OK ||
            second_state != PROS_DML_GROUP_SESSION_STOPPED)
            return 12;

        for (uint32_t i = 0u;
             i < sizeof(expected_crash_events) /
                    sizeof(expected_crash_events[0]); ++i) {
            if (pros_dml_session_group_event_next(&native_group,
                                                  first_session, &event) !=
                    PROS_DML_OK ||
                event.type != expected_crash_events[i] ||
                event.sequence != (uint64_t)i + 1u ||
                !same_text(event.desktop_id, "smoke"))
                return 13;
        }
        for (uint32_t i = 0u;
             i < sizeof(expected_retry_events) /
                    sizeof(expected_retry_events[0]); ++i) {
            if (pros_dml_session_group_event_next(&native_group,
                                                  second_session, &event) !=
                    PROS_DML_OK ||
                event.type != expected_retry_events[i] ||
                event.sequence != (uint64_t)i + 1u ||
                !same_text(event.desktop_id, "smoke"))
                return 14;
        }
        if (pros_dml_session_group_event_next(&native_group, first_session,
                                              &event) != PROS_DML_ENOENT ||
            pros_dml_session_group_event_next(&native_group, second_session,
                                              &event) != PROS_DML_ENOENT)
            return 15;

        /*
         * Real CPL3 cooperative power-control round-trip. The child blocks
         * on its actual receive endpoint, ACKs SUSPEND and RESUME with the
         * exact monotonically increasing nonces, remains alive throughout,
         * then exits only after the subsequent STOP/ACK.
         */
        enum pros_dml_group_power_state power_state;
        enum pros_dml_group_session_state power_session_state;
        if (pros_dml_session_group_start(&native_group, "smoke",
                                         &power_session) != PROS_DML_OK ||
            power_session == 0u ||
            pros_dml_session_group_active_count(&native_group,
                &active_sessions) != PROS_DML_OK || active_sessions != 1u ||
            pros_dml_native_backend_active_count(&native_backend) != 1u ||
            native_backend.slots[0].pid == 0u)
            return 34;
        if (pros_dml_session_group_prepare_suspend(&native_group) !=
                PROS_DML_OK ||
            (power_state = (enum pros_dml_group_power_state)
                native_group.power_state) != PROS_DML_GROUP_POWER_SUSPENDED ||
            pros_dml_session_group_active_count(&native_group,
                &active_sessions) != PROS_DML_OK || active_sessions != 1u ||
            pros_dml_session_group_get_state(&native_group, power_session,
                &power_session_state) != PROS_DML_OK ||
            power_session_state != PROS_DML_GROUP_SESSION_SUSPENDED ||
            native_backend.slots[0].cooperatively_suspended != 1u ||
            native_backend.slots[0].pid == 0u ||
            native_backend.slots[0].pending_control_command != 0u)
            return 35;
        if (pros_dml_session_group_resume(&native_group) != PROS_DML_OK ||
            (power_state = (enum pros_dml_group_power_state)
                native_group.power_state) != PROS_DML_GROUP_POWER_ACTIVE ||
            pros_dml_session_group_active_count(&native_group,
                &active_sessions) != PROS_DML_OK || active_sessions != 1u ||
            pros_dml_session_group_get_state(&native_group, power_session,
                &power_session_state) != PROS_DML_OK ||
            power_session_state != PROS_DML_GROUP_SESSION_RUNNING ||
            native_backend.slots[0].cooperatively_suspended != 0u ||
            native_backend.slots[0].last_control_nonce !=
                native_backend.slots[0].runtime_handle + 1u)
            return 36;
        if (pros_dml_session_group_stop(&native_group, power_session) !=
                PROS_DML_OK ||
            pros_dml_session_group_active_count(&native_group,
                &active_sessions) != PROS_DML_OK || active_sessions != 0u ||
            pros_dml_native_backend_active_count(&native_backend) != 0u ||
            pros_dml_session_group_get_state(&native_group, power_session,
                &power_session_state) != PROS_DML_OK ||
            power_session_state != PROS_DML_GROUP_SESSION_STOPPED)
            return 37;

        const uint32_t expected_power_events[] = {
            PROS_DML_EVENT_SESSION_STARTING,
            PROS_DML_EVENT_SESSION_STARTED,
            PROS_DML_EVENT_SESSION_STOPPING,
            PROS_DML_EVENT_SESSION_STOPPED
        };
        for (uint32_t i = 0u;
             i < sizeof(expected_power_events) /
                    sizeof(expected_power_events[0]); ++i) {
            if (pros_dml_session_group_event_next(&native_group,
                    power_session, &event) != PROS_DML_OK ||
                event.type != expected_power_events[i] ||
                event.sequence != (uint64_t)i + 9u ||
                !same_text(event.desktop_id, "smoke"))
                return (int)(330u + i);
        }
        if (pros_dml_session_group_event_next(&native_group, power_session,
                                               &event) != PROS_DML_ENOENT)
            return 334;

        /*
         * Run the real CPL3 timeout case only after both concurrent sessions
         * have been fully reaped. This isolates the blocked-child timeout
         * from multi-child scheduler contention while retaining the separate
         * two-session isolation coverage above.
         */
        if (pros_dml_session_group_start(&native_group, "smoke",
                                         &timeout_session) != PROS_DML_OK ||
            timeout_session == 0u ||
            pros_dml_session_group_active_count(&native_group,
                                                &active_sessions) !=
                PROS_DML_OK || active_sessions != 1u ||
            pros_dml_native_backend_active_count(&native_backend) != 1u ||
            native_backend.slots[0].pid == 0u)
            return 16;

        if (pros_dml_session_group_stop(&native_group, timeout_session) !=
                PROS_DML_EBACKEND ||
            pros_dml_session_group_get_state(&native_group, timeout_session,
                                             &timeout_state) != PROS_DML_OK ||
            timeout_state != PROS_DML_GROUP_SESSION_FAILED ||
            pros_dml_native_backend_active_count(&native_backend) != 1u ||
            native_backend.slots[0].pid == 0u ||
            smoke_counting_invoke(PROS_DML_SYS_PROCESS_TERMINATE,
                native_backend.slots[0].pid,
                (uint64_t)(int64_t)PROS_DML_NATIVE_EXIT_FORCED,
                0u, 0u, 0, 0) != PROSENJIT_SYSCALL_OK ||
            pros_dml_session_group_stop(&native_group, timeout_session) !=
                PROS_DML_ECHILD_EXITED ||
            pros_dml_native_backend_active_count(&native_backend) != 1u ||
            pros_dml_session_group_stop(&native_group, timeout_session) !=
                PROS_DML_OK ||
            pros_dml_session_group_active_count(&native_group,
                                                &active_sessions) !=
                PROS_DML_OK || active_sessions != 0u ||
            pros_dml_native_backend_active_count(&native_backend) != 0u ||
            pros_dml_session_group_get_state(&native_group, timeout_session,
                                             &timeout_state) != PROS_DML_OK ||
            timeout_state != PROS_DML_GROUP_SESSION_STOPPED)
            return 17;

        for (uint32_t i = 0u;
             i < sizeof(expected_timeout_events) /
                    sizeof(expected_timeout_events[0]); ++i) {
            int event_rc = pros_dml_session_group_event_next(
                &native_group, timeout_session, &event);
            if (event_rc != PROS_DML_OK)
                return (int)(180u + i);
            if (event.type != expected_timeout_events[i])
                return (int)(190u + i);
            /*
             * The group reuses the first runtime slot after the initial
             * crash/reap scenario. Runtime event sequences are monotonic for
             * the lifetime of that runtime object, so its second session
             * starts after the first session's eight drained events.
             */
            if (event.sequence != (uint64_t)i + 13u)
                return (int)(200u + i);
            if (!same_text(event.desktop_id, "smoke"))
                return (int)(210u + i);
        }
        if (pros_dml_session_group_event_next(&native_group, timeout_session,
                                              &event) != PROS_DML_ENOENT)
            return 220;

        /*
         * The fourth runtime handle deliberately faults after STOP and before
         * ACK. The kernel must turn the CPL3 page fault into a normal process
         * exit; native_stop then detects/reaps it and preserves one cleanup
         * retry, without bringing down the kernel.
         */
        if (pros_dml_session_group_start(&native_group, "smoke",
                                         &fault_session) != PROS_DML_OK ||
            fault_session == 0u ||
            pros_dml_session_group_active_count(&native_group,
                                                &active_sessions) !=
                PROS_DML_OK || active_sessions != 1u ||
            pros_dml_native_backend_active_count(&native_backend) != 1u ||
            native_backend.slots[0].pid == 0u)
            return 23;

        if (pros_dml_session_group_stop(&native_group, fault_session) !=
                PROS_DML_ECHILD_EXITED ||
            pros_dml_session_group_get_state(&native_group, fault_session,
                                             &fault_state) != PROS_DML_OK ||
            fault_state != PROS_DML_GROUP_SESSION_FAILED ||
            pros_dml_native_backend_active_count(&native_backend) != 1u ||
            native_backend.last_syscall_error !=
                PROSENJIT_PROCESS_EXIT_CPU_EXCEPTION(14u) ||
            pros_dml_session_group_stop(&native_group, fault_session) !=
                PROS_DML_OK ||
            pros_dml_session_group_active_count(&native_group,
                                                &active_sessions) !=
                PROS_DML_OK || active_sessions != 0u ||
            pros_dml_native_backend_active_count(&native_backend) != 0u ||
            pros_dml_session_group_get_state(&native_group, fault_session,
                                             &fault_state) != PROS_DML_OK ||
            fault_state != PROS_DML_GROUP_SESSION_STOPPED)
            return 24;

        for (uint32_t i = 0u;
             i < sizeof(expected_fault_events) /
                    sizeof(expected_fault_events[0]); ++i) {
            int event_rc = pros_dml_session_group_event_next(
                &native_group, fault_session, &event);
            if (event_rc != PROS_DML_OK)
                return (int)(230u + i);
            if (event.type != expected_fault_events[i])
                return (int)(240u + i);
            if (event.sequence != (uint64_t)i + 21u)
                return (int)(250u + i);
            if (!same_text(event.desktop_id, "smoke"))
                return (int)(260u + i);
        }
        if (pros_dml_session_group_event_next(&native_group, fault_session,
                                              &event) != PROS_DML_ENOENT)
            return 270;

        if (pros_dml_session_group_set_restart_policy(&native_group, 1u,
                                                       5u) != PROS_DML_OK ||
            pros_dml_session_group_start(&native_group, "smoke",
                                         &monitor_session) != PROS_DML_OK ||
            monitor_session == 0u ||
            native_backend.slots[0].pid == 0u ||
            native_backend.slots[0].control_send_handle == 0u)
            return 28;

        struct pros_dml_session_control_message monitor_stop = {
            PROS_DML_SESSION_CONTROL_MAGIC,
            PROS_DML_SESSION_CONTROL_VERSION,
            PROS_DML_SESSION_CONTROL_STOP,
            native_backend.slots[0].runtime_handle
        };
        if (smoke_counting_invoke(PROS_DML_SYS_IPC_SEND,
                native_backend.slots[0].control_send_handle,
                (uint64_t)(uintptr_t)&monitor_stop,
                (uint64_t)sizeof(monitor_stop), 0u, 0, 0) !=
            PROSENJIT_SYSCALL_OK)
            return 29;

        struct pros_dml_session_control_message unexpected_ack = {0};
        uint32_t unexpected_length = 0u;
        uint64_t wait_rc = smoke_counting_invoke_timeout(
            PROS_DML_SYS_IPC_RECEIVE_TIMEOUT,
            native_backend.slots[0].control_receive_handle,
            (uint64_t)(uintptr_t)&unexpected_ack,
            (uint64_t)sizeof(unexpected_ack),
            (uint64_t)(uintptr_t)&unexpected_length,
            500u, 0, 0);
        if (wait_rc != PROSENJIT_SYSCALL_ETIMEDOUT &&
            wait_rc != PROSENJIT_SYSCALL_EBADF &&
            wait_rc != PROSENJIT_SYSCALL_EPERM)
            return 30;
        int monitor_rc = pros_dml_session_group_monitor(
            &native_group, 100u, &crashed_sessions);
        if (monitor_rc != PROS_DML_ECHILD_EXITED || crashed_sessions != 1u ||
            pros_dml_session_group_get_state(&native_group, monitor_session,
                &fault_state) != PROS_DML_OK ||
            fault_state != PROS_DML_GROUP_SESSION_FAILED ||
            native_backend.last_syscall_error !=
                PROSENJIT_PROCESS_EXIT_CPU_EXCEPTION(14u) ||
            pros_dml_native_backend_active_count(&native_backend) != 1u ||
            pros_dml_session_group_active_count(&native_group,
                &active_sessions) != PROS_DML_OK || active_sessions != 1u)
            return 32;

        if (pros_dml_session_group_restart_failed(&native_group,
                monitor_session, 104u, &restarted_session) != PROS_DML_EAGAIN ||
            restarted_session != 0u ||
            pros_dml_session_group_restart_failed(&native_group,
                monitor_session, 105u, &restarted_session) != PROS_DML_OK ||
            restarted_session == 0u || restarted_session == monitor_session ||
            pros_dml_session_group_get_state(&native_group, monitor_session,
                &fault_state) != PROS_DML_ESTALE ||
            pros_dml_session_group_get_state(&native_group, restarted_session,
                &fault_state) != PROS_DML_OK ||
            fault_state != PROS_DML_GROUP_SESSION_RUNNING ||
            pros_dml_native_backend_active_count(&native_backend) != 1u ||
            pros_dml_session_group_stop(&native_group, restarted_session) !=
                PROS_DML_OK ||
            pros_dml_session_group_active_count(&native_group,
                &active_sessions) != PROS_DML_OK || active_sessions != 0u ||
            pros_dml_native_backend_active_count(&native_backend) != 0u)
            return 33;

        for (uint32_t i = 0u;
             i < sizeof(expected_monitor_restart_events) /
                    sizeof(expected_monitor_restart_events[0]); ++i) {
            int event_rc = pros_dml_session_group_event_next(
                &native_group, restarted_session, &event);
            if (event_rc != PROS_DML_OK)
                return (int)(280u + i);
            if (event.type != expected_monitor_restart_events[i])
                return (int)(290u + i);
            if (event.sequence != (uint64_t)i + 27u)
                return (int)(300u + i);
            if (!same_text(event.desktop_id, "smoke"))
                return (int)(310u + i);
        }
        if (pros_dml_session_group_event_next(&native_group, restarted_session,
                                              &event) != PROS_DML_ENOENT)
            return 320;
    }
    return 0;
}
