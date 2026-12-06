# Windows HANDLE Waitability — Scheduler/Locking Design Audit

Date: 2026-12-06  
Scope: PR #767, branch `phase2/windows-waitability-contract-20261205`

## Current implementation status

The generic typed scheduler wait-registration API and the first production EVENT waiter backend are now present on this branch. This is an incremental kernel implementation, **not** completion of Windows HANDLE waitability. The guest syscall/Win32 wait ABI, timeout scheduling, wait-any/all, and CPL3 end-to-end behavior remain absent.

## Implemented on the branch

- `thread_block_with_ops()` and `thread_register_wait()` accept trusted typed wait-owner operations; existing IPC entry points remain compatibility wrappers.
- `object_event_wait_block()` checks signal state, retains the event object, installs an EVENT wait registration, and publishes the waiter while holding the same global object lock.
- Event objects have a bounded waiter array. Event state, waiter membership, object references, and revocation are serialized by the existing object lock; no second per-event lock is introduced.
- `object_event_set()` wakes all eligible manual-reset waiters or at most one auto-reset waiter. Auto-reset signals are assigned to a waiter, not accumulated.
- A per-waiter `wake_pending` bit preserves an already-committed wake if run-queue enqueue fails or a manual-reset event is reset before retry.
- Cancellation, termination, and revocation detach waiter registrations and release the registration-held object reference. A pending auto-reset signal is handed to the next waiter if its selected waiter is cancelled before wake completion.
- Event callbacks use the trusted owner-locked wake primitive while the object lock is held. Finalizer dispatch remains outside the object lock.
- Deterministic source-level self-tests were added for auto-reset cancellation handoff, enqueue-failure retry after reset, and revocation wake/detach.

## Locking and lifetime contract

1. The global object lock protects event state, event waiter membership, object reference counts, and revocation. The event backend must not acquire a second event queue lock.
2. The blocking registration path retains the event object and publishes the typed waiter before releasing that lock. This closes the condition-check/register lost-wakeup window.
3. The trusted owner-locked wake path is used only after the event queue proves exact membership. Ordinary `thread_wake()` continues to validate through the registered owner callback.
4. Cancellation removes exactly one waiter and releases exactly one registration reference. Wake completion removes the queue entry only after successful scheduler enqueue; a failed enqueue leaves the waiter and pending completion state intact.
5. Finalizers are dispatched only after releasing the object lock.
6. This implementation remains **UP-only**. Local interrupt exclusion plus the existing global object spinlock does not establish complete SMP safety for scheduler/run-queue or process/thread registries.

## Remaining implementation gates

1. Validate the production EVENT queue and scheduler wake path with the final exact-head build/QEMU suite; no CI has yet been run for these new commits.
2. Add monotonic timeout queue integration and prove exactly-once races between timeout, signal, cancellation, termination, and revocation.
3. Implement atomic wait-any and wait-all; wait-all must not partially consume auto-reset events.
4. Add guest syscall ABI, bounded usercopy, handle rights enforcement, Win32 wait result and LastError mapping.
5. Add CPL3 end-to-end tests and repeated stress for wake/enqueue failures, waiter cancellation, object close/revocation, and multiple waiters.
6. Redesign or explicitly gate scheduler/run-queue and registries for SMP.
7. Run the single final CI pass requested for PR #767 only after the implementation/hardening gates above are complete. Native BIOS QEMU and physical hardware validation remain separate checks.

## Event semantics enforced by implementation intent

- Manual-reset: one set marks all current waiters wake-pending and remains signaled until reset. A reset does not revoke wakeups already assigned to existing waiters.
- Auto-reset: one set assigns at most one signal to one waiter; if no waiter exists, one Boolean signal remains pending for a future wait. Repeated sets do not accumulate permits.
- Revocation: all registered waiters are made eligible for wake so their retry can observe the revoked object; registrations retain object lifetime until detached.
- Enqueue failure: waiter membership and pending completion remain recoverable; no auto-reset signal is consumed twice.

