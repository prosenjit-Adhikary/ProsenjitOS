# ProsenjitOS IPC foundation

The current IPC layer provides a kernel-owned message/channel object with a
bounded, non-blocking ring buffer.

## Channel object

The IPC channel is a first-class kernel object of type PROS_OBJECT_IPC.
Each channel has eight message slots, and each message is limited to 64 bytes.

- ipc_channel_send() enqueues one message.
- ipc_channel_receive() dequeues the oldest message.
- PROSENJIT_IPC_EFULL reports a full queue.
- PROSENJIT_IPC_EEMPTY reports an empty queue.
- A receive with an undersized buffer does not consume the queued message.

## Capability model

An IPC channel can already use the existing capability-handle system.

- READ authorizes receiving.
- WRITE authorizes sending.
- DUPLICATE allows attenuated capability duplication.
- TRANSFER allows the existing copy/move capability-transfer primitives.

The current kernel API is exposed to CPL3 through capability-mediated send/receive syscalls. The syscall layer validates user ranges before copying data and checks READ/WRITE authority through the security intent pipeline. Blocking receive, scheduler handoff/wakeup, channel locking, and fault-recoverable user-copy are implemented for the current single-CPU design.

The CPL3 `PROSENJIT_SYS_IPC_CREATE` syscall (ABI number 20) now creates two distinct kernel-owned unidirectional channel objects and returns their capability handles in RAX and RDX. The first endpoint is intended for parent-to-child traffic and the second for child-to-parent traffic. Creation is restricted to the current running CPL3 process. The implementation currently draws from a fixed pool of 16 kernel-owned channel slots; finalizer-based reclamation makes a slot reusable only after all handle, in-flight operation, and waiter references have drained. This is bounded allocation, not a dynamic allocator. Pair creation rolls back the first handle if creation of the second endpoint fails.

The kernel's CPL3 session-control regression currently reports STOP/ACK, child exit, and closure of both endpoints as passed. This is a narrower tested lifecycle path; it does not establish that PROCESS_SPAWN atomically transfers IPC_CREATE endpoint capabilities into an arbitrary child. Spawn-time bootstrap-handle transfer and a dedicated create/transfer/send/receive/reap regression remain open. The syscall's existence must not be mistaken for complete session IPC.

## Next IPC milestones

1. Add user-space IPC channel creation and lifecycle ownership.
2. Add broader multi-process endpoint-transfer integration tests and production lifecycle handling.
3. Continue hardening SMP/process-lifecycle interactions around IPC.


## Blocking foundation

The kernel now has a bounded receiver wait queue. A receiver can associate its
thread with a channel and enter `PROS_THREAD_BLOCKED`; a later send wakes one
waiting receiver and returns it to the scheduler run queue. The CPL3 receive syscall now uses an internal block sentinel, switches to a runnable
thread through the interrupt-frame scheduler path, and retries the receive syscall
when a receiver is woken. Until an idle thread exists, receive refuses to block if
there is no runnable successor.


## Concurrency protection

Channel queue indices, message count, and receiver wait-list mutations are protected
by a small atomic lock. The current send and explicit wake paths call `thread_wake()`
while holding the channel lock; this means scheduler/run-queue mutation occurs inside
the channel critical section. Lock ordering and the saved interrupt-frame publication
protocol are not proven safe for SMP. Treat this as a single-CPU foundation, not as
an SMP-safe IPC implementation.
User-buffer copying still depends on the existing address-range validation and does not
yet provide a fault-safe copy-from/to-user primitive.


## Validated user-copy layer

IPC syscall payloads now pass through shared `copy_from_user` and `copy_to_user`
helpers. Each helper validates the complete user range and required permissions before
performing the copy, and IPC queue locks are not held during user-memory access.
This reduces duplicated raw user-pointer dereferences. It is not yet fault-recoverable:
a concurrent unmap or page fault after validation still requires a page-fault fixup path.


## Fault-recoverable user copy

The shared user-copy layer now uses a small assembly backend with a page-fault fixup
address. While a copy is active, a kernel page fault redirects the saved RIP to the
copy's recovery path, which returns an error instead of halting the kernel. A regression
probe exercises an intentionally unmapped kernel-mode source address. The design is
currently single-copy-at-a-time and should be extended with per-CPU fault state before
SMP support.


CI verification target: build workflow must execute both ISO and native BIOS QEMU boot tests for this milestone.

## Scheduler eligibility and no-successor handling

A queued thread whose owner becomes blocked or quarantined is retired from the
runnable queue as `PROS_THREAD_BLOCKED`, not misclassified as dead. The interrupt
scheduler also checks the currently interrupted thread before returning its saved
frame: it must not resume a thread whose process is no longer scheduler-eligible.
Because a dedicated idle thread is not implemented yet, this exceptional no-successor
case parks in an interruptible halt loop with `current_thread` detached; a later
interrupt can dispatch a newly runnable thread without overwriting the blocked
thread's saved interrupt frame. This is a single-CPU fallback, not a substitute for
a proper idle thread and synchronized wakeup semantics.


## In-flight operation lifetime pins

The native capability handle layer now exposes an atomic acquire operation that validates slot, generation, rights, object type and object state while incrementing the object's reference count under the same lock. IPC_SEND and IPC_RECEIVE acquire this operation reference after authorization and release it on every completed/error path. A concurrent handle close therefore invalidates the token but cannot reclaim the IPC object while an operation is using its pointer.

A successful IPC waiter registration takes a separate object reference before publishing the channel pointer in the waiter array. The waiter reference is released exactly when the waiter is removed by send/wake, thread cancellation, or channel revocation. IPC_RECEIVE drops its temporary syscall pin before returning the internal block result; the waiter reference protects the channel while the thread is suspended. The scheduler retry reacquires the process handle and a fresh operation pin.

This is an object-lifetime improvement, not a complete dynamic channel owner/finalizer implementation. User-space IPC_CREATE, spawn-time capability handoff, finalizer-safe channel storage reclamation, and SMP-wide scheduler/IPC locking remain unimplemented and must not be inferred from this change.


## Deferred owner finalization and process-handle pinning

The native process API now exposes `process_acquire_handle()`, which enforces the process capability policy and delegates to the atomic handle-table acquire. `process_handle_type()` and `process_revoke_handle()` also take temporary strong references before reading or operating on an object; they do not dereference a raw table entry after a separate validation step.

IPC_SEND/RECEIVE use this process-level operation pin after security authorization. RECEIVE holds the temporary pin until `ipc_channel_wait()` has published its own waiter reference, then drops it before returning INTERNAL_BLOCK. Wake, cancellation and revoke remove the waiter and release that waiter-owned reference.

Owner teardown now has a two-stage API: `object_release_owner_deferred()` detaches the finalizer event under the object lock without running it, and `object_finalize_dispatch()` invokes it later. `ipc_channel_destroy()` uses this while holding the channel lock, clears channel state, releases the channel lock, and only then dispatches the finalizer. A regression finalizer re-enters `ipc_channel_count()` to prove that callback dispatch does not occur under the channel lock.

This closes the raw handle-operation lifetime and channel-lock/finalizer ordering gaps. It does not provide a dynamic IPC channel allocator, IPC_CREATE syscall, spawn-time bootstrap-handle transfer, graceful STOP/ACK protocol, or SMP-wide scheduler/IPC synchronization.


## Current Phase 2 gaps (verified against the syscall and object headers)

- Typed EVENT objects and event wait/signal/reset integration are not present yet. The native object type enum currently exposes IPC but no EVENT object.
- Coordinated IPC+EVENT wait registration, production WaitAny/WaitAll, and timeout/deadline scheduling are not implemented.
- A Windows HANDLE wait syscall is not present in the shared syscall ABI.
- The current channel pool and scheduler/channel synchronization remain single-CPU constrained. SMP validation is not complete.
- IPC_CREATE is present, and the CPL3 STOP/ACK + child-exit + both-endpoint-close regression is present. Atomic spawn-time bootstrap-handle transfer and a dedicated end-to-end create/transfer/send/receive/reap regression remain open.
