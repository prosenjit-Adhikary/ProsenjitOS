# DML Session Control ABI v1

## Purpose

The native DML backend must not use force termination as its normal desktop
logout path. Each launched process receives a private, capability-scoped
control channel pair. The session manager sends STOP on one endpoint and
receives ACK on the other; the child performs application shutdown before
acknowledging and exiting.

## Spawn contract

A native desktop manifest must explicitly include
PROS_DML_FEATURE_SESSION_CONTROL_V1 in required_features. The native backend
rejects a manifest that does not opt in before issuing any syscall. This
prevents legacy or non-cooperative entrypoints from being launched under a
false graceful-shutdown guarantee.

PROSENJIT_PROCESS_SPAWN_ABI_VERSION_V2 appends two parent-owned IPC handles
to the v1 path-spawn request:

- **control_to_child_handle**: parent sends STOP; child receives.
- **control_from_child_handle**: child sends ACK; parent receives.

The kernel validates both handles as distinct IPC objects, checks READ/WRITE
authority and transfer authority, copies only READ rights for the child's
receive endpoint and only WRITE rights for its send endpoint, and publishes
the child's initial user frame only after both transfers succeed. The child
entry receives its local receive handle in RDI and its local send handle in
RSI. A partial transfer is rolled back with the child handle table.

IPC_CREATE (syscall 20) creates the two independent queues. RAX returns the
parent send endpoint and RDX returns the parent receive endpoint. The queues
are deliberately separate: the sender cannot consume its own STOP message
while polling for the child's ACK.

## Message format

The message is exactly 16 bytes, little-endian:

| Field | Size | STOP | ACK |
|---|---:|---:|---:|
| magic | 32 bits | **0x444D4C43** | **0x444D4C43** |
| version | 16 bits | **1** | **1** |
| command | 16 bits | **1** | **2** |
| nonce | 64 bits | session runtime handle | exact echo |

A child must reject malformed messages and must echo the nonce unchanged.
The capability handles provide authorization; the nonce binds the ACK to the
specific DML runtime instance and prevents an unrelated/stale ACK from
satisfying the stop operation.

## Shutdown sequence

1. DML calls IPC_SEND on the parent send endpoint with STOP.
2. DML polls IPC_TRY_RECEIVE on the parent receive endpoint.
3. If no ACK is queued, DML calls SCHED_YIELD so the child can run.
4. The child event loop calls pros_dml_session_control_poll(); on STOP it
   invokes the application shutdown callback and sends ACK.
5. The child exits after ACK. DML polls PROCESS_WAIT with cooperative yield
   until the process is reaped.
6. DML closes both parent endpoints. A failed close or timeout retains the
   backend owner slot so stop can be retried.

The native backend defaults to graceful-only operation. Force termination is
available only when explicitly enabled in backend initialization, and is used
only after graceful STOP/ACK timeout. Invalid ACKs, transport errors, or
unreaped children never release the runtime slot.

## Application integration

Include user/desktop/dml_session_control.h. Save RDI and RSI at process
entry as the receive and send handles, zero-initialize
struct pros_dml_session_control_state, and call
pros_dml_session_control_poll() from the application's event loop. Return
value 0 means no STOP is pending; 1 means shutdown callback and ACK completed;
negative values mean protocol, callback, or syscall failure. After return 1,
the application should finish its normal exit path.

The helper retains state across retries: if the shutdown callback succeeds but
ACK transmission fails, it retries ACK without running shutdown twice. A
callback that reports failure must be safe to retry if it partially cleaned up.

## Validation scope

Host tests cover endpoint separation, v2 spawn request contents, STOP/ACK
nonce matching, delayed ACK, callback retry, ACK-send retry, graceful reap,
timeout retention, and explicitly opted-in force fallback. Kernel QEMU coverage
must additionally prove v2 capability transfer, CPL3 STOP/ACK, child exit,
parent reap, and final endpoint close on the exact tested head.

This ABI is a foundation for the DML session manager. Every production desktop
entrypoint must integrate the polling helper (or an equivalent event-loop
adapter) before graceful logout can be claimed complete for that desktop.


## Session lifecycle events

The DML runtime also exposes a bounded, per-runtime lifecycle event queue.
Each event carries the runtime instance cookie, monotonic event sequence,
session generation, desktop ID, event type, and status. The event types are
SESSION_STARTING, SESSION_STARTED, SESSION_START_FAILED, SESSION_STOPPING,
SESSION_STOPPED, and SESSION_STOP_FAILED.

The queue has 16 fixed slots and never overwrites an unread event. A start or
stop reserves the two events it may emit before changing manager state or
calling a backend. If there is insufficient queue capacity, the operation
returns ENOSPC without starting or stopping a process. Consumers drain events
with pros_dml_runtime_event_next(); an empty queue returns ENOENT. A runtime
reinitialization gets a new monotonic instance cookie, so events from an old
runtime storage lifetime cannot be confused with events from its replacement.
Host regression coverage reuses the same storage address and verifies that the
new cookie differs.
