# ProsenjitOS IPC and synchronization foundation

This document records the implemented Phase 2 primitives and the remaining
production integration work. The current scheduler, channel locks and owned
object pools are single-CPU foundations; SMP safety is not claimed.

## IPC channels

The IPC layer provides a kernel-owned channel object with an eight-entry
bounded message queue. Each message is limited to 64 bytes.

- `ipc_channel_send()` enqueues a message; `ipc_channel_receive()` dequeues
  the oldest message.
- A full queue returns `PROSENJIT_IPC_EFULL`; an empty queue returns
  `PROSENJIT_IPC_EEMPTY`.
- An undersized receive buffer does not consume the queued message.
- READ authorizes receiving, WRITE authorizes sending, and TRANSFER permits
  capability copy/move operations.
- Blocking receive registers a bounded waiter, retains an object reference,
  blocks the thread, and retries the syscall after wakeup. Cancellation,
  process exit and channel revocation remove the waiter and release its pin.
- `PROSENJIT_SYS_IPC_RECEIVE_TIMEOUT` (27) shares the receive buffer ABI and
  accepts R8 = timeout milliseconds; zero polls and `UINT64_MAX` is infinite.
  Finite IPC waits use absolute PIT deadlines and return `ETIMEDOUT` without
  replaying the receive operation.

The CPL3 `PROSENJIT_SYS_IPC_CREATE` syscall (ABI 20) creates two distinct
kernel-owned channel objects and returns their handles in RAX and RDX. They
represent parent-to-child and child-to-parent queues. Creation uses a fixed
pool of 16 channel slots; finalizer-based reuse waits until handle, active
operation and waiter references have drained. Pair creation rolls back the
first endpoint if the second cannot be created.

## Spawn-time IPC bootstrap handoff

The native spawn transaction accepts two optional control-channel handles.
Before the child is made READY or published, it pins both distinct source
objects, transfers an attenuated READ handle and WRITE handle into the child,
and places the child handles in its initial RDI and RSI registers. The parent
retains its original handles.

If later ELF loading, frame preparation, queue admission or process
registration fails, spawn rollback closes the child's copied handles along
with its other resources. The process-owned spawn regression now exercises
both a forced late failure (parent handles survive and child slot is reclaimed)
and a successful spawn (child handles refer to the exact same two objects and
cannot use the opposite endpoint rights). The child is then terminated and
reaped, and the parent's endpoints are closed.

The separate CPL3 session-control test also validates STOP/ACK, child exit and
both endpoint closes. A full user-space create/transfer/send/receive/reap
round-trip using the public ABI remains a follow-up test.

## Typed EVENT objects

The native object ABI now defines `PROSENJIT_OBJECT_EVENT`. A fixed pool of
16 kernel-owned EVENT slots supports generation-tagged process handles and
finalizer-based slot reuse. EVENT handles carry READ, WRITE and TRANSFER rights.

The CPL3 ABI exposes:
- `PROSENJIT_SYS_EVENT_CREATE` (23): RDI = manual-reset flag, RSI = initial
  signaled state; RAX returns the new handle.
- `PROSENJIT_SYS_EVENT_SET` (24): RDI = EVENT handle.
- `PROSENJIT_SYS_EVENT_RESET` (25): RDI = EVENT handle.
- `PROSENJIT_SYS_EVENT_WAIT` (26): RDI = EVENT handle, RSI = timeout in
  milliseconds; zero performs a poll and `UINT64_MAX` waits indefinitely.

SET and RESET require WRITE authority; WAIT requires READ authority. All pass
through the security intent authorization path. Manual-reset SET wakes all
registered waiters and leaves the event signaled. Auto-reset SET wakes at most
one waiter and consumes the signal only after successful run-queue admission.
A blocked waiter holds an independent object reference until wake or
cancellation. Finite EVENT waits use absolute PIT deadlines and return
`ETIMEDOUT` directly through the saved USER frame. The PIT tick services
expired deadlines, and the scheduler retries an expiration after publishing a
fresh USER frame if the first attempt arrived too early. Kernel boot
self-tests cover object lifecycle, signal transitions, failed wake retention,
and timeout conversion boundaries.

### CPL3 EVENT ABI regression coverage

The boot-time CPL3 user test now exercises the public EVENT ABI end to end:
manual-reset creation with an initially signaled state, successful poll,
RESET followed by an expected zero-timeout ETIMEDOUT, SET followed by a
successful poll, and handle close. A separate auto-reset event verifies that
one successful poll consumes the initial signal and the next poll times out.
These are nonblocking ABI round-trips; they do not claim blocked multi-object
WaitAny/WaitAll semantics.

### Generic wait-registration transaction foundation

Each thread now carries a fixed-capacity, allocation-free wait-registration
descriptor (up to four object entries), a wait mode, winner/result fields and
per-entry reference-ownership metadata. Existing IPC and EVENT blocking paths
are represented as one-entry ANY registrations. Process-termination preflight
checks that this descriptor agrees with the legacy object waiter queue before
teardown; successful wake clears the descriptor only after run-queue admission.
The kernel thread self-test exercises empty, valid single-entry, inconsistent
multi-entry rejection, and reset transitions; CI also checks the lifecycle
contracts statically. This is an integration foundation, not multi-object
WaitAny/WaitAll: the
current object queues still register one thread on one object, and coordinated
multi-object enqueue/rollback remains unimplemented.

## Remaining Phase 2 work

1. Replace the thread's IPC-specific wait pointer with a generic wait
   registration that safely represents multiple waitable objects.
2. Generalize the current typed IPC/EVENT waiter metadata into a shared
   wait-registration abstraction, including cross-object ownership.
3. Implement coordinated IPC/EVENT WaitAny and WaitAll, including duplicate
   object handling and atomic registration/rollback.
4. Consolidate PIT-driven EVENT/IPC expiration into `thread_wait_timeout_tick()`. The shared worker dispatches per-thread expiration callbacks; IPC and EVENT use one overflow-safe `timer_deadline_after_ms()` conversion helper.
5. Add the Windows HANDLE wait syscall and its guest-handle translation.
6. Add full CPL3 IPC/EVENT ABI round-trip tests, timeout races, cancellation,
   teardown, and SMP validation with proper scheduler/object locking.

## Verification

The IPC foundation and typed EVENT foundation previously passed exact-head
Build/Boot and Security Architecture workflows, including ISO QEMU and native
BIOS QEMU tests. Typed EVENT waiters, direct completion, the shared deadline worker, and common
absolute-deadline conversion require exact-head Build/Boot and Security
Architecture validation; do not treat older workflow results as validation of
later commits.
