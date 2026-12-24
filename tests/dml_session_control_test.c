#include "dml_session_control.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition, code) do { \
    if (!(condition)) { \
        (void)fprintf(stderr, "FAIL line %d: %s\\n", __LINE__, #condition); \
        return (code); \
    } \
} while (0)

struct control_mock {
    uint32_t message_available;
    uint32_t malformed;
    uint32_t send_failures;
    uint32_t send_result_override_enabled;
    uint64_t send_result_override;
    uint32_t receive_calls;
    uint32_t send_calls;
    uint32_t received_size_override_enabled;
    uint32_t received_size_override;
    uint32_t receive_result_override_enabled;
    uint64_t receive_result_override;
    struct pros_dml_session_control_message message;
    struct pros_dml_session_control_message ack;
};

struct shutdown_mock {
    uint32_t calls;
    uint32_t failures;
};

struct power_mock {
    uint32_t suspend_calls;
    uint32_t resume_calls;
    uint32_t suspend_failures;
    uint32_t resume_failures;
};

static uint64_t mock_invoke(uint64_t number, uint64_t arg1, uint64_t arg2,
                            uint64_t arg3, uint64_t arg4, void *opaque)
{
    struct control_mock *mock = opaque;
    if (!mock)
        return PROSENJIT_SYSCALL_EBADF;
    if (number == PROS_DML_SYS_IPC_TRY_RECEIVE) {
        if (arg1 != 0x10001u)
            return PROSENJIT_SYSCALL_EBADF;
        ++mock->receive_calls;
        if (!mock->message_available)
            return PROS_DML_SYSCALL_EAGAIN;
        if (arg2 == 0u || arg3 < sizeof(mock->message) || arg4 == 0u)
            return PROSENJIT_SYSCALL_EINVAL;
        *(struct pros_dml_session_control_message *)(uintptr_t)arg2 =
            mock->message;
        *(uint32_t *)(uintptr_t)arg4 =
            mock->received_size_override_enabled ?
                mock->received_size_override :
                (uint32_t)sizeof(mock->message);
        mock->message_available = 0u;
        if (mock->receive_result_override_enabled)
            return mock->receive_result_override;
        return sizeof(mock->message);
    }
    if (number == PROS_DML_SYS_IPC_SEND) {
        if (arg1 != 0x10002u)
            return PROSENJIT_SYSCALL_EBADF;
        ++mock->send_calls;
        if (arg2 == 0u || arg3 != sizeof(mock->ack))
            return PROSENJIT_SYSCALL_EINVAL;
        mock->ack =
            *(const struct pros_dml_session_control_message *)(uintptr_t)arg2;
        if (mock->send_failures != 0u) {
            --mock->send_failures;
            return PROSENJIT_SYSCALL_EBUSY;
        }
        if (mock->send_result_override_enabled)
            return mock->send_result_override;
        return PROSENJIT_SYSCALL_OK;
    }
    return PROSENJIT_SYSCALL_ENOSYS;
}

static int shutdown_callback(void *opaque)
{
    struct shutdown_mock *mock = opaque;
    if (!mock)
        return -1;
    ++mock->calls;
    if (mock->failures != 0u) {
        --mock->failures;
        return -1;
    }
    return 0;
}

static int suspend_callback(void *opaque)
{
    struct power_mock *mock = opaque;
    if (!mock)
        return -1;
    ++mock->suspend_calls;
    if (mock->suspend_failures != 0u) {
        --mock->suspend_failures;
        return -1;
    }
    return 0;
}

static int resume_callback(void *opaque)
{
    struct power_mock *mock = opaque;
    if (!mock)
        return -1;
    ++mock->resume_calls;
    if (mock->resume_failures != 0u) {
        --mock->resume_failures;
        return -1;
    }
    return 0;
}

static void mock_set_command(struct control_mock *mock, uint16_t command,
                             uint64_t nonce)
{
    mock->message = (struct pros_dml_session_control_message){
        PROS_DML_SESSION_CONTROL_MAGIC,
        PROS_DML_SESSION_CONTROL_VERSION,
        command,
        nonce
    };
    mock->message_available = 1u;
}

static void mock_set_stop(struct control_mock *mock, uint64_t nonce)
{
    mock->message = (struct pros_dml_session_control_message){
        PROS_DML_SESSION_CONTROL_MAGIC,
        PROS_DML_SESSION_CONTROL_VERSION,
        PROS_DML_SESSION_CONTROL_STOP,
        nonce
    };
    if (mock->malformed)
        mock->message.magic++;
    mock->message_available = 1u;
}

int main(void)
{
    struct control_mock transport = {0};
    struct shutdown_mock shutdown = {0};
    struct pros_dml_session_control_state state = {0};

    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == 0, 1);
    CHECK(shutdown.calls == 0u && transport.send_calls == 0u, 1);

    mock_set_stop(&transport, 0xABCDEFu);
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == 1, 2);
    CHECK(shutdown.calls == 1u && transport.send_calls == 1u, 2);
    CHECK(transport.ack.command == PROS_DML_SESSION_CONTROL_ACK &&
          transport.ack.nonce == 0xABCDEFu, 2);
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == 1, 2);
    CHECK(shutdown.calls == 1u && transport.send_calls == 1u, 2);

    transport = (struct control_mock){0};
    shutdown = (struct shutdown_mock){0};
    state = (struct pros_dml_session_control_state){0};
    transport.send_failures = 1u;
    mock_set_stop(&transport, 0x123456u);
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == -4, 3);
    CHECK(state.shutdown_complete == 1u && state.pending_nonce == 0x123456u &&
          shutdown.calls == 1u, 3);
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == 1, 3);
    CHECK(shutdown.calls == 1u && transport.send_calls == 2u, 3);

    /* A nonzero positive IPC_SEND result is not an acknowledged delivery. */
    transport = (struct control_mock){0};
    shutdown = (struct shutdown_mock){0};
    state = (struct pros_dml_session_control_state){0};
    transport.send_result_override_enabled = 1u;
    transport.send_result_override = sizeof(struct pros_dml_session_control_message);
    mock_set_stop(&transport, 0x778899u);
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == -4, 31);
    CHECK(state.shutdown_complete == 1u && state.ack_sent == 0u &&
          state.pending_nonce == 0x778899u && shutdown.calls == 1u, 31);
    transport.send_result_override_enabled = 0u;
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == 1, 31);
    CHECK(state.ack_sent == 1u && shutdown.calls == 1u &&
          transport.send_calls == 2u, 31);

    transport = (struct control_mock){0};
    shutdown = (struct shutdown_mock){0};
    state = (struct pros_dml_session_control_state){0};
    shutdown.failures = 1u;
    mock_set_stop(&transport, 0x987654u);
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == -3, 4);
    CHECK(state.pending_nonce == 0x987654u && shutdown.calls == 1u &&
          transport.send_calls == 0u, 4);
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == 1, 4);
    CHECK(shutdown.calls == 2u && transport.send_calls == 1u, 4);

    transport = (struct control_mock){0};
    shutdown = (struct shutdown_mock){0};
    state = (struct pros_dml_session_control_state){0};
    transport.malformed = 1u;
    mock_set_stop(&transport, 0x111u);
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == -2, 5);
    CHECK(shutdown.calls == 0u && transport.send_calls == 0u, 5);

    /* A STOP with a zero nonce is never accepted or acknowledged. */
    transport = (struct control_mock){0};
    shutdown = (struct shutdown_mock){0};
    state = (struct pros_dml_session_control_state){0};
    mock_set_stop(&transport, 0u);
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == -2, 6);
    CHECK(shutdown.calls == 0u && transport.send_calls == 0u &&
          state.pending_nonce == 0u, 6);

    /* Version and command mismatches are rejected before shutdown begins. */
    transport = (struct control_mock){0};
    shutdown = (struct shutdown_mock){0};
    state = (struct pros_dml_session_control_state){0};
    mock_set_stop(&transport, 0x222u);
    ++transport.message.version;
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == -2, 7);
    CHECK(shutdown.calls == 0u && transport.send_calls == 0u, 7);

    transport = (struct control_mock){0};
    shutdown = (struct shutdown_mock){0};
    state = (struct pros_dml_session_control_state){0};
    mock_set_stop(&transport, 0x333u);
    transport.message.command = PROS_DML_SESSION_CONTROL_ACK;
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == -2, 8);
    CHECK(shutdown.calls == 0u && transport.send_calls == 0u, 8);

    /*
     * The syscall return value and the independently copied-out byte count
     * are both authoritative. A short/long receive must not run shutdown or
     * emit an ACK, even when the mock has copied a syntactically valid STOP.
     */
    transport = (struct control_mock){0};
    shutdown = (struct shutdown_mock){0};
    state = (struct pros_dml_session_control_state){0};
    mock_set_stop(&transport, 0x5151u);
    transport.receive_result_override_enabled = 1u;
    transport.receive_result_override =
        sizeof(struct pros_dml_session_control_message) - 1u;
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == -2, 11);
    CHECK(shutdown.calls == 0u && transport.send_calls == 0u &&
          state.pending_nonce == 0u, 11);

    transport = (struct control_mock){0};
    shutdown = (struct shutdown_mock){0};
    state = (struct pros_dml_session_control_state){0};
    mock_set_stop(&transport, 0x5252u);
    transport.received_size_override_enabled = 1u;
    transport.received_size_override =
        (uint32_t)sizeof(struct pros_dml_session_control_message) - 1u;
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == -2, 12);
    CHECK(shutdown.calls == 0u && transport.send_calls == 0u &&
          state.pending_nonce == 0u, 12);

    transport = (struct control_mock){0};
    shutdown = (struct shutdown_mock){0};
    state = (struct pros_dml_session_control_state){0};
    mock_set_stop(&transport, 0x5353u);
    transport.receive_result_override_enabled = 1u;
    transport.receive_result_override =
        sizeof(struct pros_dml_session_control_message) + 1u;
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == -2, 14);
    CHECK(shutdown.calls == 0u && transport.send_calls == 0u &&
          state.pending_nonce == 0u, 14);

    transport = (struct control_mock){0};
    shutdown = (struct shutdown_mock){0};
    state = (struct pros_dml_session_control_state){0};
    mock_set_stop(&transport, 0x5454u);
    transport.received_size_override_enabled = 1u;
    transport.received_size_override =
        (uint32_t)sizeof(struct pros_dml_session_control_message) + 1u;
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == -2, 15);
    CHECK(shutdown.calls == 0u && transport.send_calls == 0u &&
          state.pending_nonce == 0u, 15);

    transport = (struct control_mock){0};
    shutdown = (struct shutdown_mock){0};
    state = (struct pros_dml_session_control_state){0};
    mock_set_stop(&transport, 0x5555u);
    transport.receive_result_override_enabled = 1u;
    transport.receive_result_override = PROSENJIT_SYSCALL_EBADF;
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == -2, 16);
    CHECK(shutdown.calls == 0u && transport.send_calls == 0u &&
          state.pending_nonce == 0u, 16);

    /* Invalid or aliased endpoint capabilities are rejected before IPC. */
    transport = (struct control_mock){0};
    shutdown = (struct shutdown_mock){0};
    state = (struct pros_dml_session_control_state){0};
    CHECK(pros_dml_session_control_poll_with_transport(
        0u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == -1, 13);
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10001u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == -1, 13);
    CHECK(transport.receive_calls == 0u && transport.send_calls == 0u &&
          shutdown.calls == 0u, 13);

    /* Corrupt local protocol state must fail closed without transport calls. */
    transport = (struct control_mock){0};
    shutdown = (struct shutdown_mock){0};
    state = (struct pros_dml_session_control_state){0};
    state.reserved[0] = 1u;
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == -1, 9);
    CHECK(transport.receive_calls == 0u && transport.send_calls == 0u &&
          shutdown.calls == 0u, 9);

    state = (struct pros_dml_session_control_state){0};
    state.ack_sent = 1u;
    state.shutdown_complete = 0u;
    state.pending_nonce = 0x444u;
    CHECK(pros_dml_session_control_poll_with_transport(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        mock_invoke, &transport) == -1, 10);
    CHECK(transport.receive_calls == 0u && transport.send_calls == 0u &&
          shutdown.calls == 0u, 10);


    /* Cooperative SUSPEND is idempotent across an ACK-delivery retry. */
    transport = (struct control_mock){0};
    shutdown = (struct shutdown_mock){0};
    state = (struct pros_dml_session_control_state){0};
    struct power_mock power = {0};
    transport.send_failures = 1u;
    mock_set_command(&transport, PROS_DML_SESSION_CONTROL_SUSPEND, 0x6001u);
    CHECK(pros_dml_session_control_poll_with_transport_ex(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        suspend_callback, &power, resume_callback, &power,
        mock_invoke, &transport) == -4, 32);
    CHECK(power.suspend_calls == 1u && state.suspended == 1u &&
          state.pending_command == PROS_DML_SESSION_CONTROL_SUSPEND &&
          state.pending_nonce == 0x6001u && state.ack_sent == 0u, 32);
    CHECK(pros_dml_session_control_poll_with_transport_ex(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        suspend_callback, &power, resume_callback, &power,
        mock_invoke, &transport) == 2, 32);
    CHECK(power.suspend_calls == 1u && transport.send_calls == 2u &&
          state.suspended == 1u && state.pending_nonce == 0u &&
          state.pending_command == 0u && state.ack_sent == 0u &&
          transport.ack.nonce == 0x6001u, 32);

    /* RESUME consumes a strictly newer nonce and restores the callback state. */
    mock_set_command(&transport, PROS_DML_SESSION_CONTROL_RESUME, 0x6002u);
    CHECK(pros_dml_session_control_poll_with_transport_ex(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        suspend_callback, &power, resume_callback, &power,
        mock_invoke, &transport) == 2, 33);
    CHECK(power.resume_calls == 1u && state.suspended == 0u &&
          state.last_nonce == 0x6002u &&
          transport.ack.nonce == 0x6002u, 33);

    /* Callback failure is retryable and does not send an early ACK. */
    transport = (struct control_mock){0};
    shutdown = (struct shutdown_mock){0};
    state = (struct pros_dml_session_control_state){0};
    power = (struct power_mock){0};
    power.suspend_failures = 1u;
    mock_set_command(&transport, PROS_DML_SESSION_CONTROL_SUSPEND, 0x7001u);
    CHECK(pros_dml_session_control_poll_with_transport_ex(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        suspend_callback, &power, resume_callback, &power,
        mock_invoke, &transport) == -6, 34);
    CHECK(power.suspend_calls == 1u && state.suspended == 0u &&
          state.pending_nonce == 0x7001u && transport.send_calls == 0u, 34);
    CHECK(pros_dml_session_control_poll_with_transport_ex(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        suspend_callback, &power, resume_callback, &power,
        mock_invoke, &transport) == 2, 34);
    CHECK(power.suspend_calls == 2u && state.suspended == 1u &&
          transport.send_calls == 1u, 34);

    /* Replayed and out-of-order nonces are rejected before callbacks. */
    mock_set_command(&transport, PROS_DML_SESSION_CONTROL_RESUME, 0x7001u);
    CHECK(pros_dml_session_control_poll_with_transport_ex(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        suspend_callback, &power, resume_callback, &power,
        mock_invoke, &transport) == -2, 35);
    CHECK(power.resume_calls == 0u && transport.send_calls == 1u, 35);

    /* STOP remains terminal even if the app was cooperatively suspended. */
    transport = (struct control_mock){0};
    shutdown = (struct shutdown_mock){0};
    state = (struct pros_dml_session_control_state){0};
    state.suspended = 1u;
    state.last_nonce = 0x8001u;
    mock_set_command(&transport, PROS_DML_SESSION_CONTROL_STOP, 0x8002u);
    CHECK(pros_dml_session_control_poll_with_transport_ex(
        0x10001u, 0x10002u, &state, shutdown_callback, &shutdown,
        suspend_callback, &power, resume_callback, &power,
        mock_invoke, &transport) == 1, 36);
    CHECK(shutdown.calls == 1u && state.shutdown_complete == 1u &&
          state.suspended == 1u && state.ack_sent == 1u &&
          transport.ack.nonce == 0x8002u, 36);

    (void)puts("DML session control protocol tests passed");
    return 0;
}
