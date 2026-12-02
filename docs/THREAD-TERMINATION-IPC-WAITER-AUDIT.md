# Thread Termination: IPC Waiter Lifetime Audit

**Status:** Confirmed source-level teardown defect; remediation design required before changing the termination path.
**Audited commit:** `a21271978691db30a86ce4a3e67bac3bfb60e53f` (PR #702 head).
**Scope:** Single-CPU scheduler/IPC implementation. This audit does not claim SMP safety.

## Finding

`thread_terminate_process()` in `kernel/thread.c` currently handles a non-null `thread->wait_channel` as follows:

1. Calls `ipc_channel_cancel_waiter(channel, thread)`.
2. Discards the return value.
3. Clears `thread->wait_channel` unconditionally.
4. Continues clearing the interrupt continuation and publishes the thread as DEAD.
5. Returns success.

`ipc_channel_cancel_waiter()` in `kernel/ipc.c` can fail before removing the waiter. In particular, it returns `PROSENJIT_IPC_EINVAL` when `ipc_channel_valid()` rejects the channel or the thread argument. On that path, the channel's waiter array is not changed. Because the caller ignores the error and clears the thread's only wait-channel backlink, a channel can retain a pointer to a thread that termination has already declared DEAD.

This is a concrete error-propagation and bidirectional-registration invariant defect. It does not mean every normal cancellation leaves a stale pointer: successful cancellation removes the entry. The defect is that failure is silently converted into apparent success.

## Why the current reap preflight does not catch it

`thread_process_reapable()` rejects a process thread whose `wait_channel` is non-null and rejects a thread that is still run-queue linked. But after the termination path unconditionally clears `wait_channel`, this check cannot discover an orphaned pointer that remains only in an IPC channel's waiter array. The thread may therefore pass the later thread-side preflight despite the channel-side stale reference.

## Required invariant

For every registered IPC waiter, both directions must agree:

- The thread has `wait_channel == channel`.
- The channel waiter array contains that thread exactly once.

A thread must not be marked DEAD, unregistered, or have its stack reclaimed until the channel-side waiter entry has been removed successfully. A failed removal must remain observable and must not be rewritten as successful cancellation.

## Remediation prerequisites

Do not patch this by merely checking the cancellation return value after the run queue has already been modified. That would introduce a new partial-termination path.

Before implementing the fix:

1. Define and enforce IPC channel lifetime while waiters exist. A raw `wait_channel` pointer cannot safely be validated if the channel object may already have been released or reclaimed.
2. Add a read-only waiter-membership validation path with a defined result for absent, unique, and duplicate registrations.
3. Under the documented single-CPU/IRQ-disabled critical section, preflight all process-owned wait registrations before mutating the run queue or thread states.
4. Remove all matching channel registrations and clear each thread backlink only after successful removal.
5. Preserve the caller's prior IF state on every success and failure return.
6. Ensure an unexpected removal failure cannot leave the process reported as successfully terminated or allow the thread to be reaped.
7. Keep the current API explicitly single-CPU until scheduler/run-queue and channel waiter operations share an SMP-correct synchronization protocol.

## Required regression tests

- Successful termination removes the waiter from the channel and clears the thread backlink.
- A channel-side waiter entry remains detectable if cancellation is forced to fail; termination must not report success.
- A thread whose waiter registration is absent or duplicated is rejected during preflight without run-queue or thread-state mutation.
- A channel with invalid/released lifetime cannot be dereferenced through an unpinned raw wait-channel pointer; test the chosen lifetime mechanism.
- A failed preflight leaves all process-owned threads, run-queue links, channel waiter arrays, and IF state unchanged.
- After successful termination, process reap must not leave any channel waiter pointer to the reaped thread.
- Run the relevant IPC, thread, process teardown, warnings-as-errors, QEMU boot and security checks on the exact resulting PR head.

## Explicit non-claims

- No scheduler-aware mutex/semaphore implementation is added.
- No generic wait-queue API is claimed.
- No SMP guarantee is added.
- This document records an audited defect and its acceptance gate; it is not a code fix.

## Follow-up: channel object lifetime is not pinned by waiter registration

A second pass over `kernel/ipc.c`, `kernel/object.c`, `kernel/process.c`,
and the IPC receive syscall confirms that waiter registration currently does
not retain the channel object:

- `ipc_channel_wait()` records the raw channel pointer in
  `thread->wait_channel` and the channel's waiter array, but does not call
  `object_retain()`.
- `handle_close()` clears the handle entry and calls `object_release()`.
  When the last handle reference is released, `object_release()` changes the
  object's type to `PROS_OBJECT_NONE`.
- A process handle table is shared by its threads. A sibling thread can close
  the last channel handle while another thread is blocked in IPC receive.
- `ipc_channel_valid()` then rejects the channel because its type/refcount is
  no longer live. The blocked thread still has a raw `wait_channel` pointer,
  and termination's cancellation attempt can fail before removing the channel
  waiter entry.

This establishes a concrete reachable lifetime sequence at the current object
model level; it is not merely a hypothetical corrupted-refcount case. The
current channel objects used by boot self-tests are statically allocated, and
user-space channel creation/destruction is documented as future work, so this
audit does not claim a demonstrated use-after-free of dynamically reclaimed
channel memory. It does establish premature logical object death and a stale
waiter registration.

### Revised remediation gate

A future runtime change must add a waiter-held object reference (or an
equivalent explicit channel pin) acquired before publishing the waiter and
released exactly once after successful wake/cancel removal. It must also define
the storage-lifetime/destructor contract before dynamically allocated channel
objects are introduced. The pin/release path must be covered for normal wake,
explicit cancellation, process termination, duplicate/absent waiter entries,
and failed registration rollback. Existing manually constructed test waiters
must be converted to a registration path that establishes the same ownership
invariant; they must not bypass pin accounting.

The single-CPU limitation remains. This follow-up does not implement a runtime
fix or claim SMP-safe reference counting.
