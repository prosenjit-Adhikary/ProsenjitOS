# Thread Termination: IPC Waiter Lifetime Audit

**Status:** Source-level cancellation error-propagation gap; current static channel ownership prevents last-handle invalidation, while waiter pins provide an explicit future lifetime contract.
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

This is a source-level error-propagation and bidirectional-registration invariant gap. It does not establish that ordinary IPC handle closure currently invalidates a channel: `object_init()` starts the object at refcount 1, `handle_alloc()` adds a handle reference, and `handle_close()` releases only that handle reference. Current static IPC channels have no destroy path that releases the initial owner reference. Therefore, closing the final handle normally leaves refcount 1 and the channel type remains `PROS_OBJECT_IPC`. The ignored cancellation result is still unsafe if the channel is invalid for another reason or the waiter queue/backlink invariant is already inconsistent, but this audit does not claim that last-handle close alone is a reachable trigger.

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

## Follow-up: channel owner reference and waiter pin contract

The object reference-count implementation was rechecked against the complete
channel initialization and handle-close path:

- `ipc_channel_init()` calls `object_init()`, which establishes an initial
  owner reference of 1.
- `handle_alloc()` retains one additional reference for each handle.
- `handle_close()` releases the handle reference only.
- There is currently no `ipc_channel_destroy()` or other channel-owner
  release path for the statically owned IPC channels.

Consequently, closing the final process handle normally reduces the reference
count to the initial owner reference (1), not zero. The object remains
`PROS_OBJECT_IPC`; the earlier hypothesis that last-handle close by itself
makes `ipc_channel_valid()` reject the channel was incorrect. No current
dynamic use-after-free or ordinary last-handle logical-death sequence is
claimed.

A waiter-held reference is still a useful explicit ownership rule for future
channel destruction: if/when a channel owner releases its reference, every
published waiter must keep the object alive until its registration is removed.
The new pin must be acquired before publishing the waiter and released exactly
once after successful wake/cancel removal. Dynamic channel storage must also
remain allocated until the final owner/handle/waiter reference is released;
the current reference count does not itself free channel memory.

The runtime fix should therefore be understood as establishing waiter ownership
and hardening error paths, not as fixing a demonstrated final-handle-close bug
in the current static-channel implementation. Regression tests should verify
reference balance, final-handle closure while a waiter remains, duplicate or
absent queue membership, cancellation failure without partial termination,
and wake/cancel release exactly once.

The single-CPU limitation remains. This does not claim SMP-safe reference
counting or a dynamic channel allocator/destructor.

## Additional call-site audit: scheduler fatal-frame cleanup and test bypasses

The repository-wide call-site search found a second production cleanup path:
`thread_schedule_interrupt()` handles an invalid interrupt frame by calling
`ipc_channel_cancel_waiter()`, ignoring its result, clearing
`prev->wait_channel`, and marking the thread DEAD. The same failure mode
therefore exists outside `thread_terminate_process()`. Both paths must use
the same checked cancellation/preflight contract; fixing only process exit
would leave the scheduler fatal-frame path inconsistent.

The normal wake paths are also part of the eventual pin accounting:
`ipc_channel_send()` and `ipc_channel_wake_one()` remove a waiter only after
`thread_wake()` succeeds. Once waiter-held references are introduced, each
successful removal must release exactly one pin. A failed `thread_wake()`
must leave both the queue entry and pin intact for the later scheduler retry.

The current boot regression in `kernel/kernel.c` manually fabricates
`ipc_exit_thread.wait_channel` and `ipc_exit_channel.waiters[0]` rather than
using the registration API. It therefore bypasses any future pin acquisition.
That test must explicitly acquire the equivalent test pin or be refactored to
exercise a dedicated registration helper; otherwise a correct release path
could underflow the object's base reference and the test would not validate
the production lifecycle. The normal `ipc_wait_test` does use
`ipc_channel_wait()` and is a suitable place to assert retain/release balance.

### Expanded fix checklist

1. Introduce one waiter-registration path that acquires the channel pin before
   publishing either side of the registration and rolls it back on failure.
2. Add a read-only exact-membership validator: the thread backlink must match
   the channel and exactly one queue slot must contain the thread.
3. Preflight every affected process waiter before changing runqueue, thread,
   process, or object state. Preserve the incoming IF state across the complete
   preflight/commit sequence under the documented single-CPU model.
4. Make cancellation remove one unique entry, clear the backlink only as part
   of the successful transition, and release exactly one pin.
5. Make both successful wake paths release one pin only after queue removal;
   failed wake keeps the registration and pin.
6. Route process termination and fatal interrupt-frame cleanup through the
   checked contract. On an unresolvable invariant failure, fail closed: do not
   erase the backlink or make the thread reapable.
7. Update the synthetic process-exit regression so it obeys pin accounting;
   add tests for last-handle close while blocked, unique/missing/duplicate
   membership, cancellation failure with no partial process mutation, wake
   success/failure, and exact reference balance.

No runtime changes are included in this audit update.

## Runtime hardening implementation checkpoint (PR #704)

The follow-up implementation adds the following checked ownership behavior:

- `ipc_channel_wait()` retains the channel object before publishing the waiter and rolls the reference back if blocking fails.
- Successful send/wake removal releases exactly one waiter pin after `thread_wake()` clears the backlink.
- Cancellation requires one unique queue entry and a matching backlink; duplicate/absent/mismatched registrations are not silently consumed.
- Process termination preflights every process-owned waiter before runqueue/thread mutation. `process_exit()` performs this preflight before CR3/current-process changes and preserves the caller's IF state through the single-CPU transaction.
- Invalid interrupt-frame cleanup marks a thread DEAD only after successful waiter cancellation; failure leaves the waiter registration and pin intact.
- Boot self-tests cover final-handle close while a waiter pin is present, duplicate membership, reference balance, and non-destructive process-exit preflight failure.

This is reference-accounting and failure-path hardening. Since current channels retain their initial owner reference and have no destroy API, the final-handle test does not demonstrate a currently reachable logical-death bug. The pin prepares the ownership contract for a future channel-owner release/destructor path. Dynamic storage reclamation and SMP-safe reference accounting remain out of scope.
