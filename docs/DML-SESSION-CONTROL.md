# DML Session Control ABI v2

## Purpose

Each native DML child receives a private, capability-scoped pair of IPC
endpoints. The parent can request cooperative SUSPEND or RESUME while keeping
the process and its handle ownership alive, and uses STOP/ACK for graceful
shutdown. These are application/event-loop lifecycle requests: they do not
stop kernel threads, perform ACPI sleep, or replace platform power management.

## Manifest and spawn contract

A native desktop manifest must include
`PROS_DML_FEATURE_SESSION_CONTROL_V2` in `required_features`. The native
backend rejects V1-only or feature-less manifests before issuing a kernel
spawn syscall. This prevents a legacy entrypoint from being launched under a
false v2 suspend/resume guarantee.

`PROSENJIT_PROCESS_SPAWN_ABI_VERSION_V2` appends two parent-owned IPC handles
to the v1 path-spawn request:

- `control_to_child_handle`: parent sends commands; child receives.
- `control_from_child_handle`: child sends ACKs; parent receives.

The kernel validates both handles as distinct IPC objects, checks READ/WRITE
and transfer authority, gives the child only the required endpoint rights,
and publishes the initial CPL3 frame only after both transfers succeed. The
child entry receives its local receive handle in RDI and its local send handle
in RSI. A partial transfer is rolled back with the child handle table.

IPC_CREATE (syscall 20) creates two independent queues. RAX returns the parent
send endpoint and RDX the parent receive endpoint. The separate queues ensure
the parent cannot consume its own command while polling for the child's ACK.

## Message format

Every message is exactly 16 bytes, little-endian:

| Field | Size | Contract |
|---|---:|---|
| magic | 32 bits | `0x444D4C43` |
| version | 16 bits | `2` |
| command | 16 bits | STOP=1, ACK=2, SUSPEND=3, RESUME=4 |
| nonce | 64 bits | Monotonically increasing per child; ACK echoes the exact request nonce |

The first parent command uses the runtime handle as its nonce. Each
acknowledged command advances the sequence; the next command uses the next
nonce. A timed-out or failed command retains its command and nonce for retry.
The parent never issues a different lifecycle command while a previous
command is pending. The child rejects malformed, replayed, or out-of-order
messages and acknowledges the exact nonce only after its callback succeeds.

The endpoint capabilities authorize the peer relationship. The nonce binds
each ACK to one command and prevents an old or unrelated ACK from satisfying
a later transition.

## Child integration

Include `user/desktop/dml_session_control.h`. Save RDI and RSI at process
entry as the receive and send handles, zero-initialize
`struct pros_dml_session_control_state`, and call
`pros_dml_session_control_poll_ex()` from the application's event loop with
shutdown, suspend, and resume callbacks.

Return values are:

- `0`: no command available.
- `1`: STOP was acknowledged; finish the normal exit path.
- `2`: SUSPEND or RESUME was acknowledged; keep running the event loop.
- Negative: malformed protocol, callback failure, or syscall failure.

The helper retains pending state across event-loop polls. If a lifecycle
callback succeeds but ACK transmission fails, it retries ACK without
repeating the callback. If a callback fails, its transition remains retryable;
callbacks must make partial work safe to retry. The legacy STOP-only wrappers
remain available, but a native v2 manifest opts into the full protocol.

## Parent, runtime, and group behavior

The native backend sends SUSPEND/RESUME on the parent send endpoint and polls
the receive endpoint for a matching ACK. An ACK timeout returns a retryable
status while retaining the exact request nonce. STOP first resolves any
pending power-control command, then sends STOP with the next nonce, waits for
ACK and child exit, and closes both parent endpoints. Unacknowledged children,
invalid ACKs, transport errors, and failed handle closes retain the backend
owner slot for retry.

The DML runtime suspends active dependency processes in reverse dependency
order (consumers before dependencies) and resumes in forward order
(dependencies before consumers). Failed transitions remain in SUSPENDING or
RESUMING with process handles retained. A session group with both cooperative
callbacks keeps live process/session handles while suspended. A backend that
does not provide both callbacks follows the earlier stop-all suspend fallback;
partial callback pairs are rejected at initialization.

This is cooperative application/session control only. No platform ACPI/UEFI
power-state transition or hardware suspend/resume callback is connected by
this ABI.

## Shutdown sequence

1. Parent sends STOP with the next per-child nonce.
2. Parent polls IPC_TRY_RECEIVE; on EAGAIN it yields so the child can run.
3. Child event loop invokes the application shutdown callback, then sends ACK.
4. Child exits after ACK. Parent waits for process exit and reaps it.
5. Parent closes both endpoint handles. Failed cleanup remains owned and
   retryable.

The native backend defaults to graceful-only operation. Force termination is
available only when explicitly enabled during backend initialization, and
only after graceful STOP/ACK timeout. It is not used for SUSPEND or RESUME.

## Lifecycle events

The runtime exposes a bounded, per-runtime lifecycle event queue. Each event
carries the runtime instance cookie, monotonically increasing event sequence,
session generation, desktop ID, event type, and status. The queue has 16
fixed slots and does not overwrite unread events. Start/stop operations reserve
their potential events before changing manager state or calling a backend.
Consumers drain events with `pros_dml_runtime_event_next()`; an empty queue
returns ENOENT. Runtime reinitialization receives a new instance cookie so
events from an earlier storage lifetime cannot be mistaken for current ones.

## Validation scope and production limits

Host tests cover endpoint separation, v2 spawn request contents, legacy
manifest rejection, STOP/SUSPEND/RESUME command validation, nonce sequencing,
delayed ACK and retry, callback retry, graceful reap, timeout retention, and
explicitly opted-in force fallback. The CPL3 QEMU smoke path validates v2
capability transfer and STOP/ACK, child exit, parent reap, and endpoint cleanup.
The host tests validate parent-side SUSPEND/RESUME with a mock transport; they
do not yet prove SUSPEND/RESUME across a real CPL3 child on QEMU.

Every production desktop entrypoint must call the polling helper (or an
equivalent adapter) before graceful logout can be claimed for that desktop.
The runtime service loop is callable userspace library code and is not yet a
boot-launched supervisor daemon. When its `should_continue` predicate ends
the loop, `pros_dml_service_run()` calls `pros_dml_service_stop_all()`:
children are stopped/reaped and their endpoint capabilities are closed. This
is intentionally different from an explicit `pros_dml_service_suspend()`,
which may leave cooperative children alive and resumable. Stop-all visits
slots in reverse order, attempts every slot even after one failure, and
returns the first failure while preserving the remaining retryable ownership.

This ABI does not provide the missing authenticated production package trust
root, kernel-enforced session namespace, AP scheduler, remote TLB shootdown,
or platform power-management integration.
