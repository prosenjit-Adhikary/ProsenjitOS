#include "dml_session_control.h"

_Static_assert(sizeof(struct pros_dml_session_control_message) == 16u,
               "DML session-control wire format must remain 16 bytes");
_Static_assert(sizeof(struct pros_dml_session_control_state) == 16u,
               "DML session-control retry state ABI changed");

static int syscall_error(uint64_t value)
{
    return (value & (1ULL << 63)) != 0u;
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

int pros_dml_session_control_poll_with_transport(
    uint64_t control_receive_handle,
    uint64_t control_send_handle,
    struct pros_dml_session_control_state *state,
    pros_dml_session_shutdown_fn shutdown_callback,
    void *shutdown_context,
    pros_dml_session_control_invoke_fn invoke,
    void *invoke_context)
{
    struct pros_dml_session_control_message message = {0};
    uint64_t result;

    if (control_receive_handle == 0u || control_send_handle == 0u ||
        control_receive_handle == control_send_handle ||
        !state || !shutdown_callback || !invoke ||
        state->shutdown_complete > 1u || state->ack_sent > 1u ||
        ((state->shutdown_complete != 0u || state->ack_sent != 0u) &&
         state->pending_nonce == 0u) ||
        (state->ack_sent != 0u && state->shutdown_complete == 0u))
        return -1;
    for (uint32_t i = 0u; i < sizeof(state->reserved); ++i)
        if (state->reserved[i] != 0u)
            return -1;
    if (state->ack_sent)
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
            message.command != PROS_DML_SESSION_CONTROL_STOP ||
            message.nonce == 0u)
            return -2;
        state->pending_nonce = message.nonce;
    }

    if (!state->shutdown_complete) {
        if (shutdown_callback(shutdown_context) != 0)
            return -3;
        state->shutdown_complete = 1u;
    }

    message.magic = PROS_DML_SESSION_CONTROL_MAGIC;
    message.version = PROS_DML_SESSION_CONTROL_VERSION;
    message.command = PROS_DML_SESSION_CONTROL_ACK;
    message.nonce = state->pending_nonce;
    result = invoke(PROS_DML_SYS_IPC_SEND, control_send_handle,
        (uint64_t)(uintptr_t)&message, (uint64_t)sizeof(message), 0u,
        invoke_context);
    /*
     * IPC_SEND is a status-returning syscall: only the documented zero
     * success value confirms delivery. Do not treat an unexpected positive
     * byte/count result as an ACK accepted by the kernel.
     */
    if (syscall_error(result) || result != PROSENJIT_SYSCALL_OK)
        return -4;
    state->ack_sent = 1u;
    return 1;
}

int pros_dml_session_control_poll(
    uint64_t control_receive_handle,
    uint64_t control_send_handle,
    struct pros_dml_session_control_state *state,
    pros_dml_session_shutdown_fn shutdown_callback,
    void *shutdown_context)
{
    int rc = pros_dml_session_control_poll_with_transport(
        control_receive_handle, control_send_handle, state,
        shutdown_callback, shutdown_context,
        native_session_invoke, 0);
    if (rc != 0)
        return rc;

    /*
     * The native convenience wrapper is intended for cooperative event loops.
     * Yield after an empty nonblocking poll so a parent can run and deliver
     * STOP; the transport-injected host API remains strictly nonblocking.
     */
    uint64_t yield_result = native_session_invoke(
        PROS_DML_SYS_SCHED_YIELD, 0u, 0u, 0u, 0u, 0);
    if (yield_result != PROSENJIT_SYSCALL_OK &&
        yield_result != PROS_DML_SYSCALL_INTERNAL_BLOCK)
        return -5;
    return 0;
}
