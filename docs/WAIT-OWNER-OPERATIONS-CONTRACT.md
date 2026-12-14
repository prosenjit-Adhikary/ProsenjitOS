# Per-link wait-owner operations contract

Status: generic per-link coordinator primitives and tests are implemented; production multi-owner dispatch is not enabled.
Date: 2026-12-07
Applies to: PR #767

## 1. Why a per-link contract is required

The current production EVENT and IPC backends each support one primary wait owner
per blocked thread. Their queues store generation-bound
`pros_wait_registration_link` pointers and retain the corresponding object or
channel reference until the owner queue detaches the link.

The current callback tuple is still thread-wide:
`wait_kind / wait_channel / wait_ops`. In particular:

- EVENT validation requires `thread->wait_kind == EVENT` and
  `thread->wait_channel == event`.
- IPC validation requires `thread->wait_kind == IPC` and
  `thread->wait_channel == channel`.
- The legacy registration-link attach helper leaves `ops == NULL`; the new
  trusted `attach_link_with_ops()` API can bind a table to an additional link,
  but does not publish that link into an owner queue or change the thread-wide
  primary callback tuple.
- Existing EVENT/IPC retry and cancellation callbacks acquire their own owner
  locks. They cannot be called from a path that already holds that same lock.

Consequently, adding a second queue link by calling the existing attach helper
would create bookkeeping, not a safely dispatchable multi-owner wait.

## 2. Required immutable link binding

Before a link can be published to an owner queue, it must bind all of:

- registration pointer and wait generation;
- owner pointer and typed owner kind;
- pointer to a static, trusted owner-operations table;
- link lifecycle state (unpublished, published, detaching, detached);
- ownership proof that one strong owner reference and one registration-link
  reference have been acquired.

The operations-table pointer must be selected by trusted kernel code, never
copied from user memory or inferred by casting the opaque owner pointer.
After publication, the binding is immutable until the owner confirms detach.
A stale generation, unknown kind, NULL operation, or mismatched owner must
fail closed without changing queue membership or reference counts.

The current registration link now has an optional `ops` pointer and the
kernel header exposes `pros_wait_registration_attach_with_ops()` and the
thread API exposes `thread_wait_registration_attach_link_with_ops()`. The latter
performs the existing blocked-registration/pin-count checks before binding a
complete kind-matched table to an additional registration slot. Structural
consistency checks reject a table whose declared kind does not match the link.
The legacy attach path leaves `ops == NULL` for existing single-owner users.

This is deliberately only the first binding layer: either attach_with_ops()
API does not retain the owner object and does not publish the link into an
EVENT/IPC queue.
The backend must acquire the strong owner reference before attaching, publish
the exact returned link under its owner lock, and unwind both operations on
failure. Queue detach must complete before registration_detach() and owner
reference release. Production EVENT/IPC paths still use their legacy
thread-wide callbacks; they have not been switched to per-link dispatch.

## 3. Operations and lock-context contract

The eventual interface must separate owner-locked primitives from
self-locking entry points. Names below describe required semantics, not
existing exported functions.

| Operation | Required contract |
|---|---|
| retain | Called before publication; acquires exactly one strong owner reference or leaves state unchanged |
| publish_locked | Caller holds this owner's lock; validates the condition and inserts this exact link once |
| validate_locked | Caller holds this owner's lock; verifies owner identity, generation, link state and exact queue membership |
| claim_locked | Caller holds this owner's lock; claims the generation-bound coordinator result; SIGNALED records this link's original registration index |
| claim_locked | Caller holds this owner's lock; asks the shared coordinator to claim the immutable terminal result |
| detach_locked | Caller holds this owner's lock; removes this exact queue entry once; it does not release the owner reference |
| retry | Self-locking wrapper for ordinary thread context; acquires only its own owner lock and invokes the locked primitive |
| preflight_cancel | Self-locking, read-only check; must not mutate queue, completion, or references |
| cancel_locked | Caller holds this owner's lock and has already won (or is retrying) the coordinator's CANCELLED result; detaches only this link |
| release | Drops only a successfully acquired reference after queue detach and after the owner lock is released; never runs while another owner lock is held |

No callback may acquire a second owner lock. No coordinator cleanup path may
hold the coordinator lock while calling an operation that acquires an owner
lock. The only permitted nested order is:

`one owner lock -> coordinator lock -> release coordinator lock`.

Callbacks invoked while an owner lock is held must be explicitly named
`*_locked` and must never reacquire that owner lock.

## 4. Publication and lifetime protocol

For a wait with N owner links:

1. Initialize a fresh generation and coordinator in ARMING.
2. Validate each object and acquire its strong reference before queue
   publication.
3. Under one owner lock at a time, bind and publish exactly one link.
4. Count a publication only after the owner queue contains the exact link and
   both reference obligations are established.
5. If any step fails, abort ARMING and detach only links that were actually
   published. Release uncommitted references exactly once.
6. After all links are published, transition to PENDING and recheck every
   owner's readiness under one owner lock at a time. A signal observed during
   ARMING must not be lost.
7. Only a PENDING coordinator may accept a terminal signal, timeout,
   cancellation, termination, or revocation claim.
8. Once one outcome wins, preserve it and its original input index through
   scheduler enqueue failures and retries.
9. Drain every published link using the two-phase coordinator snapshot protocol.
   Never hold two owner locks simultaneously.
10. Retire the registration only after all links are detached and all owner and
    temporary references are accounted for.

A failed detach is not permission to clear metadata, mark the thread DEAD, or
reclaim owner storage. Preserve the registration and fail closed.

## 5. EVENT semantics

- Manual-reset state remains signaled independently of whether a particular
  waiter wins completion.
- An auto-reset signal may be consumed only by the registration that wins the
  shared terminal claim.
- If timeout/cancel/revoke wins first, the event signal must remain available
  or be handed to the next eligible waiter according to the event's existing
  semantics.
- A run-queue enqueue failure after a signal wins must retain the same link,
  result, and reference ownership for retry; it must not consume the signal a
  second time.
- WaitAll cannot use the current signal bitmap as an acquisition algorithm.
  Auto-reset objects need an all-or-none reservation/rollback protocol before
  any signal is consumed.

## 6. IPC semantics

- IPC queue membership remains protected by the channel lock.
- A message becoming available may claim a wait, but the message itself must
  remain in the channel until the receiving operation consumes it according to
  the IPC contract.
- Revocation and cancellation detach only after the shared coordinator has
  selected the corresponding terminal result.
- A channel reference remains pinned until its exact registration link is
  detached.

## 7. Required tests before enabling multi-owner dispatch

Add tests distinct from the existing standalone lifecycle and completion tests:

- two links with different owner kinds and different operation tables;
- reject wrong operation table, wrong owner, stale generation and duplicate
  publication without reference changes;
- signal during ARMING followed by successful final publication/recheck;
- partial publication failure and exact unwind of published/unpublished links;
- EVENT signal versus timeout/cancel/revoke with auto-reset preservation;
- IPC message wake versus cancellation/revocation;
- two-owner and maximum-owner drain in varied order;
- duplicate detach and detach failure leave all remaining links/reference counts
  intact;
- scheduler enqueue failure preserves the exact terminal outcome and winner;
- lock-order stress proving no coordinator-to-owner inversion and no two-owner
  lock nesting;
- WaitAll reservation rollback leaves every auto-reset event unconsumed.

Run the host race/lifecycle suites and exact-head warnings-as-errors,
Security Architecture, ISO QEMU and Native BIOS QEMU workflows after code
integration. These CI checks do not replace CPL3 and physical hardware tests.

## 8. Explicit non-claims

This contract is not an implementation of per-link callbacks, multi-owner EVENT
or IPC waits, timeout queue/worker, production WaitAny/WaitAll acquisition,
Windows HANDLE wait syscalls, Win32 result/LastError mapping, CPL3 liveness,
SMP safety, or physical-hardware validation. Keep PR #767 Draft until those
features are implemented and validated.


### Strong owner-reference callbacks added to the trusted table (2026-12-07)

The per-link operations table now requires two explicit lifetime callbacks:
`retain_owner(owner)` and `release_owner(owner)`. A table is invalid unless
both are present alongside all queue and dispatch operations. The retain
callback must acquire exactly one strong reference before the link is
published; the release callback must drop exactly that acquired reference
only after the exact owner-queue link has been detached. A failed retain must
leave owner state unchanged. Release must not run while another owner lock is
held, and finalizer execution must follow the owner's established lock rules.

This change makes the ownership obligation explicit in the trusted interface
and rejects incomplete tables structurally. It does not invoke these callbacks
from generic attach/detach helpers, and it does not silently transfer reference
ownership: backend code must still call retain before publication and release
after successful detach. The host lifecycle test invokes both callbacks and
checks one-for-one test dispatch; production EVENT and IPC tables remain
unwired.


### Per-link claim and rollback implementation (2026-12-08)

The trusted `pros_wait_owner_ops` table now requires `claim_locked(link, outcome)`. `pros_wait_registration_claim_link()` verifies the active generation, published/not-drained link state, trusted ops table and registration consistency before claiming the coordinator. For `SIGNALED`, it derives the immutable winner index from the link's registration slot; other terminal outcomes use `PROS_WAIT_WINNER_NONE`. A claim during ARMING returns zero and must be rechecked after all expected links are published and the coordinator is armed.

`pros_wait_registration_abort_coordinator()` supports a coordinated registration with zero attached links, allowing the first-link retain/attach failure path to abort and retire without leaking coordinator state.

Host tests cover two owner kinds, ARMING recheck, winner-index preservation, competing/lost claims, stale generation, wrong ops table, duplicate publication, partial publication rollback and zero-link abort. The kernel thread self-test exercises a coordinator-bound primary plus additional owner link through deferred release and retires the coordinator only after both links drain.

These are generic lifecycle primitives only. Production EVENT/IPC queue nodes are not yet dispatched through this per-link table; keep multi-owner waits disabled until scheduler/process integration and mixed-owner race gates pass.
