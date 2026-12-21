#ifndef PROSENJIT_USER_DML_SESSION_CONTROL_H
#define PROSENJIT_USER_DML_SESSION_CONTROL_H

#include <stdint.h>
#include "dml_native_abi.h"

#define PROS_DML_SESSION_CONTROL_MAGIC 0x444D4C43u
#define PROS_DML_SESSION_CONTROL_VERSION 1u
#define PROS_DML_SESSION_CONTROL_STOP 1u
#define PROS_DML_SESSION_CONTROL_ACK 2u

struct pros_dml_session_control_message {
    uint32_t magic;
    uint16_t version;
    uint16_t command;
    uint64_t nonce;
};

struct pros_dml_session_control_state {
    uint64_t pending_nonce;
    uint8_t shutdown_complete;
    uint8_t ack_sent;
    uint8_t reserved[6];
};

typedef uint64_t (*pros_dml_session_control_invoke_fn)(
    uint64_t number, uint64_t arg1, uint64_t arg2,
    uint64_t arg3, uint64_t arg4, void *context);

typedef int (*pros_dml_session_shutdown_fn)(void *context);

/*
 * Call from the desktop application's event loop with its receive endpoint
 * (RDI at process entry) and send endpoint (RSI at process entry). Returns 0
 * when no STOP is pending, 1 after shutdown and ACK, and a
 * negative value on malformed protocol or syscall/callback failure.
 *
 * State must be zero-initialized and retained across calls. If ACK delivery
 * fails after the callback succeeds, a retry resends ACK without rerunning
 * the shutdown callback. The callback itself must be safe to retry if it
 * reports failure after partial cleanup.
 */
int pros_dml_session_control_poll_with_transport(
    uint64_t control_receive_handle,
    uint64_t control_send_handle,
    struct pros_dml_session_control_state *state,
    pros_dml_session_shutdown_fn shutdown_callback,
    void *shutdown_context,
    pros_dml_session_control_invoke_fn invoke,
    void *invoke_context);

/*
 * Native CPL3 wrapper using INT 0x80. When no STOP is queued it cooperatively
 * invokes SCHED_YIELD before returning 0, so a polling event loop does not
 * starve the parent that must deliver the control message.
 */
int pros_dml_session_control_poll(
    uint64_t control_receive_handle,
    uint64_t control_send_handle,
    struct pros_dml_session_control_state *state,
    pros_dml_session_shutdown_fn shutdown_callback,
    void *shutdown_context);

#endif
