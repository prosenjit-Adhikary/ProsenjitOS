# Shared Wait Coordinator — Locking and Lifetime Design

Status: design contract plus a tested standalone lifecycle primitive; production owner-queue integration is not implemented.
Date: 2026-12-07
Repository: ProsenjitOS
PR: #767
Design baseline: `1b4300b71a1aa013aa5edbbb5b485bcd3d0ce756`

## 1. Current source boundary

The current branch already has:
- A per-thread generation-tagged registration record with a base reference and owner-link references.
- EVENT and IPC production queues storing pointers to registration-link nodes.
- Optional typed `pros_wait_owner_ops` metadata on registration links, plus standalone coordinator lifecycle primitives and host tests.
- A per-thread single-winner completion record and a 64-object WaitAny/WaitAll *result aggregator*; the aggregator does not atomically reserve or consume object state.
- Production single-object EVENT and IPC wait paths using the legacy thread-wide `pros_thread_wait_ops` callback tuple.

The current branch does not yet have:
- Production EVENT/IPC owner-ops tables or queue paths wired to the typed per-link callbacks.
- A production wait-set entry point that begins a coordinated registration with an expected link count.
- Coordinator-driven completion arbitration and all-owner drain in the production scheduler wake path.
- Atomic all-or-none acquisition of multiple auto-reset events.
- A production timeout queue/deferred worker or guest Windows wait syscall.

The registration link table is storage/lifetime groundwork, not proof that concurrent multi-owner waits are safe.

## 2. Required lock domains

Use three explicitly separate domains in the first implementation:

1. **Owner lock** — protects one object's state and its waiter queue. EVENT currently uses the global object lock; IPC uses its channel spinlock.
2. **Coordinator lock** — a new registration-local or global coordinator spinlock protecting registration state, link-table mutation, completion result/index, and worker-claim metadata. It must be a real atomic cross-CPU lock if SMP is ever enabled; local IRQ masking alone is insufficient.
3. **Scheduler/run-queue lock** — scheduler-owned state. Owner locks must not be held while invoking an operation that may acquire scheduler locks unless the scheduler API explicitly guarantees the lock order and nonblocking behavior.

The initial implementation must remain explicitly UP-only until scheduler, object and registration lifetime paths have a complete SMP proof. An atomic spinlock in one subsystem does not make the other subsystems SMP-safe.

## 3. Global lock-order rule

**Never hold the coordinator lock while acquiring an owner lock.**

Owner-side signal/revoke paths may briefly acquire the coordinator lock while holding their own owner lock, in this one direction:

`owner lock -> coordinator lock -> release coordinator lock -> finish owner-local state -> release owner lock`

Coordinator cleanup must use a two-phase snapshot:

1. Acquire coordinator lock.
2. Mark one link as DETACHING / take a temporary registration reference and copy its immutable owner/kind/generation tuple.
3. Release coordinator lock.
4. Acquire that one owner's lock, verify exact queue membership, unlink the node and release owner-local queue state.
5. Release owner lock.
6. Reacquire coordinator lock, mark the link detached and drop the temporary reference.
7. Repeat for the next link.

Never hold two owner locks at once. Never call an owner callback that acquires an owner lock while already holding that same lock. Existing owner-locked wake entry points remain restricted to trusted backends that have already proved queue membership.

This order prevents the classic cycle where a signal path holds EVENT and waits for coordinator while a cleanup path holds coordinator and waits for EVENT.

## 4. Registration publication protocol

A future multi-object registration needs an explicit ARMING phase; PENDING alone is not sufficient.

Proposed lifecycle:

`IDLE -> ARMING -> PENDING -> COMPLETING -> COMPLETED -> DRAINING -> RETIRED`

- **ARMING:** the caller pins the coordinator, thread and object references; owner links may be published one at a time. The primitive counts successful publications and refuses to arm early. An early notification is nonterminal; after all links are published, the caller must recheck every object condition before arming or completing the wait. If setup fails partway through, `pros_wait_coordinator_abort_arming()` moves the record to DRAINING; only the links actually published must be detached before retirement, and no terminal wait result is fabricated.
- **PENDING:** all requested owner links are published and the wait is eligible to complete.
- **COMPLETING:** one source has atomically reserved the unique terminal transition. No other source may consume an auto-reset event or replace the result.
- **COMPLETED:** immutable outcome and original input index are release-published. Scheduler wake publication may still need retry.
- **DRAINING:** every owner link and optional deadline link is being detached. The thread/object references remain pinned.
- **RETIRED:** all links are detached, all temporary references are dropped, and the registration can be reused only after generation advance.

The ARMING-to-PENDING transition must re-evaluate any signal recorded during ARMING. Otherwise a signal between the first queue publication and the final publication could be lost.

## 5. Signal and auto-reset semantics

For each owner signal:
1. Hold that owner's lock and verify exact link identity, generation and object validity.
2. Attempt the coordinator's single-winner transition while still holding the owner lock.
3. For an auto-reset object, consume the signal only if this registration's signal transition wins. If another terminal source already won, leave or hand off the signal according to the object's normal semantics.
4. For manual-reset objects, preserve the signaled state independently of whether this registration wins.
5. Release owner lock before cross-owner cleanup or scheduler work.

For WaitAll, do not consume any auto-reset event as each individual object reports ready. The coordinator must first reserve all required object states in a globally consistent order, then commit all consumption together; if any object cannot be reserved, release all reservations without consuming any signal. This requires a separate reservation protocol and is not supplied by the existing bitmap aggregator.

## 6. Timeout and deferred worker

IRQ0 must remain bounded and allocation-free:
- It may advance monotonic ticks and publish a bounded due-work indication.
- It must not acquire EVENT/IPC owner locks, coordinator locks that can be held by interrupted code, walk object queues, detach links, release references, run finalizers, perform usercopy or wake arbitrary threads.

A worker must run in ordinary kernel thread context. Its queue entries must hold a registration reference and carry the generation/deadline. The worker rechecks generation and deadline before claiming TIMED_OUT, then uses the two-phase detach protocol.

Worker liveness must be proven for:
- no ordinary user thread runnable;
- all user threads blocked;
- a CPU-bound CPL3 thread;
- run-queue enqueue failure after timeout has already won.

Until the CPL3 timer-preemption gate and a guaranteed worker/idle execution path are implemented, finite Windows waits cannot be advertised as live.

## 7. Cancellation, revocation and termination

All terminal sources use the same coordinator transition. Cancellation may detach only after it wins CANCELLED, or when it is retrying an already-won CANCELLED result. It must not detach a registration whose immutable result is SIGNALLED, TIMED_OUT or REVOKED while scheduler publication is pending.

Revocation marks the object revoked under its owner lock, then attempts coordinator completion for each linked waiter. Link cleanup happens after the winning outcome is stable. Process termination must either drain all links successfully or fail closed without publishing DEAD/reclaiming the registration.

A failed scheduler enqueue retains the completed registration and all required references. Retry republishes the same outcome/index and never repeats signal consumption or finalization.

## 8. Required tests before production enablement

The new `tests/wait_coordinator_lifecycle_test.c` tests ARMING/publication gating, immutable terminal result, drain accounting, retirement, stale-generation rejection, partial- and zero-link ARMING abort/unwind, invalid/stale-generation abort rejection, and 10,000 concurrent completion races. Do not duplicate the existing `tests/wait_completion_race_test.c`; it tests standalone completion CAS and result aggregation. Production integration still needs distinct tests for:

- signal during ARMING followed by publication;
- signal vs timeout with exactly one terminal winner;
- timeout vs cancel and revoke vs timeout;
- two-owner and 64-owner detach in varied completion order;
- duplicate/stale generation link rejection;
- owner-lock/coordinator-lock inversion stress;
- run-queue enqueue failure and immutable-result retry;
- reference accounting at every transition and failed detach;
- auto-reset signal preservation when timeout/cancel wins;
- WaitAll reservation rollback with no partial consumption;
- deferred worker progress when all user threads are blocked;
- CPL3 finite-timeout progress and starvation resistance.

## 9. Explicit non-goals / gates

This document does not implement the coordinator, timeout queue, worker, WaitAny/WaitAll acquisition, Windows HANDLE wait syscall, Win32 result mapping, CPL3 timeout delivery, SMP safety or physical-hardware validation.

The first implementation may be UP-only, but it must still use a documented lock order and fail closed on invariant violations. Do not relax the current typed-owner validation or clear owner metadata from arbitrary callers to make tests pass.


### Registration link-table invariant hardening (2026-12-07)

- Added `pros_wait_registration_consistent()` to validate the complete registration record before attach/detach/find/link validation and idle checks.
- Active records require a non-null thread, nonzero generation, exact base-plus-link reference count, unique (kind, owner) links, matching back-pointers/generations, and fully zeroed unused slots.
- EMPTY/RETIRED records require no thread, references, links, or stale slot metadata; EMPTY additionally requires generation zero.
- Added host regression coverage for duplicate links, stale generation, corrupted unused slots, reference/link-count consistency, detach and retirement. This is structural hardening only; per-link owner callbacks and production coordinator integration remain separate work.

### Terminal transition invariant enforcement (2026-12-07)

Wait-registration abort and retirement now run the full structural consistency
validator before changing ACTIVE to RETIRED. A malformed reference count, link
slot, generation, owner/kind tuple, or duplicate owner/kind entry therefore
cannot be hidden by a terminal transition. The lifecycle test deliberately
corrupts the base reference count and verifies that both abort and retire reject
the registration; after restoring the count, abort succeeds and the retired
registration is verified idle.

This remains structural validation under the caller's existing synchronization.
It does not make the registration lock-free, provide cross-CPU lifetime safety,
or replace owner-specific queue removal and reference-release operations.

### Production single-owner vs multi-owner link audit (2026-12-07)

A source audit of kernel/thread.c, kernel/object.c, and kernel/ipc.c confirms the current production path is still single-owner per blocked thread:

- thread_block_with_ops() creates the primary registration link and records one trusted wait_kind / wait_channel / wait_ops callback tuple.
- EVENT and IPC queues publish the corresponding registration-link pointer; their owner-specific code validates exact link identity and owns the per-queue object/channel reference until detach.
- thread_wait_registration_attach_link() and thread_wait_registration_detach_link() provide additional link-table bookkeeping, but have no production call sites in EVENT or IPC. They do not install per-link callbacks or coordinate completion across owners.
- wait_pin_kind / wait_pin_owner describe only the primary owner. The wait_registration_pins field is a count and must not be interpreted as evidence that a multi-owner coordinator is active.

Therefore the next production step is not to call the additional-link helpers from a second queue. First define a per-link trusted operation contract covering owner identity, retain/release, locked membership validation, signal/claim, and detach. Then integrate one backend at a time with owner-lock-order tests and exact reference accounting. Only after that can a real multi-object wait publish all links, recheck readiness, arbitrate one result, and drain all owners safely.


### EVENT backend lock and lifetime audit (2026-12-07)

The current EVENT implementation was traced through `kernel/object.c`:

- EVENT state, waiter-array membership, waiter wake-pending bits, and the EVENT object's waiter-held reference are all serialized by the global `object_handle_lock` (entered through `object_irq_save()`). This is not a per-event lock; unrelated object/handle operations share the same lock.
- `object_event_wait_block()` checks the event condition while holding that lock, increments the event object's reference, calls `thread_block_with_ops()`, obtains the primary registration link, and publishes that link into the bounded EVENT waiter array before releasing the lock.
- `event_waiter_validate()`, `event_waiter_retry()`, `event_waiter_preflight_cancel()`, and `event_waiter_cancel()` reacquire the object lock and verify the typed thread tuple plus exact queue membership. The cancellation path retires the primary thread registration while the EVENT lock still protects membership.
- `event_waiter_detach_locked()` removes the exact queue entry, drops the EVENT waiter-held object reference, and unpins the thread registration. The finalizer is dispatched after releasing the object lock.
- Auto-reset signal assignment is represented by `wake_pending[]`; a signal is assigned to the first waiter and is handed to the next waiter (or restored to `signaled`) if cancellation removes the assigned waiter. Manual-reset signals mark all queued waiters pending. Failed scheduler enqueue leaves the waiter linked for retry.

Safety boundary and required work:

1. The EVENT queue's waiter reference is currently retained by directly incrementing `event->object.refcount` under the global object lock; the corresponding release occurs in the locked detach helper. This is a backend-specific lifetime rule, not a generic per-link retain/release API.
2. The new `pros_wait_owner_ops` callbacks are not installed in production EVENT links. Adding them by simply calling `thread_wait_registration_attach_link_with_ops()` would only bind metadata and increment registration bookkeeping; it would not publish the EVENT queue node or retain the event object.
3. The existing EVENT callback functions accept a thread plus opaque owner and self-acquire the global object lock. They cannot be reused as `*_locked(link)` callbacks without splitting locked and self-locking entry points and proving that no path recursively acquires `object_handle_lock`.
4. The global object lock disables local interrupts while spinning. It serializes CPUs atomically, but a CPU spinning on a lock held by another CPU while interrupts are disabled is not by itself a complete SMP deadlock/interrupt-progress proof. The current wait integration must remain UP-only until this lock and scheduler interactions have a system-wide SMP proof.
5. A future per-link EVENT backend must retain the event object before publication, attach the typed link, publish it under the EVENT lock, and unwind in reverse order on any failure. Detach must remove the exact link under the EVENT lock, then drop registration/object references in a documented order; finalizers must remain outside the object lock.
6. Signal, cancel, revoke and scheduler-enqueue retry must preserve the existing auto-reset handoff semantics. In particular, a losing terminal source must not consume or discard an auto-reset signal already assigned to another waiter.

No production code was changed in this audit step because the current owner-lock/reference contract is not yet sufficient to safely implement generic multi-owner dispatch. This is an explicit dependency, not a completed EVENT multi-wait integration.


### IPC backend lock and lifetime audit (2026-12-07)

The current IPC implementation was traced through `kernel/ipc.c`:

- Each channel has its own atomic `channel->lock`; acquisition masks local interrupts before spinning and release restores the prior IF state. This serializes channel operations, but does not establish a system-wide SMP progress proof.
- `ipc_channel_wait()` checks message availability and duplicate waiter membership under the channel lock, retains the channel object, calls `thread_block()` to create the typed primary IPC registration, and publishes the resulting registration-link pointer in the bounded waiter array before unlocking.
- `ipc_channel_send()` appends the message while holding the channel lock, then attempts to wake the first waiter. On successful scheduler publication it removes that waiter, unpins the registration, and releases the waiter-held channel reference. On enqueue failure, the message and waiter remain available for `ipc_channel_wake_one()` retry.
- The wake notification does not consume the IPC message. The resumed thread must perform `ipc_channel_receive()`, which checks capacity and copies/removes the message under the channel lock. This distinction must remain intact when IPC becomes a waitable object in a multi-owner wait set.
- `ipc_channel_cancel_waiter()` validates and retires the typed primary wait while holding the channel lock, then removes the exact queue entry and drops registration/channel references. Revocation marks the object revoked and drains waiters under the channel lock; destruction refuses to reclaim storage while handles or waiters remain.
- IPC currently uses `thread_wait_ops` on the thread's primary owner tuple. The new per-link `pros_wait_owner_ops` tables are not installed in production IPC links.

Safety boundary and required work:

1. The channel waiter reference is acquired with `object_retain()` before blocking and released only after the exact queue entry is removed. A future multi-owner path must not assume that adding a registration link also retains the channel.
2. The IPC owner lock and the global object/handle lock are distinct. Current IPC paths can acquire the object lock while holding the channel lock (retain/release/revoke/destroy). Any future coordinator or finalizer path must not introduce the reverse order or hold the coordinator lock while entering either owner lock.
3. The existing `thread_wait_ops` callbacks accept a thread and channel and acquire the channel lock internally. They cannot be called as locked per-link callbacks while the channel lock is already held; the implementation needs explicit locked primitives and self-locking wrappers, with recursion prevention.
4. Revocation drains waiters while holding the channel lock and invokes object reference release in that critical section. Before using generic owner callbacks, audit finalizer behavior and prove that no callback can re-enter the same channel lock or invert the channel/object lock order.
5. A production per-link IPC adapter must define whether its wait condition is message availability, channel revocation, or both; it must preserve the rule that readiness notification never consumes the queued message. A later receive operation remains the sole message-consumption point.
6. Tests must cover send vs cancel/revoke, enqueue failure followed by retry, message persistence until receive, channel destruction blocked by outstanding wait references, and owner-lock/coordinator-lock order. Existing IPC self-tests cover many single-owner cases but do not prove multi-owner dispatch or SMP safety.

No production IPC code was changed in this audit step. The existing single-owner IPC backend remains the only production path; multi-owner IPC integration is still gated on a generic link ownership protocol and lock-order proof.


### Source correction — production owner-ops wiring (2026-12-08)

The earlier “Current source boundary” wording overstated production integration by describing EVENT/IPC as having owner-specific per-link callback tables. The exact source audit at PR #767 head `270ca70928d8af42c3ac026c8300fcf5f56b4cbc` shows that typed `pros_wait_owner_ops` support exists in registration metadata and helper APIs, but production EVENT and IPC still use the legacy thread-wide `pros_thread_wait_ops` tuple. No production backend declares or installs a typed per-link owner-ops table, and the scheduler wake path does not arbitrate through the coordinator or drain all owner links.

The corrected boundary is therefore: **single-owner production wait backends + optional per-link operations primitives + standalone coordinator tests**. This document's lock order and two-phase drain remain proposed design constraints, not a proven production implementation. Exact-head source and CI evidence must precede any claim that this boundary has moved.


### Scheduler handoff source audit (2026-12-08)

A focused trace of the production wake call graph found an additional prerequisite that must be resolved before a multi-owner adapter can be enabled:

- `event_wake_waiters_locked()` calls `thread_wake_from_wait_owner_outcome()` while the global object lock is held. That call enters `thread_wake_commit()`, which claims the legacy `thread_wait_completion`, changes the saved syscall frame, changes the thread state, and calls `thread_enqueue()` before returning to the EVENT owner. Thus the current EVENT path performs scheduler/run-queue publication inside the owner critical section.
- `ipc_channel_wake_one_locked()` and the inline wake in `ipc_channel_send()` do the same while `channel->lock` is held. The send path explicitly relies on message publication and waiter removal being one channel-locked transaction.
- `thread_enqueue()` mutates `runq_head`, `runq_tail`, and thread queue links without a scheduler lock. The scheduler is currently UP-oriented; the existing local-IRQ exclusion in EVENT/IPC does not establish an SMP scheduler lock or a safe cross-CPU transition protocol.
- The current single-owner implementation therefore has a synchronous owner-lock -> scheduler/run-queue handoff. This is existing behavior, not a proven lock-free or SMP-safe contract. It must not be silently generalized to multiple owners.

Required migration before multi-owner production dispatch:

1. Split terminal-result arbitration from scheduler publication. While holding one owner lock, a backend may validate its exact link and attempt the coordinator claim; it must not enqueue or perform a scheduler transition there.
2. Return or queue a generation-pinned completion notification to a bounded deferred scheduler path. The notification must retain the thread/registration until accepted, and enqueue failure must preserve the immutable winner and retry token.
3. After the owner lock is released, the scheduler handoff must serialize the thread state transition, ensure all owner/deadline links are detached using the two-phase protocol, and only then expose READY/runqueue membership.
4. Keep the legacy single-owner path unchanged until a separate migration proves equivalent wake, cancellation, auto-reset handoff, syscall-frame rollback, and enqueue-retry semantics. Do not replace the current path with a partially split path that can lose a wake between owner unlock and deferred publication.
5. Add regression coverage for owner-lock-held wake, deferred notification overflow, scheduler queue saturation/failure, concurrent cancel/revoke, thread teardown, and exact once-only READY publication.

This audit does not assert a deadlock in the existing UP implementation. It identifies a concrete production call-chain dependency and a missing SMP/scheduler serialization contract. The design's earlier rule that owner locks must not cross scheduler operations is a requirement for the future multi-owner implementation, not a description of today's single-owner wake path.


### Exact-head production registration call-site audit (2026-12-08)

- Audited `kernel/thread.c` at exact head `96ef814a2e04226850e000380f98b9d2c1c309bd`. The production blocking path initializes the legacy registration and attaches exactly one primary owner; the production EVENT and IPC entry points still use `thread_block_with_ops()` / `thread_block()` and the thread-wide `wait_ops` tuple.
- `pros_wait_registration_begin_coordinated()` call sites in `kernel/thread.c` are scheduler self-test fixtures, not production EVENT/IPC wait entry points. The coordinator-bound attach/publish/drain helpers are exercised by tests, but the production EVENT and IPC owner queues do not install per-link `pros_wait_owner_ops` callbacks or claim through `pros_wait_coordinator`.
- The additional-link helper requires an already BLOCKED thread with a valid primary legacy owner. When that registration is not coordinator-bound, publication does not establish coordinator publication accounting or a multi-owner completion barrier. Therefore calling the helper from a second production queue would create link bookkeeping, not a safe multi-owner wait.
- The scheduler wake commit at this head still claims `thread->wait_completion` and calls `thread_enqueue()` synchronously. It does not consume a coordinator result, drain every owner/deadline link, or defer READY publication until detach-all is complete.
- **Implementation gate:** add a thread-owned production begin/arm/abort lifecycle that initializes coordinator and link storage before any owner publication; then implement a bounded deferred completion handoff retaining the registration generation. Only after that should one backend at a time be migrated. Preserve existing single-owner EVENT/IPC paths until equivalent wake, cancel, revoke, auto-reset handoff, saved-frame rollback and enqueue-retry behavior is demonstrated.
- This is an exact-source audit and documentation clarification; no kernel C behavior changed. It prevents treating standalone coordinator tests or link-table helpers as production multi-owner support.


### Thread-owned coordinated registration API contract (2026-12-08)

The exact-head audit shows that adding another link to a legacy blocked registration is not a valid conversion path. The next implementation must create a coordinator-bound registration as the initial registration, before the first owner can publish a queue entry. The following is the required API contract, not an assertion that these APIs already exist:

1. **Begin before publication:** a new thread-owned begin operation runs under the scheduler's IRQ-excluded transition guard while the thread is RUNNING and has no wait metadata, no registration pins, and an idle registration. It advances the nonzero generation, initializes the embedded registration with `pros_wait_registration_begin_coordinated()`, sets the expected link count, and pins the base registration. It must not publish BLOCKED or READY and must not call an owner callback.
2. **Primary link is not a legacy exception:** the first owner must be attached with the same typed per-link owner operations (`pros_wait_owner_ops`) and strong-reference rules as every later owner. Do not synthesize the old thread-wide `wait_ops` tuple as a substitute for a coordinator owner callback. Keep legacy `thread_block_with_ops()` unchanged for existing EVENT/IPC callers until each backend is migrated deliberately.
3. **Atomic owner publication:** while holding exactly one owner condition/queue lock, check the object condition, attach/retain the link, publish its queue node, and account the successful coordinator publication. If any step fails, the owner queue must remain unchanged or be rolled back under that same owner lock. Release strong references only after unlocking.
4. **Arm and block gate:** after all expected links have been published, recheck every owner condition using one owner lock at a time. Then arm the coordinator and commit RUNNING -> BLOCKED under the scheduler transition guard. If a signal claimed completion during ARMING, the recheck/claim protocol must return synchronously without sleeping; never expose a partially armed thread to the scheduler.
5. **Abort and drain:** any partial setup failure aborts ARMING, detaches only links actually published (one owner lock at a time), accounts each coordinator drain, releases owner refs after unlock, retires the coordinator only after all published links are drained, and returns the thread to its prior runnable state exactly once. No registration storage may be reset while a queue still contains its link.
6. **No mixed mode:** reject attempts to attach coordinated links to a legacy registration or legacy links to a coordinator-bound registration. Validate generation, expected/published counts, primary owner metadata, pin/reference counts, and thread state together under the transition guard.

Required tests before backend migration: zero-link and partial-link rollback; failure at each retain/attach/publish/arm stage; signal during ARMING; condition becomes signaled between final recheck and block; duplicate/stale-generation publish; owner release only after lock exit; no BLOCKED publication until all links are present; exactly-once rollback to RUNNING; registration reuse only after drain and retirement. These tests should first use fake owner ops in the host lifecycle suite and a kernel scheduler self-test. Production EVENT and IPC adapters remain separate subsequent milestones.


### Exact-head API compatibility blocker and safe migration boundary (2026-12-08)

A follow-up source inspection of `kernel/thread.c` and `kernel/include/thread.h` makes the coordinated-start prerequisite more concrete:

- `thread_wait_registration_pin()` is the only production registration initializer. It always calls legacy `pros_wait_registration_begin()`, attaches one legacy primary link, and sets `wait_registration_pins=1`; it has no expected-link count argument and does not initialize the coordinator.
- `thread_wait_registration_attach_link_internal()` explicitly requires the thread already be `PROS_THREAD_BLOCKED`, requires a non-empty legacy `wait_kind/wait_channel/wait_ops` tuple, and requires the existing primary link to match `wait_pin_kind/wait_pin_owner`. It therefore cannot be reused to create the initial coordinated registration before owner publication.
- `thread_wait_registration_publish_link_with_ops()` currently permits an uncoordinated registration to publish a typed link and returns success without coordinator publication accounting. That behavior is a helper compatibility feature, not a safe way to turn the legacy primary link into a multi-owner wait.
- `thread_block_with_ops()` performs the state transition to BLOCKED after creating the legacy registration, and its primary ownership is represented by the thread-wide `pros_thread_wait_ops` tuple. The struct comment correctly documents that additional link slots are not wired to independent production owner callbacks.
- The scheduler's existing `thread_wake_commit()` consumes the legacy completion and performs READY/runqueue publication synchronously. The new fail-closed guard rejects coordinator-bound registrations, but does not provide a coordinated wake route.

**Consequent implementation rule:** do not call `thread_wait_registration_attach_link_with_ops()` or `thread_wait_registration_publish_link_with_ops()` as a shortcut for a second production owner. The first production coordinated API must be a distinct thread-owned operation, not an overload of the current blocked-thread attach helper.

The implementation should be split into independently reviewable, test-gated changes:

1. **Thread-owned begin/abort transaction:** add a distinct API that runs before any owner queue publication, validates a RUNNING thread with idle wait metadata and an idle registration, advances one nonzero generation, initializes the coordinator with the exact expected link count, and establishes a typed primary-link representation without publishing BLOCKED. Failure must restore the exact prior idle state and release all acquired references.
2. **Typed link publication:** make every owner, including the first, use the same generation-bound link metadata and owner ops. A successful queue publication and coordinator publication count must be one owner-lock transaction. Reject mixed legacy/coordinated links and duplicate owner identities.
3. **Arm/recheck/block:** after all expected links are published, recheck each condition under one owner lock at a time, arm only when the coordinator's published count equals its expected count, and perform the RUNNING-to-BLOCKED transition under the scheduler's transition guard. A signal during ARMING is advisory and must be observed by the final recheck; no thread may sleep after an already-won result.
4. **Deferred terminal handoff:** split result claim from READY publication. The owner critical section may claim a generation-matched result and enqueue a bounded, retained completion token only; it must not run scheduler selection or publish READY while an owner lock is held. A post-unlock drain path must serialize detach-all, terminal frame handling, and exactly-once READY publication. Queue-full and enqueue-failure paths must preserve the immutable winner and retry token.
5. **Backend migration:** migrate EVENT and IPC only after the shared transaction and deferred handoff pass the same regression suite. Preserve legacy paths until each backend's cancellation, retry, revoke, owner lifetime, syscall-frame, and enqueue-failure behavior is proven equivalent.

Required tests include: zero/partial publication rollback; every retain/attach/publish/arm failure point; signal during ARMING; condition change at the final recheck boundary; stale-generation and duplicate publication; mixed-mode rejection; owner release only after owner unlock; deferred-token queue saturation; enqueue retry; concurrent cancel/revoke; thread teardown; no READY before every link is drained; exactly-once READY publication; and registration reuse only after coordinator and registration retirement.

This is a source-backed design clarification only. It deliberately does not add a partial production API or migrate either backend. The current fail-closed guard remains in force until the complete transaction and scheduler handoff are implemented together.


### Generic owner-lock drain primitive (2026-12-08)

The thread registration layer now has an initial post-claim drain primitive:

- pros_wait_owner_ops includes trusted lock_owner / unlock_owner callbacks. Each backend must acquire only its named owner lock and return an opaque token that restores its exact lock/interrupt state.
- thread_wait_registration_drain_coordinated() accepts only a generation-matched COMPLETED or already-DRAINING coordinator. A completed result is moved to DRAINING before cleanup.
- The drain snapshots one embedded link, drops the scheduler transition guard, acquires that owner's lock, revalidates the link generation/identity, invokes the locked validator and detach callback, then removes registration metadata.
- It releases the owner lock before dispatching the retained-reference release token. The next owner is not locked until the previous owner has been unlocked and its release callback completed.
- Retirement is accepted only after the final published link has detached. Failure leaves the remaining registration active and fails closed; no READY/runqueue publication is performed by this primitive.

The kernel self-test covers two typed owners, maximum owner-lock nesting of one, detach under lock, reference release only after unlock, coordinator retirement, and the invariant that this drain primitive does not itself make the thread runnable. The host owner-ops contract test now requires and exercises the lock/unlock callbacks.

**Boundary:** this is a reusable detach-all foundation, not the complete scheduler completion path. It does not yet perform persistent-condition recheck, RUNNING-to-BLOCKED publication, terminal syscall-frame result mapping, or exactly-once READY/runqueue publication. Production EVENT/IPC adapters have not yet migrated to the new lock callbacks. Keep the legacy handoff guard fail-closed and PR #767 Draft.


### Post-drain scheduler completion handoff (2026-12-08)

A second thread-owned primitive now connects coordinator retirement to scheduler publication: thread_wait_registration_complete_coordinated(). It requires a BLOCKED, runnable thread with no legacy primary-owner tuple. If registration links remain active, it invokes the generic one-owner-at-a-time drain. It then requires the registration to be RETIRED/idle and the coordinator to retain one valid terminal outcome/winner. Only then does it claim or verify the thread completion record and publish READY/runqueue membership.

The helper preserves the immutable outcome/winner if runqueue insertion fails, restores the saved syscall frame and BLOCKED state on that failure, and permits a later call to retry publication without re-draining already retired links. The kernel self-test forces an enqueue failure, verifies the result is retained, then retries and verifies READY publication occurs after all owner references are released.

**Boundary:** this closes the post-claim detach-before-READY half of the scheduler handoff for the coordinated registration primitive. It does not yet implement the coordinated arm/recheck/RUNNING-to-BLOCKED transaction or production EVENT/IPC owner adapters. No Windows wait syscall or Win32 result mapping is claimed. PR #767 remains Draft.
