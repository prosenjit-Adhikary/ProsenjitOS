#include "dml_session_control.h"

_Static_assert(sizeof(struct pros_dml_session_control_message) == 16u,
               "DML session-control wire format must remain 16 bytes");
_Static_assert(sizeof(struct pros_dml_session_control_state) == 24u,
               "DML session-control retry state ABI changed");

static int syscall_error(uint64_t value)
{
    return (value & (1ULL << 63)) != 0u;
}

static int command_valid(uint16_t command)
{
    return command == PROS_DML_SESSION_CONTROL_STOP ||
           command == PROS_DML_SESSION_CONTROL_SUSPEND ||
           command == PROS_DML_SESSION_CONTROL_RESUME;
}

static uint64_t native_session_invoke(uint64_t number, uint64_t arg1,
                                      uint64_t arg2, uint64_t arg3,
                                      uint64_t arg4, void *context)
{
    register uint64_t rax __asm__("rax") = number;
    register uint64_t rdi __asm__("rdi") = arg1;
    register uint64_t rsi __asm__("rsi") = arg2;
    register uint64_t rdx __asm__("rdx") = arg3;
    register uint64_t rcx __asm__("rcx") = arg4;
    (void)context;
    __asm__ volatile ("int $0x80"
                      : "+a"(rax), "+d"(rdx), "+c"(rcx)
                      : "D"(rdi), "S"(rsi)
                      : "r8", "r9", "r10", "r11", "memory", "cc");
    return rax;
}

int pros_dml_session_control_poll_with_transport_ex(
    uint64_t control_receive_handle,
    uint64_t control_send_handle,
    struct pros_dml_session_control_state *state,
    pros_dml_session_shutdown_fn shutdown_callback,
    void *shutdown_context,
    pros_dml_session_suspend_fn suspend_callback,
    void *suspend_context,
    pros_dml_session_resume_fn resume_callback,
    void *resume_context,
    pros_dml_session_control_invoke_fn invoke,
    void *invoke_context)
{
    struct pros_dml_session_control_message message = {0};
    uint64_t result;

    if (control_receive_handle == 0u || control_send_handle == 0u ||
        control_receive_handle == control_send_handle ||
        !state || !shutdown_callback || !invoke ||
        state->suspended > 1u || state->shutdown_complete > 1u ||
        state->ack_sent > 1u ||
        (state->pending_command != 0u &&
         !command_valid(state->pending_command)) ||
        ((state->pending_nonce == 0u) !=
         (state->pending_command == 0u)) ||
        (state->pending_nonce != 0u &&
         state->last_nonce != state->pending_nonce) ||
        (state->ack_sent != 0u && state->pending_nonce == 0u) ||
        (state->shutdown_complete != 0u &&
         state->pending_command != PROS_DML_SESSION_CONTROL_STOP))
        return -1;
    for (uint32_t i = 0u; i < sizeof(state->reserved); ++i)
        if (state->reserved[i] != 0u)
            return -1;

    if (state->pending_command == PROS_DML_SESSION_CONTROL_STOP &&
        state->shutdown_complete != 0u && state->ack_sent != 0u)
        return 1;

    if (state->pending_nonce == 0u) {
        uint32_t received = 0u;
        result = invoke(PROS_DML_SYS_IPC_TRY_RECEIVE,
            control_receive_handle, (uint64_t)(uintptr_t)&message,
            (uint64_t)sizeof(message), (uint64_t)(uintptr_t)&received,
            invoke_context);
        if (result == PROS_DML_SYSCALL_EAGAIN)
            return 0;
        if (syscall_error(result) || result != sizeof(message) ||
            received != sizeof(message) ||
            message.magic != PROS_DML_SESSION_CONTROL_MAGIC ||
            message.version != PROS_DML_SESSION_CONTROL_VERSION ||
            !command_valid(message.command) || message.nonce == 0u ||
            message.nonce <= state->last_nonce)
            return -2;
        state->pending_nonce = message.nonce;
        state->last_nonce = message.nonce;
        state->pending_command = message.command;
    }

    if (state->ack_sent == 0u) {
        if (state->pending_command == PROS_DML_SESSION_CONTROL_STOP) {
            if (state->shutdown_complete == 0u) {
                if (shutdown_callback(shutdown_context) != 0)
                    return -3;
                state->shutdown_complete = 1u;
            }
        } else if (state->pending_command ==
                   PROS_DML_SESSION_CONTROL_SUSPEND) {
            if (state->suspended == 0u) {
                if (!suspend_callback ||
                    suspend_callback(suspend_context) != 0)
                    return -6;
                state->suspended = 1u;
            }
        } else if (state->pending_command ==
                   PROS_DML_SESSION_CONTROL_RESUME) {
            if (state->suspended != 0u) {
                if (!resume_callback ||
                    resume_callback(resume_context) != 0)
                    return -6;
                state->suspended = 0u;
            }
        } else {
            return -2;
        }
    }

    message.magic = PROS_DML_SESSION_CONTROL_MAGIC;
    message.version = PROS_DML_SESSION_CONTROL_VERSION;
    message.command = PROS_DML_SESSION_CONTROL_ACK;
    message.nonce = state->pending_nonce;
    result = invoke(PROS_DML_SYS_IPC_SEND, control_send_handle,
        (uint64_t)(uintptr_t)&message, (uint64_t)sizeof(message), 0u,
        invoke_context);
    /* IPC_SEND is a status-returning syscall: only zero confirms delivery. */
    if (syscall_error(result) || result != PROSENJIT_SYSCALL_OK)
        return -4;

    if (state->pending_command == PROS_DML_SESSION_CONTROL_STOP) {
        state->ack_sent = 1u;
        return 1;
    }

    state->pending_nonce = 0u;
    state->pending_command = 0u;
    state->ack_sent = 0u;
    return 2;
}

int pros_dml_session_control_poll_with_transport(
    uint64_t control_receive_handle,
    uint64_t control_send_handle,
    struct pros_dml_session_control_state *state,
    pros_dml_session_shutdown_fn shutdown_callback,
    void *shutdown_context,
    pros_dml_session_control_invoke_fn invoke,
    void *invoke_context)
{
    return pros_dml_session_control_poll_with_transport_ex(
        control_receive_handle, control_send_handle, state,
        shutdown_callback, shutdown_context, 0, 0, 0, 0,
        invoke, invoke_context);
}

static int native_poll_common(
    uint64_t control_receive_handle,
    uint64_t control_send_handle,
    struct pros_dml_session_control_state *state,
    pros_dml_session_shutdown_fn shutdown_callback,
    void *shutdown_context,
    pros_dml_session_suspend_fn suspend_callback,
    void *suspend_context,
    pros_dml_session_resume_fn resume_callback,
    void *resume_context,
    int allow_power)
{
    int rc = pros_dml_session_control_poll_with_transport_ex(
        control_receive_handle, control_send_handle, state,
        shutdown_callback, shutdown_context,
        allow_power ? suspend_callback : 0,
        allow_power ? suspend_context : 0,
        allow_power ? resume_callback : 0,
        allow_power ? resume_context : 0,
        native_session_invoke, 0);
    if (rc != 0)
        return rc;

    /* Yield after an empty nonblocking poll so the parent can run. */
    uint64_t yield_result = native_session_invoke(
        PROS_DML_SYS_SCHED_YIELD, 0u, 0u, 0u, 0u, 0);
    if (yield_result != PROSENJIT_SYSCALL_OK &&
        yield_result != PROS_DML_SYSCALL_INTERNAL_BLOCK)
        return -5;
    return 0;
}

int pros_dml_session_control_poll(
    uint64_t control_receive_handle,
    uint64_t control_send_handle,
    struct pros_dml_session_control_state *state,
    pros_dml_session_shutdown_fn shutdown_callback,
    void *shutdown_context)
{
    return native_poll_common(control_receive_handle, control_send_handle,
        state, shutdown_callback, shutdown_context, 0, 0, 0, 0, 0);
}

int pros_dml_session_control_poll_ex(
    uint64_t control_receive_handle,
    uint64_t control_send_handle,
    struct pros_dml_session_control_state *state,
    pros_dml_session_shutdown_fn shutdown_callback,
    void *shutdown_context,
    pros_dml_session_suspend_fn suspend_callback,
    void *suspend_context,
    pros_dml_session_resume_fn resume_callback,
    void *resume_context)
{
    if (!suspend_callback || !resume_callback)
        return -1;
    return native_poll_common(control_receive_handle, control_send_handle,
        state, shutdown_callback, shutdown_context,
        suspend_callback, suspend_context, resume_callback, resume_context, 1);
}
