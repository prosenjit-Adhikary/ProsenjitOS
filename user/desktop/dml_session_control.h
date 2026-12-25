#ifndef PROSENJIT_USER_DML_SESSION_CONTROL_H
#define PROSENJIT_USER_DML_SESSION_CONTROL_H

#include <stdint.h>
#include "dml_native_abi.h"

#define PROS_DML_SESSION_CONTROL_MAGIC 0x444D4C43u
#define PROS_DML_SESSION_CONTROL_VERSION 2u
#define PROS_DML_SESSION_CONTROL_STOP 1u
#define PROS_DML_SESSION_CONTROL_ACK 2u
#define PROS_DML_SESSION_CONTROL_SUSPEND 3u
#define PROS_DML_SESSION_CONTROL_RESUME 4u

struct pros_dml_session_control_message {
    uint32_t magic;
    uint16_t version;
    uint16_t command;
    uint64_t nonce;
};

/*
 * State is caller-owned, zero-initialized, and retained across event-loop
 * polls. A pending command and nonce survive callback/ACK failures so a
 * retry never repeats a completed transition callback. last_nonce rejects
 * replayed or out-of-order commands. STOP is terminal; SUSPEND/RESUME are
 * cooperative application lifecycle transitions, not kernel thread stops.
 */
struct pros_dml_session_control_state {
    uint64_t pending_nonce;
    uint64_t last_nonce;
    uint16_t pending_command;
    uint8_t suspended;
    uint8_t shutdown_complete;
    uint8_t ack_sent;
    uint8_t reserved[3];
};

typedef uint64_t (*pros_dml_session_control_invoke_fn)(
    uint64_t number, uint64_t arg1, uint64_t arg2,
    uint64_t arg3, uint64_t arg4, void *context);

typedef int (*pros_dml_session_shutdown_fn)(void *context);
typedef int (*pros_dml_session_suspend_fn)(void *context);
typedef int (*pros_dml_session_resume_fn)(void *context);

/*
 * Returns:
 *   0 = no command available
 *   1 = STOP was acknowledged (terminal)
 *   2 = SUSPEND or RESUME was acknowledged (continue event loop)
 *  <0 = malformed protocol or syscall/callback failure
 */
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
    void *invoke_context);

/* Backward-compatible STOP-only transport API. */
int pros_dml_session_control_poll_with_transport(
    uint64_t control_receive_handle,
    uint64_t control_send_handle,
    struct pros_dml_session_control_state *state,
    pros_dml_session_shutdown_fn shutdown_callback,
    void *shutdown_context,
    pros_dml_session_control_invoke_fn invoke,
    void *invoke_context);

/* Native CPL3 STOP-only wrapper. */
int pros_dml_session_control_poll(
    uint64_t control_receive_handle,
    uint64_t control_send_handle,
    struct pros_dml_session_control_state *state,
    pros_dml_session_shutdown_fn shutdown_callback,
    void *shutdown_context);

/*
 * Native CPL3 cooperative power-control wrapper. On an empty nonblocking
 * poll it yields so the parent can run and deliver the next command.
 */
int pros_dml_session_control_poll_ex(
    uint64_t control_receive_handle,
    uint64_t control_send_handle,
    struct pros_dml_session_control_state *state,
    pros_dml_session_shutdown_fn shutdown_callback,
    void *shutdown_context,
    pros_dml_session_suspend_fn suspend_callback,
    void *suspend_context,
    pros_dml_session_resume_fn resume_callback,
    void *resume_context);

#endif
