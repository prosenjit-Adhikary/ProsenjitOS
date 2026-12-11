# Thread Registration Integration Gate for Multi-Owner Waits

Status: historical integration gate plus current branch checkpoint. This document contains dated source snapshots; older sections below are not the current implementation status. Use the latest dated checkpoint at the end of this file and the companion `docs/WAIT-COORDINATOR-LOCK-ORDER-AUDIT.md` for current decisions.

## Current branch checkpoint — 2026-12-11

Kernel thread termination handoff update (source commit pending at this checkpoint):

- `thread_bootstrap()` now publishes the terminal state and attempts a normal cooperative scheduler handoff through `thread_schedule_preempt()`. This allows an already-runnable cooperative kernel worker to run without returning through the dead thread's entry function.
- The cooperative dispatch selector intentionally does not consume saved interrupt-frame continuations. If no cooperative successor is available, the dead thread is detached as current, TSS RSP0 returns to the bootstrap stack, and the CPU enters `sti; hlt`. A later timer IRQ can select a READY IRET-frame continuation through `thread_schedule_interrupt()`.
- This is a scheduler source-level handoff improvement, not proof of a live blocked CPL3 waiter being signaled and resumed. The separate-signal CPL3 fixture and exact-head runtime validation remain open.


Audited branch: `phase2/waitability-finalization-20261211`
Implementation source baseline: `ca70d98bb48626f97994a8ee670ccc60d3835ed6`
Subsequent branch commits also add shared Win32 syscall-error translation constants/helper, correct internal wait failure reporting, preserve committed wait results across retained-reference cleanup failures, and add an unexecuted host ABI test; consult the branch ref for the live HEAD.

The following implementation is present in this branch's source and must not be described as still absent:

- Coordinated registration begin, typed link publication, arm/recheck/block, drain, and completion-to-READY retry lifecycle.
- Production EVENT and IPC coordinated owner adapters using their existing bounded waiter arrays and deferred-worker handoff.
- Shared timeout/deadline links and deferred-worker processing for coordinated wait sets.
- Production EVENT WaitAll readiness aggregation and auto-reset reservation handling.
- PROCESS and THREAD typed owner adapters, bounded owner queues, terminal-state notification, and dispatch through `object_wait_set_block_internal()`.
- The guest `PROSENJIT_SYS_HANDLE_WAIT` dispatcher accepts EVENT/PROCESS/THREAD HANDLEs, validates SYNCHRONIZE access, and routes blocking waits through the shared coordinator. Mixed PROCESS+THREAD WaitAll and PROCESS WaitAny winner-index regression fixtures are present.

The following are still separate, unclosed gates:

- User-mode Win32 wrapper semantics remain absent: no WaitForSingleObject/WaitForMultipleObjects wrapper, TEB LastErrorValue storage, GetLastError, or SetLastError implementation exists in the current user tree. The shared ABI now supplies a syscall-status-to-Win32-error translation helper and constants, with host test source added but not executed, but the wrapper must still return WAIT_FAILED and set the calling thread's TEB LastErrorValue.
- Exact-head CPL3 blocking/resume validation for mixed EVENT/PROCESS/THREAD WaitAny/WaitAll and timeout paths. Source tracing confirms the intended continuation protocol: a successful wake repairs saved USER-frame RAX/RIP to re-enter the two-byte INT syscall, publishes READY, then release-stores `wait_resume_pending`; the dispatcher consumes the retired coordinator result once on re-entry. Scheduler self-test coverage asserts the marker remains clear after enqueue failure and is set after successful wake. A real CPL3 assembly fixture now additionally exercises EVENT_CREATE, initially-signaled WaitAny/WaitAll, EVENT_RESET, zero-timeout WAIT_TIMEOUT, EVENT_SET, invalid user HANDLE-array pointer EFAULT, and Windows HANDLE close; `make cpl3-handle-wait-fixture-test` provides source guards. These CPL3 checks are immediate/nonblocking: no genuine blocked CPL3 waiter has yet been resumed by a separate signaler, and no runtime result has been validated.
- Whole-kernel SMP conversion and validation. Scheduler run queue/current-thread/registry and process registry/current-process state remain UP-oriented; atomic coordinator/object locks do not make those global structures SMP-safe.
- Exact-head build, host lifecycle execution, ISO/native BIOS QEMU, and Security Architecture CI for this branch's latest unvalidated commits.

No test, build, QEMU, or CI result is implied by this source checkpoint. The current branch's coordinator stress additions, PROCESS/THREAD regressions, and Win32 ABI mapping test remain uncompiled and unexecuted. Keep PR #767 Draft/Open/Unmerged until the remaining production ABI/backend gates are implemented and exact-head validation passes.

Historical snapshots follow. They explain why the integration was staged and must not override the current checkpoint above.

## 1. Existing primary-wait contract

The production `thread_block_with_ops()` path currently:

1. Requires the current thread to be RUNNING and to have no existing wait.
2. Calls `thread_wait_registration_pin()`, which begins an ACTIVE registration
   and attaches exactly one primary (kind, owner) link.
3. Initializes the separate `pros_wait_completion` record.
4. Stores the thread-wide `wait_kind`, `wait_channel`, and `wait_ops`
   callback tuple.
5. Changes the thread to BLOCKED. The owner backend then publishes the
   corresponding link into its queue while still holding its owner lock.

The additional-link helper is deliberately not a multi-owner wait-set begin
operation. `thread_wait_registration_attach_link_internal()` requires an
already BLOCKED thread, a non-empty primary wait tuple, an ACTIVE registration
with a primary link, and matching `wait_registration_pins` /
`link_count` / reference counts. It therefore cannot safely be used to
bootstrap a multi-owner wait set before the first owner is published.

The thread-wide `wait_ops` tuple and `wait_pin_kind` / `wait_pin_owner`
remain primary-owner compatibility state. A nonzero pin count or several
registration link slots is not evidence that production multi-owner dispatch
is active.

## 2. Required new thread-level lifecycle

Do not weaken the existing primary-wait checks to make multi-owner tests pass.
Introduce a separate wait-set lifecycle with an explicit generation and
coordinator. The implementation must provide equivalent operations to:

- **begin**: while the thread is RUNNING and has no active wait, allocate a new
  nonzero generation, initialize the registration and coordinator in ARMING,
  pin the thread's wait-set lifetime, and record the expected bounded link
  count. No owner queue is visible yet.
- **publish-one**: for each input object, acquire only that owner's lock,
  recheck its condition and revocation state, retain its object, install the
  generation-tagged per-link metadata, and publish the exact link in that
  owner's queue as one owner-locked transaction. On failure, unwind the
  metadata and owner reference before moving to another owner.
- **arm**: only after every planned link is published, transition ARMING to
  PENDING and recheck all object conditions. A notification received during
  ARMING must be observed by this recheck; it must not wake a thread whose
  complete wait set is not yet published.
- **block**: only after the recheck says no requested condition is already
  satisfied, commit the scheduler-visible BLOCKED transition using the
  normal scheduler contract. No owner lock may be held across a scheduler
  operation unless that API explicitly proves the lock order and boundedness.
- **complete**: signal, timeout, cancellation, revocation, and termination
  compete for one immutable coordinator result and original input index.
  Scheduler enqueue failure retains the completed result and all references
  needed for a retry.
- **drain**: detach each published owner link one at a time using the
  coordinator snapshot protocol; never hold the coordinator lock while
  acquiring an owner lock, and never hold two owner locks simultaneously.
  Dispatch owner releases/finalizers only after their owner lock is dropped.
- **retire**: permit registration reuse only after every published owner and
  deadline link is detached and all temporary references are accounted for.

The API names above describe responsibilities, not existing exported symbols.

## 3. Per-link owner operations

A production link must carry a complete, immutable, kind-matched owner-ops
table. Its operations must cover:

- owner retain/release with a documented reference owner;
- all-or-nothing queue publication under the owner lock;
- exact generation and queue-membership validation;
- readiness notification / coordinator claim;
- scheduler retry without consuming the condition twice;
- cancellation preflight;
- exact queue detach under the owner lock.

A helper that only inserts metadata into
`pros_wait_registration.links[]` is insufficient. The owner backend must
actually retain the object and publish the same link pointer into its protected
waiter queue. Every failure path must unwind in reverse order.

## 4. Compatibility and backend migration

Keep existing IPC and EVENT single-object paths working during migration.
Do not route legacy callbacks through the new locked callbacks: the existing
callbacks acquire their own locks and would recursively acquire the lock if
called from an owner-locked path.

Migrate one backend at a time:

1. Split each backend into explicit locked primitives and self-locking
   compatibility wrappers.
2. Add its per-link adapter and owner reference accounting.
3. Add queue-membership, failed-publication rollback, detach, cancellation,
   revocation, and scheduler-retry tests.
4. Prove the backend's lock order against the coordinator and object lifetime
   paths before enabling it in a wait set.

For IPC, readiness notification must not consume the queued message; receive
remains the only message-consumption operation. For EVENT, preserve manual-reset
broadcast and auto-reset waiter handoff, including signal preservation when a
different terminal source wins.

## 5. Required thread-level tests before enabling production

Add tests distinct from the standalone coordinator primitive tests:

- begin rejects RUNNING threads with stale wait state and rejects generation
  overflow;
- partial and zero-link publication rollback leaves the thread runnable and
  registration reusable only after complete unwind;
- publication failure releases exactly the owner references acquired so far;
- signal during ARMING is observed by the post-publication condition recheck;
- a thread is never made BLOCKED before the complete wait set is published;
- duplicate owner/kind and stale-generation links are rejected;
- two-owner and maximum-owner completion drain in varied orders;
- enqueue failure preserves the same immutable result and all references;
- cancellation/revocation losing to signal cannot detach the winner's required
  retry path;
- teardown cannot reclaim a thread or owner while any link remains published;
- all legacy EVENT and IPC single-object regression tests remain unchanged.

## 6. Enablement boundary

The current PR head has a standalone coordinator lifecycle primitive and
registration link-table storage, but production thread registration still
starts with one primary owner. EVENT and IPC remain production single-owner
backends. This document does not claim WaitAny, WaitAll, timeout worker,
Windows HANDLE wait syscall, CPL3 timeout liveness, SMP safety, or physical
hardware validation.

Keep PR #767 Draft/Open/Unmerged until the new thread-level lifecycle, both
production owner adapters, scheduler integration, timeout path, syscall
surface, regression coverage, and exact-head CI have actually landed.


### Source baseline refresh (2026-12-08)

The gate was rechecked against PR #767 exact head `92f8b2bcb3bdc0bfad1407da41038c2f62244231` on 2026-12-08. `thread_wait_registration_pin()` still begins a non-coordinated registration and attaches one primary link. `thread_wait_registration_attach_link_internal()` still requires an already-BLOCKED thread with a valid primary tuple and matching pin/reference counts. `thread_block_with_ops()` still transitions the current thread directly to BLOCKED for one owner. `thread_wake_commit()` still validates the primary owner tuple and claims `thread->wait_completion`; it does not arbitrate through `thread->wait_registration.coordinator` or drain all published links before READY/runqueue publication. EVENT and IPC queue validators still require their respective legacy primary wait tuples. No production multi-owner entry point or EVENT/IPC `pros_wait_owner_ops` adapter exists at this head.

The coordinator and per-link owner-ops helpers remain foundational primitives exercised by host lifecycle tests. They do not constitute production scheduler integration. The separate `WAIT-COORDINATOR-LOCKING-DESIGN.md` continues to distinguish typed per-link primitives from production wiring; its lock order is proposed, not an implemented lock proof. The scheduler/run queue and thread registry remain UP-oriented. This audit makes no SMP-safety claim.


### Scheduler handoff dependency refresh (2026-12-08)

A direct call-graph audit adds a required integration gate: production EVENT and IPC wake paths currently call `thread_wake_from_wait_owner_outcome()` while holding their owner locks. The callee `thread_wake_commit()` performs legacy completion arbitration, mutates the blocked syscall frame/state, and calls `thread_enqueue()` before the owner lock is released. `thread_enqueue()` directly mutates the global run queue and has no scheduler lock. This is existing UP-oriented single-owner behavior, not an established SMP-safe scheduler contract.

Consequently, the future multi-owner path must separate (a) owner-locked condition validation and coordinator winner claim from (b) scheduler publication. It needs a bounded, generation-pinned deferred completion handoff; immutable result/retry semantics on queue failure; and scheduler serialization that prevents READY/runqueue visibility until every owner/deadline link is detached. Do not route legacy callbacks through a new deferred path until the single-owner EVENT/IPC regressions prove equivalent behavior. This is a source-backed dependency; no such deferred scheduler path is implemented by this documentation update.


### Exact-head refresh (2026-12-08, commit 75075007504fd6dd144978580dd141445d0abf96)

The source was rechecked after adding the thread-owned coordinated begin/abort helpers, typed-link publication while the thread remains RUNNING, and the registration-level arm gate.

Implemented foundational pieces at this head:

- `thread_wait_registration_begin_coordinated()` creates one generation shared by the thread registration, completion record, and coordinator while the thread remains RUNNING.
- Typed owner links can be attached and published while the coordinated registration is ARMING and the thread has no legacy primary wait tuple.
- `pros_wait_registration_arm()` rejects incomplete publication, mismatched generation/owner metadata, drained links, and repeated arm attempts. The lifecycle test covers incomplete-publication rejection and successful single arm.
- Zero-link coordinated abort remains fail-closed; partial publication must be unwound by the respective owners.
- Exact-head Security Architecture run 48064068073 and Build/Boot run 48064068074 passed. The Build/Boot run includes both ISO QEMU and native BIOS QEMU boot tests.

Still not implemented in production:

- No thread-level arm/recheck/block transaction invokes the registration-level arm gate.
- No post-publication condition-recheck fan-out across actual EVENT/IPC owner adapters.
- No atomic scheduler handoff that prevents READY/runqueue publication until every coordinated owner/deadline link is detached.
- `thread_wake_commit()` still rejects coordinator-bound registrations through the legacy handoff guard; it continues to use the legacy completion record and primary wait tuple.
- EVENT and IPC remain legacy single-owner production backends; no typed multi-owner adapters are wired into their production queues.
- Timeout/deadline queue, deferred worker, guest Windows HANDLE wait syscall, bounded usercopy, Win32 result/LastError mapping, and production WaitAny/WaitAll remain absent.
- Scheduler/runqueue and thread/object registries remain UP-oriented; no SMP safety claim is made.

The new registration-level arm helper is a tested primitive, not a complete scheduler block protocol. In particular, it must not be used by a caller that assumes it also rechecks object conditions, blocks the thread, or arranges deferred wake/drain. Keep PR #767 Draft/Open/Unmerged until the production integration gates above are implemented and exact-head CI passes.


### Exact-head CI confirmation (2026-12-08)

- Documentation/audit head: `04fe7bdce24dd3d498b49837a61cef090d853c53`.
- Security Architecture run `48065516228`: SUCCESS.
- Build/Boot run `48065516221`: SUCCESS. The exact run completed the warnings-as-errors build and both ISO QEMU and native BIOS QEMU boot steps successfully.
- This confirms the audit/documentation head and all code inherited from the previously tested code head. It does not extend the feature boundary: production coordinated multi-owner thread block/wake handoff, atomic multi-object EVENT/IPC registration, timeout/deadline worker, guest wait syscall/usercopy, Win32 result mapping, CPL3 wait stress, SMP support, and physical hardware validation remain open.


### Exact source refresh (2026-12-08, PR head 98bb088fecf855ad02174cba4e178f704355fc85)

The earlier source refresh above predates the coordinated-begin/typed-link groundwork now present at this head. The exact-head audit confirms the following narrower status:

Implemented primitives (not yet a production wait path):

- `thread_wait_registration_begin_coordinated()` begins a generation-bound ARMING registration while the thread remains RUNNING and initializes the matching legacy completion generation.
- `thread_wait_registration_attach_link_with_ops()` and `thread_wait_registration_publish_link_with_ops()` can bind typed per-link metadata, retain an owner, call an all-or-nothing `publish_locked` callback, and account a successfully published link in the coordinator.
- `pros_wait_registration_arm()` verifies the expected link count and publication metadata before transitioning ARMING to PENDING.
- Coordinator claim, drain accounting, retirement primitives and host lifecycle tests exist.

Production integration is still absent:

- EVENT and IPC define no production `pros_wait_owner_ops` adapter and do not call the typed per-link publish helper. Their waiter queues and validators still require the legacy thread-wide `wait_kind / wait_channel / wait_ops` tuple and BLOCKED state.
- There is no production API that begins a coordinated wait, publishes links across multiple EVENT/IPC owners, arms it, rechecks persistent conditions, and commits the scheduler BLOCKED transition as one protocol.
- `thread_wake_commit()` explicitly rejects coordinator-bound registrations through `thread_wait_legacy_handoff_allowed()`; it still claims the legacy `thread->wait_completion` and immediately exposes READY/runqueue state. It does not claim the registration coordinator, drain all links, or defer scheduler publication until detach completes.
- The existing WaitAny/WaitAll bitmap aggregator records readiness/result only. It does not reserve multiple auto-reset objects and atomically consume them for WaitAll.
- Timer code converts Win32 timeout values to absolute ticks, but no production deadline queue or deferred timeout worker is wired to wait registrations.
- No Windows wait syscall, bounded usercopy path, Win32 wait-result/LastError mapping, or CPL3 wait-set integration is present.

Implementation order remains: (1) introduce a thread-owned coordinated wait-set state machine and deferred scheduler handoff without changing legacy behavior; (2) add and test the EVENT per-link adapter; (3) add and test the IPC per-link adapter; (4) implement two-phase all-owner detach and retry-safe completion; (5) add timeout queue/worker; (6) implement atomic WaitAny/WaitAll reservation semantics; (7) add syscall/usercopy/result mapping and CPL3 stress. Every step must cross-check the current branch and active PRs before editing. This is a source audit, not a validation claim. Keep PR #767 Draft/Open/Unmerged.


### Exact source re-audit (2026-12-08, PR head 8b660d7a7d1de4763568a658fe78d8151b503c7d)

This re-audit corrects the older compatibility-audit wording: the current branch **does** contain coordinated registration begin, typed link attach/publication, and registration-level arm primitives. Do not duplicate them.

Confirmed existing functions:
- `thread_wait_registration_begin_coordinated()`: initializes a shared nonzero generation and leaves the thread RUNNING.
- `thread_wait_registration_attach_link_with_ops()` / `thread_wait_registration_publish_link_with_ops()`: retain each owner and publish its typed registration link under that owner's lock.
- `pros_wait_registration_arm()`: transitions the registration coordinator from ARMING to PENDING only after every expected typed link is published.

Still missing from the production thread/scheduler path:
- A thread-level operation that arms the registration, rechecks persistent conditions across every owner, and commits RUNNING to BLOCKED without a lost-wakeup interval.
- A coordinator-aware completion path that claims one immutable result, transitions to DRAINING, detaches every owner/deadline link under each respective owner lock, releases owner references after unlocking, and only then exposes READY/runqueue state.
- A retry-safe deferred handoff for runqueue enqueue failure and owner-detach failure. The existing `thread_wake_commit()` remains legacy-only because `thread_wait_legacy_handoff_allowed()` rejects coordinator-bound registrations.
- Production EVENT/IPC owner adapters and the timeout/deadline worker remain absent. The existing bitmap WaitAny/WaitAll aggregation is not atomic auto-reset object reservation.

Important lock constraint: `pros_wait_owner_ops` has locked callbacks but no generic owner-lock acquisition API. The current owner-locked wake call cannot safely iterate other owners or synchronously detach all links. A backend-specific post-unlock completion handoff and explicit lock-order proof are required before implementing READY publication.

The exact-head Security Architecture and Build/Boot workflows passed on this commit, including ISO and native BIOS QEMU. This is baseline validation only. PR #767 remains Draft/Open/Unmerged.


### Exact-head source refresh (2026-12-08, PR head 694e929454769f40a967f4c941299aad3368d4c0)

The source was re-audited after the latest test-fixture correction and exact-head
CI. The previous section's statement that no thread-level arm/recheck/block
operation exists is now stale. The current branch contains these additional
thread-owned primitives:

- `thread_wait_registration_arm_and_block_coordinated()` validates a complete
  generation-bound link set, arms the coordinator, locks/rechecks each owner
  one at a time, completes synchronously if a condition won during ARMING or
  recheck, and otherwise commits RUNNING to BLOCKED.
- `thread_wait_registration_drain_coordinated()` snapshots one link at a time,
  locks only that owner, validates and detaches its queue entry, clears
  registration metadata, unlocks, then dispatches the deferred owner release.
- `thread_wait_registration_complete_coordinated()` copies the immutable
  coordinator outcome/index into the thread completion record only after
  registration retirement; enqueue failure restores the saved syscall frame
  and leaves the completed registration available for retry.
- The owner-ops contract includes per-link retain/release, locked publication,
  validation, claim, recheck, detach/cancel, and one-owner lock/unlock callbacks.
  The coordinator lifecycle and fake-owner lifecycle/race tests exercise these
  generic primitives.

These are thread-level generic mechanisms and test fixtures, not proof that
production EVENT/IPC use them. Exact production source still shows:

- EVENT queues in `kernel/object.c` validate the legacy
  `wait_kind / wait_channel / wait_ops` tuple and use the legacy
  `pros_thread_wait_ops` table. No production EVENT
  `pros_wait_owner_ops` adapter publishes a coordinated registration link.
- IPC queues in `kernel/ipc.c` likewise validate the legacy primary tuple and
  use the legacy IPC wait callbacks. No production IPC per-link adapter is
  wired into the generic coordinator.
- The generic coordinated arm/drain APIs therefore have no production
  multi-owner EVENT/IPC call path yet. The legacy `thread_wake_commit()`
  remains deliberately fail-closed for coordinator-bound registrations.
- A production backend must still arrange readiness claims and a safe
  post-owner-unlock completion handoff. It must not call the generic drain or
  scheduler enqueue while holding its own owner lock.
- Timeout/deadline ownership, a deferred completion/retry worker, atomic
  WaitAny/WaitAll auto-reset reservation, Windows wait syscall/usercopy/result
  mapping, and CPL3 end-to-end wait stress remain unimplemented.

### Exact-head CI (2026-12-08)

For exact PR head `694e929454769f40a967f4c941299aad3368d4c0`:

- Build/Boot workflow run `48095899888` (run #13865): SUCCESS. Its job
  completed kernel build, exFAT formatter validation, ISO QEMU boot, and native
  BIOS QEMU boot successfully.
- Security Architecture workflow run `48095899898` (run #13352): SUCCESS.

This validates the current source/build/boot baseline. It does not close the
production multi-owner integration gates above. Keep PR #767 Draft/Open/
Unmerged until the production adapters, scheduler handoff, timeout path,
syscall mapping, stress coverage, and final exact-head validation are complete.



### Scheduler retry call-graph audit (2026-12-08, PR head 956ab6b046945cb6c3792e34996c8371f093ea94)

A focused call-graph review of `kernel/thread.c`, `kernel/object.c`, and
`kernel/ipc.c` identifies a remaining liveness gap in the otherwise present
generic coordinated lifecycle:

- `thread_wait_registration_complete_coordinated()` drains the registration,
  verifies coordinator retirement, claims/copies the immutable completion
  outcome, then attempts `thread_enqueue()`. If enqueue fails, it restores
  the saved user syscall frame and leaves the thread BLOCKED with the
  registration already RETIRED and the completion result already claimed.
  This is retryable only if a later trusted caller invokes the completion
  function again.
- The only current production wake/retry route found in the scheduler is the
  legacy `thread_capture_and_retry_wait_frame()` path. It requires a BLOCKED
  thread with nonzero `wait_channel`, a valid legacy `wait_ops` tuple, and a
  USER interrupt frame. A completed coordinated wait has drained its links
  and deliberately has no legacy primary tuple, so this path cannot retry it.
- EVENT and IPC contain no calls to the coordinated completion API and no
  production `pros_wait_owner_ops` adapters. The generic drain/complete path
  does not dispatch `pros_wait_owner_ops.retry`; that callback currently has
  no demonstrated production retry caller for coordinated completions.
- If an owner detach/validation fails during coordinated drain, the function
  returns an error with the coordinator in DRAINING and the remaining links
  retained. This is safe fail-closed behavior, but a production retry dispatcher
  must arrange another attempt without relying on an unrelated owner signal.
- The global run queue is directly mutated by `thread_enqueue()`; the current
  scheduler implementation is UP-oriented and does not establish an SMP-safe
  scheduler lock contract.

Therefore do not treat the comment "enqueue failure is retryable" as proof of
automatic liveness. The immutable result is preserved, but production retry
delivery is not wired. Before EVENT/IPC adapters are enabled, implement a
scheduler-owned deferred completion/retry mechanism with generation-pinned
thread lifetime, bounded work processing, explicit retry ownership for both
DRAINING and RETIRED states, and a no-lost-wakeup rule when work is queued
while the worker is running. Queue publication must happen only after every
owner/deadline link is detached. Add deterministic tests for (1) enqueue
failure followed by automatic retry without another signal, (2) detach failure
followed by automatic drain retry, (3) repeated retry without double release,
(4) thread teardown racing queued work, and (5) queue saturation/fail-closed
behavior. Keep legacy EVENT/IPC retry semantics unchanged until those tests
pass.

This is an audit/design update only. No scheduler source or production adapter
was changed by this commit.


### Existing deferred-work infrastructure audit (2026-12-08, PR head 91ab42062e78f27678835af892919c8e916a9d45)

A repository directory and call-site audit checked `kernel/`, `kernel/include/`,
`kernel/timer.c`, `kernel/include/timer.h`, `kernel/thread.c`, and the
coordinator lifecycle tests before proposing a new worker.

Findings:

- The kernel source directory has `thread.c` and `timer.c`, but no existing
  scheduler/workqueue/deferred-work implementation file. The timer interface
  exports monotonic ticks, checked deadline conversion, timer dispatch, and
  preemption counters; it has no callback/deadline queue or worker API.
- `timer_dispatch()` only advances `ticks` and `irq_count`. It does not
  execute callbacks or schedule deferred work. `timer_should_preempt()`
  requests a preemption every ten ticks, but that is only a context-switch
  request, not a worker dispatch mechanism.
- `thread_schedule()` and `thread_schedule_interrupt()` operate the global
  run queue directly. `thread_enqueue()` can fail and has no independent
  deferred-completion queue or scheduler lock. No dedicated kernel worker
  with a proven lifetime and shutdown protocol was found in the audited
  paths.
- `thread_wait_registration_complete_coordinated()` is synchronous. After
  coordinator retirement it claims/copies the immutable result and, for a
  BLOCKED thread, immediately attempts READY/runqueue publication. If
  `thread_enqueue()` fails, it restores the syscall frame and returns an
  error while retaining the retired registration/result for a caller-driven
  retry. No autonomous retry enqueue or worker notification occurs there.
- The current owner-ops `retry` callback is not a scheduler deferred-work
  queue. Calling it while holding an owner lock would risk re-entry, and
  calling it after dropping the lock requires a pinned registration/generation
  and an explicit lifetime handoff.

Implementation constraints before coding:

1. Do not run arbitrary completion, owner detach, allocation, or object
   finalizers inside the PIT IRQ handler. IRQ work should be bounded and
   limited to publishing a preallocated work token / setting a pending bit.
2. The retry token must pin the thread and generation before it becomes
   visible. A stale token must be rejected without dereferencing reclaimed
   registration or owner storage.
3. Use a bounded preallocated queue (or an equivalent proven per-thread
   pending slot) with explicit FULL handling. Queue-full must preserve the
   immutable completion and guarantee a later retry trigger; silently dropping
   work is forbidden.
4. A single worker consumer must be serialized against itself. If a producer
   publishes while the consumer is clearing its pending state, the queue must
   remain observable and trigger another pass (no lost-wakeup window).
5. DRAINING retries resume at the first still-linked entry and release each
   retained owner exactly once after its owner lock is dropped. RETIRED retries
   repeat only scheduler publication; they must not drain or release owners a
   second time.
6. READY/runqueue visibility is the final step, after all owner and deadline
   links are detached and the coordinator is RETIRED. A failed enqueue leaves
   the same immutable outcome/index and original syscall frame available.
7. Worker startup, worker stack ownership, process/address-space policy,
   interrupt/preemption policy, shutdown/termination, and runqueue interaction
   require explicit tests and a lock-order proof before the worker is enabled.

This is an evidence-backed design audit, not an implementation. No new worker,
queue, timer callback, or scheduler behavior was added. Production EVENT/IPC
adapters remain blocked on this prerequisite.


### Thread lifetime and scheduler execution-context audit (2026-12-08)

The follow-up source audit inspected `kernel/thread.c`, `kernel/include/thread.h`,
`kernel/process.c`, and the scheduler/bootstrap sections of `kernel/kernel.c`.

Verified lifecycle properties:

- The scheduler registry is a singly linked list of caller-owned
  `struct pros_thread` records. Thread initialization publishes the record in
  `thread_registry`; process and kernel reap paths unlink it.
- Thread waitable objects are refcounted. Process-thread reaping rejects
  outstanding references for non-pool storage and requires the process-owned
  pool/anchor lifetime rules for owned storage. Kernel-thread reaping requires
  exactly the scheduler-owner reference (`refcount == 1`). Thus a future
  deferred token can use a retained thread-object reference as a lifetime pin,
  but it must acquire that reference before publishing the token and release
  it exactly once after completion/cancellation.
- The generation must be captured together with that reference. On worker
  dequeue, compare the captured generation and the thread's current
  registration/completion state before touching wait links. A retained object
  reference alone does not authorize using a stale generation.
- `thread_manager_selftest_reset()` and process/kernel reaping currently assume
  no outstanding deferred work. They must be extended to reject or drain
  queued/in-flight tokens before registry reset, stack release, or object-owner
  release.
- `kernel.c` has an established kernel-thread creation example for the CPL3
  spawn/reap test worker (`thread_init_kernel` + `thread_enqueue`), but this
  worker is test-scoped and terminates; it is not a general-purpose deferred
  work service. A production worker needs explicit boot ordering, static
  lifetime, wake/sleep protocol, shutdown policy, and queue ownership.

Scheduler execution-context findings:

- `thread_enqueue()`, `thread_dequeue()`, `thread_remove_queued()`, and
  `thread_schedule()` mutate the global run queue without acquiring an
  internal scheduler lock or disabling interrupts themselves. Callers must
  provide the established UP interrupt-exclusion discipline. This is not an
  SMP-safe scheduler contract.
- `thread_schedule_interrupt()` is reached from interrupt scheduling and
  includes frame capture, wait retry, run-queue selection, address-space
  switching, and possible interruptible parking. It is not a safe place to
  invoke arbitrary owner callbacks, heap allocation, object finalizers, or
  potentially blocking cleanup.
- The current timer dispatch increments counters only; it does not dispatch a
  work queue. A timer tick may become a bounded notification source, but it
  must not perform the deferred drain itself.
- A scheduler-owned work queue therefore needs two distinct contexts:
  producer-side bounded publication (with IRQ exclusion and an already-held
  thread reference), and consumer-side worker execution on a dedicated
  kernel stack. Owner callbacks must run without a scheduler queue lock held;
  owner locks must never be nested with each other or acquired while holding
  the scheduler queue lock.

Required implementation sequence (do not skip):

1. Define a fixed-capacity token pool and explicit states
   FREE -> QUEUED -> RUNNING -> (QUEUED retry | FREE), with a single token per
   thread-generation and a separate in-flight pin.
2. Prove enqueue/coalesce/consumer-clear ordering with IRQ exclusion so a
   producer racing the worker's final empty check cannot lose a notification.
3. Add a kernel worker with static record storage and a kernel-owned stack;
   its idle transition must be atomic with the pending-work check. Do not use
   busy polling and do not borrow a process address space.
4. Keep DRAINING tokens queued until every remaining link is detached and its
   retained owner release has been dispatched once. Keep RETIRED tokens queued
   only for retrying immutable completion publication; never re-run owner
   release for RETIRED.
5. Before unlink/reap/reset, prove there are no queued or running tokens for
   the thread. If cancellation cannot prove this, teardown fails closed.
6. Add deterministic host tests for queue full, duplicate producer, producer
   racing worker idle, stale generation, owner-detach failure/retry, enqueue
   failure/retry, thread reap racing a token, and exactly-once thread/owner
   reference release.

No source-level worker or queue was added in this audit. The implementation is
still gated on the above token state machine and its deterministic tests.



### Kernel worker sleep/wakeup feasibility audit (2026-12-08)

A focused call-graph check tested whether the deferred-completion worker must introduce
a new scheduler sleep primitive. The existing EVENT path provides a possible
kernel-thread parking mechanism, but it is not yet a proven workqueue protocol.

Source-backed facts:

- `thread_init_kernel()` creates a supervisor-only thread with an owned kernel
  stack, no process/address-space owner, and a refcounted THREAD object.
  `thread_process_runnable()` explicitly treats a kernel-owned thread with
  `process == NULL` as runnable.
- `object_event_wait_block()` obtains `thread_current()` while holding the
  object IRQ lock, checks the event's persistent signaled state, and either
  consumes an auto-reset signal or registers the current thread as BLOCKED
  with the production EVENT waiter queue. The EVENT object retains a strong
  reference for the registration.
- EVENT wake calls `thread_wake_from_wait_owner_outcome()`, which reaches
  `thread_wake_commit()`. That path accepts a process-less kernel thread
  because it is scheduler-runnable; with `blocked_syscall == 0`, it does not
  require or rewrite a USER interrupt frame. It can publish the kernel worker
  to the normal run queue.
- The scheduler's interrupt idle loop is already interruptible (`sti; hlt`)
  when no runnable thread exists. A dedicated kernel worker can therefore be
  scheduled after an EVENT wake without running owner callbacks in PIT IRQ
  context.

Candidate no-lost-wakeup protocol to validate before implementation:

1. Use one queue lock to serialize token enqueue/dequeue and the worker's
   final empty check.
2. Producer: acquire a thread-generation pin; under the queue lock publish or
   coalesce the token; release the queue lock; then set a dedicated
   manual-reset kernel EVENT.
3. Worker: drain bounded batches; when apparently empty, acquire the same
   queue lock, recheck emptiness, reset the EVENT while still holding that
   queue lock, then release it. Only then call
   `object_event_wait_block()`.
4. If a producer queues after the worker's empty/reset critical section, its
   subsequent EVENT set remains visible to the wait operation or wakes the
   already-blocked worker. If it queues before the final empty check, the
   worker sees the token and does not park. A producer that sets after the
   worker has already drained its token may cause a harmless spurious wake.
5. The producer must never call EVENT set while holding the workqueue lock;
   the worker must never hold the workqueue lock while blocking or running
   owner callbacks. Lock order and IRQ-state behavior require deterministic
   tests, not just this interleaving argument.

Important limitations:

- This proves only that an existing EVENT-backed kernel-thread park/wake
  mechanism appears available for a worker. It does not prove the queue/event
  protocol, lock order, static worker startup, token-pool saturation behavior,
  cancellation, teardown, or SMP safety.
- `thread_manager_selftest_reset()`, `thread_reap_kernel()`, and process
  reap paths currently know nothing about work tokens. They must reject
  teardown while a token is QUEUED or RUNNING and verify the worker's own
  EVENT registration is detached before its static resources are reset.
- Do not implement a worker by calling `object_event_wait_block()` while
  holding the workqueue lock, and do not perform token drain, owner detach,
  finalization, allocation, or arbitrary callbacks from `timer_dispatch()`
  or the PIT IRQ handler.
- The scheduler/runqueue remains UP-oriented. This candidate protocol makes
  no SMP claim.

Next implementation gate: add a host-model queue/event state-machine test for
producer-before-empty-check, producer-between-reset-and-block, producer-after-
block, delayed EVENT set, duplicate producer coalescing, queue saturation,
worker retry, and teardown-vs-in-flight token. Only after these deterministic
tests pass should the static kernel worker be added. No worker or scheduler
source was changed by this audit.


### Post-owner-lock notification gate (2026-12-08, exact head `7b16bcee829c7e0d4222ec07d0bc13afc654dacc`)

A second focused call-graph audit found a constraint that must be resolved before
connecting the deferred worker's persistent EVENT:

- `object_event_set()` holds the global `object_handle_lock` while it calls
  `event_wake_waiters_locked()`. That helper calls
  `thread_wake_from_wait_owner_outcome()` before the EVENT lock is released.
- The existing legacy wake path can reach `thread_wake_commit()` and
  `thread_enqueue()` inside that owner-locked call chain. The lock is global
  to object operations, so calling `object_event_set()` recursively from this
  path would deadlock; it is not a valid worker-notification callback.
- A coordinated wake producer may publish/coalesce a generation-pinned token
  while holding one owner lock, but it must only mark notification pending
  there. The outermost owner operation must issue the persistent worker
  notification after releasing the owner lock. IPC and timeout producers need
  the same explicit post-unlock contract.
- The worker's queue-empty check/reset protocol must remain serialized with
  token publication. A post-unlock notifier may run late or be duplicated;
  correctness must come from the persistent event plus queue recheck, not
  from one notification per token.

Required implementation gate before enabling a production worker:

1. Define a bounded, allocation-free post-owner-unlock notification handoff
   that cannot lose a wake if producers coalesce while the worker is parking.
2. Enumerate every EVENT, IPC, cancellation, and future timeout producer and
   prove each outermost path drains its notification obligation after unlocking.
3. Add lock-order and lost-wakeup tests for producer-under-owner-lock,
   delayed post-unlock notify, duplicate notify, worker final-empty/reset race,
   and queue saturation.
4. Keep the existing legacy EVENT/IPC callback path unchanged until separate
   regression coverage proves equivalence.

This is a source-backed integration constraint, not a production implementation
or SMP-safety claim. The worker, production per-link adapters, and timeout
queue remain unimplemented.


### Post-owner-unlock host-test result (2026-12-08, test commit 5f81801032587bedf746d1aceed55ae065f03b83)

The existing `wait_coordinator_lifecycle_test.c` already exercises queue
coalescing, persistent EVENT signaling, worker final-empty/reset/park
interleavings, delayed notification, queue saturation/retry, stale generation,
and teardown pins. Those cases remain in that existing test and were not
duplicated.

The separate `post_unlock_handoff_test()` in
`tests/wait_completion_race_test.c` is intentionally narrower: it verifies
that producer callbacks running under an owner lock only mark a pending
notification, multiple producer marks coalesce, and the outermost caller
drains the obligation only after releasing the owner lock. A repeated drain
with no pending obligation is harmless.

This remains a host-model contract test. It does not implement the production
deferred worker, prove production EVENT/IPC call-site coverage, or establish
SMP safety. The production owner adapters and every outermost notification
drain path remain required before the worker can be enabled.


### Atomic block-and-switch source gate (2026-12-08, exact head 368e74101a45835161c19093ca9712f82a67d97f)

A focused source audit inspected `kernel/thread.c`,
`kernel/context_switch.asm`, `kernel/include/thread.h`,
`kernel/object.c`, and `kernel/timer.c`.

Verified facts:

- `thread_block_with_ops()` publishes the legacy owner registration and
  changes the current thread from RUNNING to BLOCKED. It does not select a
  successor or switch stacks.
- `object_event_wait_block()` executes under the EVENT IRQ-exclusion
  discipline, registers the current thread, then restores the saved IRQ flags
  and returns to its caller. It does not invoke a scheduler switch.
- `thread_schedule()` dequeues a runnable successor and updates scheduler
  state/address-space/kernel-stack ownership. It does not disable interrupts
  internally and returns `-1` when no runnable successor exists.
- `thread_schedule_preempt()` calls `thread_schedule()` and then
  `thread_context_switch()` when the selected thread differs. It also does
  not provide its own IRQ exclusion, does not require the outgoing thread to
  be BLOCKED, and has no explicit no-successor recovery for a caller that has
  already published a blocking registration.
- `thread_context_switch()` saves the outgoing callee-saved context, RSP and
  RFLAGS, restores the incoming context and RFLAGS, then returns on the
  incoming stack. It is a cooperative context switch primitive, not by itself
  an atomic block operation.
- `thread_schedule_interrupt()` has a separate interrupt-frame/IRET path and
  parks on the bootstrap stack when there is no successor. That path must not
  be called as a normal C blocking primitive.
- `timer_dispatch()` only advances counters; it does not provide deferred
  worker dispatch.

Consequences for the next implementation:

1. Do not simply call `thread_schedule_preempt()` after
   `object_event_wait_block()`: a wake may already have changed the outgoing
   thread to READY and queued it, and a no-successor return can leave a
   registered waiter executing on a BLOCKED thread.
2. The block-and-switch contract must hold IRQ exclusion continuously across
   the final BLOCKED-state check and scheduler selection. It must distinguish
   (a) still BLOCKED, (b) already woken and queued, and (c) no successor.
3. The no-successor case needs an explicit safe policy before production use:
   a permanent idle thread, a guaranteed runnable scheduler service, or a
   fully specified rollback/cancel path that detaches the just-published
   registration before returning the caller to RUNNING. Do not silently
   return to a BLOCKED caller.
4. The wake-before-switch case must not enqueue the currently executing thread
   and then continue executing it as if its state were RUNNING. Define and
   test whether to consume the queued wake by removing the current thread from
   the run queue and restoring RUNNING, or to switch away and later resume it.
5. Add deterministic tests for wake-before-switch, wake-after-switch,
   no-successor rollback/idle behavior, IRQ-state restoration on both sides
   of a context switch, and enqueue/address-space-switch failures.
6. Keep this helper UP-only under the existing IRQ exclusion model. Do not
   claim SMP safety.

No scheduler source was changed by this audit. The atomic block-and-switch
primitive remains a production prerequisite, and the deferred worker must not
be enabled until the no-successor and wake-before-switch cases are resolved.


### Scheduler handoff exact-source confirmation (2026-12-08, PR head a32ce75fa0d2f2e772298654b730b06ca693b829)

A fresh source scan checked the current kernel/thread.c, kernel/object.c,
kernel/timer.c, kernel/context_switch.asm, and kernel/syscall.c after the
atomic block-and-switch gate above.

Additional exact-source facts:

- thread_schedule_preempt() has one occurrence in kernel/thread.c: its
  definition. There are no production call sites. It is not an established
  blocking/wait handoff API.
- The cooperative scheduler's no-successor behavior is still a plain
  -1 from thread_schedule(). The interrupt scheduler has a separate
  bootstrap-stack sti; hlt park path when no eligible thread exists, but
  there is no dedicated idle thread or resumable cooperative idle context.
- object_event_wait_block() disables interrupts through the object lock,
  checks/consumes persistent signal state, retains the EVENT object,
  publishes a legacy single-owner BLOCKED registration, then restores the
  prior IRQ flags and returns. It does not call a scheduler or context switch.
- thread_context_switch() restores the incoming thread's saved RFLAGS with
  popfq; therefore an atomic C block path must define exactly which saved IF
  state is carried into the outgoing continuation and must not assume that
  disabling interrupts in the caller automatically persists across the switch.
- The syscall IPC receive path rejects blocking when thread_has_runnable()
  is false, but that precheck is not a general scheduler fallback and does not
  provide a reusable block-and-switch contract for EVENT or future wait sets.
- timer_dispatch() remains tick/counter-only. No deferred completion or
  timeout work is dispatched there.

This confirms the previous gate rather than satisfying it. Do not wire
object_event_wait_block() to thread_schedule_preempt() and do not create a
worker on the assumption that the interrupt idle loop is a cooperative
scheduler continuation. The next production design must provide an explicit
atomic scheduler handoff with a defined no-successor policy and deterministic
wake-before-switch/IRQ-state tests. No scheduler source changed in this audit;
the deferred worker and production coordinated EVENT/IPC adapters remain
disabled.


### Cooperative scheduler and regression coverage refresh (2026-12-09, exact head cfc47c58f2f172ee5ef0a63b5afd3803cbd30d38)

Re-audited the cooperative scheduler, queue primitives, context-switch assembly,
and boot scheduler rollback tests before proposing a new helper.

Confirmed implementation details:

- thread_irq_save() captures RFLAGS and executes CLI; thread_irq_restore()
  restores the complete captured flags. These helpers are private to
  kernel/thread.c.
- thread_enqueue(), thread_dequeue(), and thread_remove_queued() do not
  provide internal IRQ exclusion. They mutate the global doubly-linked run
  queue and must be called under a caller-established UP exclusion discipline
  whenever interrupt scheduling can race them.
- thread_schedule() dequeues until it finds an eligible candidate, then queues
  the outgoing thread only if its state is RUNNING. It changes address-space
  and kernel-stack ownership before publishing current_thread and RUNNING.
  If there is no candidate it returns -1 immediately. If enqueue, kernel-stack
  activation, or address-space activation fails, it attempts to restore queue,
  current-thread, and stack ownership state.
- The existing boot scheduler rollback regression already exercises failed
  address-space activation and verifies the outgoing thread remains RUNNING,
  the candidate remains READY/queued, the current process remains unchanged,
  and RSP0 is restored. Do not add a duplicate CR3-failure test.
- thread_context_switch() saves the outgoing RFLAGS after the caller enters
  the primitive and restores the incoming thread's saved RFLAGS before its
  continuation returns. A future atomic block wrapper must keep the caller's
  original flags in its own continuation and restore them only after that
  continuation resumes; merely calling CLI before switching does not make
  IF stay clear on the incoming thread.
- thread_schedule_preempt() remains an unreferenced helper definition; it
  calls thread_schedule() without acquiring IRQ exclusion and returns -1
  without a recovery path if there is no successor.

Coverage gap and implementation consequence:

- Existing boot tests cover run-queue admission/dequeue, scheduler rollback,
  address-space switch failure, and interrupt-driven frame scheduling. They
  do not exercise a production cooperative BLOCKED-thread block-and-switch
  transaction, wake-before-switch with the actual wait registration path,
  or a safe no-successor return for such a transaction.
- The wake-before-switch queue mechanics can be made coherent if the wake
  publishes READY/queue state before the scheduler selection while IRQs are
  excluded: the selector either dequeues the same thread and restores it as
  RUNNING, or selects another thread while the woken thread remains queued.
  This is a design observation, not yet a tested wait-path guarantee.
- The no-successor case remains decisive: cooperative thread_schedule()
  returns -1, while the interrupt scheduler's idle park uses the bootstrap
  interrupt frame and is not a cooperative continuation. No generic
  block-and-switch wrapper may return to a thread whose wait registration
  remains BLOCKED. A dedicated idle continuation or fully proven rollback
  that detaches the published wait is still required.
- Do not duplicate the existing address-space rollback test. Add only focused
  tests for actual block/wake sequencing, no-successor policy, and saved IF
  behavior once the production API and its rollback contract are selected.

No scheduler source or test was changed by this audit. The atomic wait handoff,
deferred worker, and production coordinated EVENT/IPC adapters remain gated.

### Cooperative idle-continuation feasibility correction (2026-12-09, exact head ea70809fef98327e14f919823dcf5eaeafbaaadd)

A focused source audit tested whether merely adding an always-runnable kernel idle thread
would solve the cooperative block-and-switch no-successor case.

Exact-source observations:

- `thread_init_kernel()` can create a supervisor-only thread with an owned kernel
  stack and an initial cooperative context. `thread_bootstrap()` invokes its
  entry function and marks it DEAD if that function returns.
- `thread_schedule()` selects from the ordinary run queue and
  `thread_context_switch()` restores the saved cooperative `context.rsp`
  and `context.rflags`.
- The interrupt scheduler is a distinct resume mechanism. It captures the
  interrupted state in an interrupt frame and returns
  `next->interrupt_frame` for IRETQ; it does not convert that interrupt frame
  into the cooperative `context.rsp` continuation.
- Therefore, an idle kernel thread that is preempted through the interrupt
  scheduler may later be selected by the cooperative scheduler, which would
  restore its older cooperative stack instead of the saved interrupt frame.
  A simple permanently runnable idle thread is not sufficient while the two
  resume paths remain independently selectable.
- The existing interrupt idle path parks on the bootstrap stack with
  `sti; hlt`; it is not a resumable cooperative thread continuation.

Design consequence:

1. Do not add an idle thread as a superficial fix or allow cooperative and
   interrupt scheduling to resume the same thread through incompatible saved
   contexts.
2. A valid idle design must unify resume selection (including a tagged
   cooperative-vs-IRET continuation), or provide a dedicated idle continuation
   that cannot be resumed through the wrong path and has a complete ownership,
   stack, startup, and teardown contract.
3. The alternative rollback path remains blocked until a safe mechanism can
   detach every published owner/deadline link without violating owner-lock
   ordering; the current owner-ops API does not provide a generic unlocked
   multi-owner detach transaction.
4. Add focused tests for idle preempt/resume across both scheduler entry paths,
   saved IF restoration, and no-successor block rollback before enabling any
   production block-and-switch caller.

This is a design-gate clarification only. No scheduler source, test, or runtime
behavior changed; no SMP-safety claim is made. Keep the deferred worker and
production coordinated EVENT/IPC adapters gated.

### Unified continuation dispatch gate (2026-12-09, exact head 60244faeb91dfa7849336b7ff774d78585ab35e3)

A second exact-source pass traced both assembly return paths and the public
cooperative preemption wrapper.

Source-backed findings:

- `thread_context_switch()` in `kernel/context_switch.asm` saves/restores only
  the cooperative callee-saved register set, saved RSP, and saved RFLAGS, then
  returns through the cooperative stack.
- `thread_schedule_interrupt()` returns a pointer to a complete saved
  `pros_interrupt_frame`. The syscall and timer stubs in `kernel/idt.asm`
  restore RAX..R15 and finish with `iretq`; switched frames do not contain
  the timer's synthetic vector/error pair.
- `thread_schedule()` selects from the shared run queue but does not classify
  a candidate by its saved continuation format before selecting it.
- `thread_schedule_preempt()` calls `thread_schedule()` and then
  `thread_context_switch()`; it has no IRQ-save/restore critical section and
  no interrupt-frame dispatch branch.
- Consequently, the same run queue currently admits threads whose next valid
  continuation may be a cooperative `context.rsp` or an interrupt
  `interrupt_frame`, while the cooperative preemption wrapper assumes the
  former. A thread last interrupted and saved through the IRET path must not
  silently be resumed through the cooperative return path.

Required architecture before enabling cooperative wait handoff:

1. Define one explicit, validated continuation discriminator per thread
   (for example COOPERATIVE_CONTEXT versus INTERRUPT_FRAME). It must be
   updated atomically with the saved continuation and cleared/replaced only
   after the corresponding resume path has consumed it. A non-NULL pointer
   alone is not a sufficient discriminator.
2. Route every scheduler entry point through a single selection/dispatch
   contract. A candidate with an interrupt-frame continuation must be
   resumed through an IRET-capable restore path; a cooperative continuation
   must use the cooperative restore path. No entry point may dequeue a
   candidate and then assume a different continuation format.
3. Preserve the existing frame ABI exactly: the IRQ timer's vector/error
   prefix is absent from saved thread frames; CPL0 IRET consumes the three
   privilege-return words, while CPL3 consumes the five-word tail. Preserve
   register state, CR3, TSS RSP0, and saved IF semantics on both paths.
4. Make scheduler/run-queue selection and continuation publication one
   UP-safe IRQ-excluded transaction. This is not an SMP design; any future
   SMP support requires separate scheduler/owner locking and lifetime proof.
5. Keep no-successor handling explicit. A BLOCKED caller may not return to its
   wait syscall continuation. Either a fully detached rollback restores it to
   RUNNING before return, or a proven idle continuation receives control and
   guarantees a later dispatch. Do not use the bootstrap `sti; hlt` loop as
   though it were a resumable thread context.

Required regression matrix before implementation is enabled:

- Cooperative A -> cooperative B -> A preserves callee-saved registers and
  the original IF bit, including initially-disabled IF.
- Interrupt-preempted A -> cooperative scheduler request never restores A
  through the wrong format; both continuation formats resume correctly.
- Cooperative block with no successor never returns to the blocked caller;
  wake-before-switch and wake-after-park each make exactly one valid resume.
- Timer/syscall IRET restore preserves GPRs, frame kind, CPL0/CPL3 tail,
  CR3, and TSS RSP0.
- Candidate enqueue/dequeue, outgoing requeue, and failed stack/CR3 switch
  leave exactly one authoritative continuation and consistent queue state.
- Reap/reset reject any thread with a queued, running, or saved continuation
  token and never release a stack still referenced by either restore path.

Implementation is intentionally deferred: the current tests do not establish
this unified continuation contract, and changing only
`thread_schedule_preempt()` or adding an idle thread would leave the shared
run-queue mismatch unresolved. No runtime behavior or scheduler source changed.

### Continuation-tag semantics and mixed-dispatch hazard (2026-12-09, exact head afc5fcfebe291aad42df6d9bab74076a685d59ca)

A targeted follow-up distinguished the existing interrupt-frame privilege tag from
the missing scheduler continuation-kind tag. This prevents duplicating a field
that already exists while retaining the dispatch gate above.

Exact source blobs audited:

- `kernel/thread.c`: `7ba53446f9d7fbacd196aea4c41c0451cdf3bf70`
- `kernel/include/thread.h`: `d0c285adfe68ae7ef5cbe3b201dc4d33d1e9bf55`
- `kernel/context_switch.asm`: `60e678dabb1f8ccd27dec370a7017b55f4d47bf3`

Findings:

1. `pros_thread.interrupt_frame_kind` already exists, but it is only the
   privilege/selector class of an IRET frame: NONE, KERNEL, or USER. It does
   **not** identify whether the thread's authoritative saved continuation is
   the cooperative `context.rsp` or an interrupt `interrupt_frame`. Do not
   add a second privilege-class field or mislabel this existing field as the
   complete continuation discriminator.
2. `thread_capture_and_retry_wait_frame()` publishes the IRET pointer and
   privilege tag together. Several lifecycle/reset paths clear both to
   NULL/NONE. This makes the pair useful for validating IRET storage, but it
   still does not describe a cooperative context's validity or ownership.
3. `thread_schedule()` selects a shared-runqueue candidate without checking
   whether its authoritative saved continuation is cooperative or IRET.
   `thread_schedule_preempt()` then unconditionally calls
   `thread_context_switch()` when the selected thread differs.
4. `thread_schedule_interrupt()` has a distinct restore policy: it returns a
   candidate's saved IRET frame when present, otherwise synthesizes a
   first-run kernel IRET frame at the top of the candidate's owned stack.
   There is no branch that recognizes and resumes an already-saved cooperative
   continuation. Therefore a previously cooperative-suspended thread must not
   be allowed to reach this IRET-only candidate restore path.
5. Conversely, a thread with a saved interrupt frame must not be sent through
   `thread_context_switch()`, which restores `context.rsp` and returns through
   a cooperative stack. A non-NULL interrupt frame is a useful positive IRET
   marker, but NULL alone cannot distinguish a first-run thread from a
   cooperative-suspended thread.

Implementation gate (refines, does not replace, the unified dispatch gate above):

- Introduce one authoritative continuation-kind state with at least
  FIRST_RUN, COOPERATIVE, and INTERRUPT_FRAME variants; keep
  `interrupt_frame_kind` solely for KERNEL/USER IRET privilege validation.
- Publish the continuation kind in the same IRQ-excluded scheduler transaction
  as the saved RSP/frame and outgoing/incoming runqueue state. Define exactly
  when a consumed IRET frame transitions to a new cooperative state (or vice
  versa); do not infer the transition from a pointer being NULL.
- Candidate selection must reject or route a continuation incompatible with
  the active restore mechanism before changing current_thread, CR3, or TSS
  RSP0. First-run synthesis is legal only for FIRST_RUN, never as a fallback
  for a cooperative-suspended candidate.
- Add mixed-path tests: cooperative-saved candidate selected by timer/syscall
  dispatch; IRET-saved candidate selected by cooperative dispatch; first-run
  candidate through each permitted entry; rollback after queue, CR3, and stack
  activation failures; frame-kind/tag corruption; and preservation of IF,
  CR3, TSS RSP0 and stack ownership.

No scheduler source or tests changed in this documentation refinement. The
production continuation discriminator and unified dispatcher remain
unimplemented. Scheduler/runqueue remains UP-oriented; no SMP-safety claim is
made.

### First-run stack-frame aliasing gate (2026-12-09, exact head ecba0f105687435145e37ccc18a14e51550c371d)

A further startup-path audit found that a generic FIRST_RUN continuation tag
would still be insufficient unless it also identifies which initial restore
mechanism owns the thread's first stack image.

Exact-source blobs:

- `kernel/thread.c`: `7ba53446f9d7fbacd196aea4c41c0451cdf3bf70`
- `kernel/context_switch.asm`: `60e678dabb1f8ccd27dec370a7017b55f4d47bf3`
- `kernel/kernel.c`: `6830da27ba43fe436a8d96c79439c50d38a0e12e`
- `kernel/include/thread.h`: `d0c285adfe68ae7ef5cbe3b201dc4d33d1e9bf55`
- `kernel/idt.asm`: `f33a54c2ea586312bef6cf70cbfcfbd9f37eca71`

Findings:

1. `thread_initialize()` constructs a cooperative startup stack by placing
   seven qwords (six restored callee-saved registers plus the return address)
   below `kernel_stack_top`; it publishes that address as `context.rsp`.
   The first cooperative restore enters `thread_start_trampoline`, which calls
   `thread_bootstrap()`.
2. `thread_schedule_interrupt()` independently synthesizes a 160-byte
   `pros_interrupt_frame` at `kernel_stack_top - sizeof(frame)` when a
   candidate has no saved interrupt frame.
3. The cooperative startup image occupies
   [`kernel_stack_top - 56, kernel_stack_top`); the synthesized IRET image
   occupies [`kernel_stack_top - 160, kernel_stack_top`). These ranges
   overlap. Synthesizing the IRET image over a thread whose cooperative
   startup `context.rsp` is still authoritative overwrites that startup
   context; later cooperative restore would consume corrupted stack data.
4. The bootstrap CPL3 path in `kernel.c` explicitly performs
   `thread_schedule()` followed by `thread_context_switch(0, ...)` to enter
   the cooperative trampoline. The timer and syscall assembly stubs instead
   dispatch through `thread_schedule_interrupt()`. These are distinct
   first-entry mechanisms, not interchangeable ways to consume one generic
   FIRST_RUN image.
5. The complete repository tree audit's runtime entry paths are the timer
   and syscall interrupt stubs; the cooperative preemption wrapper remains
   without a production caller in the inspected kernel source. The direct
   `thread_context_switch(0, ...)` call in `kernel.c` is an explicit
   bootstrap handoff, not evidence that arbitrary runtime threads can be
   resumed cooperatively.

Required refinement before implementation:

- Represent startup ownership explicitly: e.g. distinct
  FIRST_RUN_COOPERATIVE and FIRST_RUN_IRET states (or an equally strong
  startup-dispatch field), in addition to saved COOPERATIVE and
  INTERRUPT_FRAME continuations.
- A scheduler entry may consume only the startup image it owns. The IRET
  scheduler must never synthesize over a cooperative startup stack; the
  cooperative restore must never consume a stack after an IRET frame has
  overwritten it.
- Define the one-way transition from first-run image to saved continuation
  only after the first restore has actually committed. Failed enqueue,
  CR3, or TSS RSP0 activation must leave the original startup image and tag
  authoritative.
- Add guard/canary tests proving the two frame ranges, first-run dispatch
  ownership, no accidental overlap writes, and rollback/retry without losing
  the original startup continuation.

No scheduler source, assembly, or test was changed. This is a source-backed
design-gate correction; the continuation discriminator must distinguish
startup mechanism as well as the later saved continuation format. UP-only;
no SMP-safety claim.


### Deterministic first-run stack-alias reproducer (2026-12-09, source head 4860c558a0e798ec5fc3ed2214070deaf39d5aa6)

Added a host-side canary reproducer before changing scheduler behavior:

- `tests/thread_first_run_stack_alias_test.c` uses the production
  `pros_interrupt_frame` ABI from `kernel/include/thread.h` (160 bytes)
  and models the seven-qword cooperative startup image built by
  `thread_initialize()`.
- It places the IRET frame at the current production offset
  `stack_top - sizeof(frame)`, proves that all seven cooperative startup
  qwords are overwritten, and checks a lower guard qword remains intact.
- `scripts/test_thread_first_run_stack_alias.sh` also cross-checks the
  production stack construction, interrupt-frame size, and assembly pop /
  trampoline ABI. The Build/Boot workflow's timer/stack test stage runs it;
  CI path classification selects that stage for either new test file.
- This is deliberately a passing reproducer of the existing defect, not a
  claim that the overlap has been fixed. It is a baseline regression fixture
  to be inverted into non-overlap/dispatch-ownership assertions when the
  production continuation state and restore transaction are implemented.
- No scheduler C or assembly behavior changed. Mixed continuation dispatch,
  failure rollback, IF/CR3/TSS preservation and first-run ownership remain
  production blockers. Scheduler/runqueue remains UP-oriented; no SMP claim.


### First-run stack alias fix and non-overlap regression (2026-12-09, exact source head 623ac361cfce7f1e5766c0494f49df9e9acc2584)

The previous host test reproduced the overlap in the old layout. The production
first-IRET frame placement is now moved immediately below the seven-qword
cooperative startup image:

- The cooperative image remains `[stack_top - 56, stack_top)`.
- The 160-byte IRET image is now `[stack_top - 216, stack_top - 56)`.
- `frame->user_rsp` remains `stack_top`, so IRETQ enters the trampoline on
  the normal top-of-stack address while the frame storage itself does not
  overwrite the cooperative restore image.
- `PROS_THREAD_COOPERATIVE_STARTUP_WORDS` is the shared layout constant used
  by the kernel and the host regression test.
- The regression now asserts exact adjacency/non-overlap, preserves all seven
  cooperative canaries, checks a lower guard, and verifies the IRET target
  RSP and selector/flags fields. The shell source-contract test checks that
  production code uses the same offset expression.

This fixes the demonstrated stack-storage alias only. It does **not** resolve
the separate scheduler continuation-dispatch problem: a shared run queue still
needs an authoritative FIRST_RUN_COOPERATIVE / FIRST_RUN_IRET /
COOPERATIVE / INTERRUPT_FRAME discriminator and unified restore selection.
Queue/CR3/TSS failure rollback, saved IF semantics, mixed-path dispatch,
deferred completion worker, and production EVENT/IPC adapters remain gated.
Build/boot CI must validate this exact implementation commit before treating
the change as verified. UP-only; no SMP-safety claim.


### Exact-source refresh — coordinated thread primitives vs production wiring (2026-12-09, PR #767 head `585ccb4285df8f06a2c303ac2d8c9d1d9160b4fe`)

This checkpoint supersedes the earlier API-contract sections above where they describe coordinated thread primitives as not yet implemented. It does **not** claim production EVENT/IPC multi-owner wait support.

**Thread-owned primitives now present in source:**

- `thread_wait_registration_begin_coordinated()` starts a generation-bound coordinator while the thread remains RUNNING and before any owner queue publication.
- `thread_wait_registration_abort_coordinated()` handles a zero-link ARMING rollback; `thread_wait_registration_abort_and_drain_coordinated()` handles partially published ARMING links.
- `thread_wait_registration_publish_link_with_ops()` retains an owner and publishes typed per-link metadata using the backend's owner-lock transaction and deferred reference-release token.
- `thread_wait_registration_arm_and_block_coordinated()` verifies the exact expected/published link count, rechecks each persistent owner condition under one owner lock at a time, and commits RUNNING -> BLOCKED only while the coordinator remains PENDING.
- `thread_wait_registration_drain_coordinated()` detaches all published links one owner lock at a time and dispatches reference releases only after unlocking.
- `thread_wait_registration_complete_coordinated()` requires coordinator retirement before it claims/verifies the thread completion record and publishes READY; failed run-queue insertion restores BLOCKED and preserves the immutable completion result for retry.
- Kernel self-tests cover typed owner publication, multi-owner drain ordering, owner-lock nesting of one, release-after-unlock, coordinator retirement, and enqueue-failure retry.

**Production boundary still unchanged:**

- `object_event_wait_block()` and production EVENT set/wake continue to use the legacy thread-wide single-owner `pros_thread_wait_ops` path.
- Production IPC wait/send/revoke likewise remain on the legacy single-owner path. Neither backend installs the typed per-link owner operations table in its real waiter queue.
- There is no generation-pinned deferred completion notification queue/worker that lets an owner claim a coordinator result, release its owner lock, and then trigger detach-all plus scheduler publication. Calling the current drain/completion helpers while still holding the matching owner lock would violate the documented lock order and can deadlock.
- `timer_dispatch()` remains tick-only; no production deadline queue or timeout worker exists. No guest wait syscall, bounded handle-array usercopy, Win32 wait-result/LastError mapping, or CPL3 wait stress exists.
- WaitAny/WaitAll still lack all-or-none auto-reset acquisition. Scheduler and object/process/thread registries remain UP-oriented; no SMP or physical-hardware guarantee is made.

**Next safe implementation gate:** design and test a bounded, generation-pinned deferred completion handoff (including queue-full and retry behavior) before wiring a real EVENT adapter. Keep legacy EVENT/IPC behavior unchanged until the deferred scheduler path and owner-lock lifecycle are proven by host and kernel tests. Then migrate one backend at a time.

**Exact-head validation:** Build/Boot run #48227776765 and Security Architecture run #48227776900 both passed on this PR head. These results validate the checked-in implementation/tests only; they do not close the production wiring gaps above. PR #767 remains Draft/Open/Unmerged.


### Exact-source refresh — continuation dispatch is now implemented; wait handoff remains gated (2026-12-09)

The earlier continuation-dispatch design-gate sections above are historical and are superseded for the current source head. A fresh audit of the PR branch found that the scheduler now has an authoritative continuation discriminator and dispatch-path filtering. This closes that specific design-only blocker; it does not close the deferred wait-completion handoff or production EVENT/IPC wiring.

**Current source evidence:**

- `kernel/include/thread.h` defines `FIRST_RUN_COOPERATIVE`, `FIRST_RUN_IRET`, `COOPERATIVE`, and `INTERRUPT_FRAME` separately from the IRET privilege tag (`KERNEL` / `USER`). The continuation discriminator is at the asserted assembly-sensitive offset 112.
- `kernel/thread.c` validates continuation payloads and selects only continuations compatible with the cooperative or interrupt restore path. Incompatible valid queue entries are rotated rather than consumed by the wrong dispatcher. The interrupt path creates its first IRET frame below the seven-qword cooperative startup image, then publishes the saved interrupt-frame continuation.
- `kernel/context_switch.asm` publishes `COOPERATIVE` at the actual cooperative restore boundary for both first dispatch and outgoing cooperative suspension. Its trampoline passes the reserved `r12` thread pointer to `thread_bootstrap()`.
- `thread_kernel_selftest()` exercises continuation-kind compatibility, rejects malformed/foreign frame combinations, and verifies that cooperative dispatch rotates past an IRET-owned candidate while interrupt dispatch selects it.
- The first-run stack canary regression already verifies the 56-byte cooperative startup image and 160-byte IRET frame are adjacent and non-overlapping.

**Regression hardening in this checkpoint:** `scripts/test_thread_first_run_stack_alias.sh` now additionally checks the assembly stores that publish `COOPERATIVE`, the `r12` trampoline handoff, and the presence of the C continuation tags. This makes the assembly/C boundary part of the existing timer/stack CI test rather than relying only on comments or manual inspection.

**Remaining scope boundary:**

- `thread_schedule_preempt()` still has no production runtime caller in the audited tree; this does not block the existing bootstrap cooperative handoff or interrupt-frame scheduler, but no general cooperative preemption feature is claimed.
- Production EVENT and IPC waiters still use the legacy single-owner callback path. Coordinated owner links remain primitives/self-tests only.
- No generation-pinned deferred completion queue/handoff exists. Do not call detach-all or READY publication while holding an owner lock. Implement and test bounded queue saturation, retry, generation mismatch, exactly-once completion, retained thread/owner lifetime, and teardown before migrating EVENT, then IPC.
- Timer dispatch remains tick-only; production deadlines/timeouts, guest HANDLE wait syscall/usercopy/result mapping, WaitAny/WaitAll auto-reset atomicity, CPL3 wait stress, and SMP proof remain open.

**Exact source blobs inspected:** `kernel/thread.c` `4619084a7256b8e8ae2bb5d49bd925c980909f90`; `kernel/include/thread.h` `8d62d50b6c848885c1966b267d864c1d0136e46d`; `kernel/context_switch.asm` `b83a1904a22e0d16cc81245a4895ab2f00a5eb4d`; previous first-run stack test script blob `a0433830b250e7211d3dc373f6d6c9a08ff95aa5`. The new source-contract assertions are committed separately in the same PR branch and must pass exact-head CI before acceptance.

No production wait backend was migrated in this checkpoint. Keep PR #767 Draft/Open/Unmerged until its runtime wait acceptance gates pass.

### Deferred notification queue primitive — exact source checkpoint (2026-12-09)

- [x] Added `PROS_WAIT_DEFERRED_QUEUE_CAPACITY = 64` and a bounded FIFO ring of `(thread, generation)` tokens in `kernel/include/wait_completion.h`.
- [x] Queue insertion coalesces only an identical thread pointer **and** generation. A reused thread address with a new generation remains a distinct notification.
- [x] Queue-full returns an explicit retry result; it is never reported as successful publication. Corrupt state and invalid tokens fail closed.
- [x] Queue operations use an atomic lock. Callers must exclude local IRQ preemption around each operation to prevent same-CPU interrupt re-entry.
- [x] The queue deliberately owns no thread or registration references. Any future producer must retain the blocked-thread/registration lifetime until the token is consumed or explicitly abandoned; queue-full recovery must preserve that obligation.
- [x] Added lifecycle regression coverage for invalid tokens, generation-aware coalescing, full-capacity behavior, FIFO order, empty state, and corrupt-count rejection.
- [x] Exact code head `387b113ec753b248cc76fe1c20bb7415d43e2db8`: Security Architecture run #13423 and Build/Boot run #13936 both completed SUCCESS.
- [ ] This is only the queue primitive. No production worker consumes it; EVENT and IPC producers still use legacy single-owner callbacks. Timeout/deadline dispatch, WaitAny/WaitAll atomicity, guest HANDLE wait ABI, CPL3 wait stress, and SMP proof remain open.
- [ ] Next step is to define a scheduler-safe consumer and retained-reference/teardown protocol, then integrate exactly one production backend. Do not enqueue raw thread pointers from EVENT/IPC until the consumer's lifetime and queue-full retry rules are implemented and tested.

### Concurrent deferred queue stress coverage — 2026-12-09

- [x] Added a host-side multi-producer/multi-consumer stress test for the bounded deferred notification ring: four concurrent producers, two consumers, 4,096 unique generation-tagged notifications, and queue-full retry.
- [x] The test validates exact consumption count, generation/value identity, aggregate checksum (detecting loss/duplication), and empty final queue state.
- [x] Failure paths are bounded: invalid queue results set a shared abort flag so a broken queue cannot hang the CI worker indefinitely.
- [x] The lifecycle test script now requires the concurrency test symbol and compiles with `-pthread`.
- [ ] This tests the queue's host-side concurrent ring behavior only. It does not establish kernel IRQ exclusion, thread-object reference retention, worker wakeup/idle handoff, or production EVENT/IPC integration.
- [ ] Exact-head CI for commit `9e3ae7cb439b763fb37785e9b98b9dc6b7700722` is pending/not yet surfaced. Do not claim the new stress test has passed until the workflow result is returned.



### Thread-object lifetime pin audit — exact source checkpoint (2026-12-09)

A source-level lifetime audit was completed before designing the deferred-queue consumer. This records the existing ownership primitives; it does **not** claim that the queue is now lifetime-safe or that any production backend has been migrated.

- `thread_initialize()` initializes each thread's embedded `waitable_object` with one scheduler/registry-owned reference. For process threads, its finalizer retains the process-object anchor until the thread object's final reference is released.
- `object_retain()` / `object_release()` provide IRQ-serialized strong-reference accounting. The finalizer is dispatched only after the object lock is released, so the last reference may safely release the process anchor without running under the object lock.
- `thread_reap_process()` requires the thread to be DEAD, unqueued, with no active wait registration/pins. For externally stored process threads it requires refcount exactly one; for process-owned storage it permits additional strong references. Its final release drops the registry's reference, while a retained thread object keeps the process anchor alive until its finalizer runs.
- `thread_reap_kernel()` currently requires refcount exactly one before releasing the kernel thread object. A deferred token reference must therefore be consumed/released before kernel-thread reap can succeed.
- Existing `wait_registration_pins` and `wait_pin_owner` track legacy owner-queue pins; they are not a substitute for a deferred-token strong reference and must not be repurposed without preserving their existing invariants.

**Required consumer contract before implementation:**

1. Acquire a strong reference on `thread->waitable_object` before publishing a token; validate the wait generation and registration while protected against teardown.
2. Exactly one strong reference must be owned by each successfully published unique token. Duplicate coalescing must release the extra attempted reference; a full queue must leave a retry obligation with an explicit owner (never silently drop the notification or its only lifetime pin).
3. On pop, the consumer owns the token reference until it has validated generation/state and completed or safely abandoned the notification; then release exactly once on every path.
4. Teardown must prevent new publication, drain/abandon all tokens for the generation, and prove the token references are gone before caller-owned thread storage can be reclaimed. Kernel-thread reap must remain blocked while a token reference exists.
5. Keep the queue's IRQ-exclusion requirement explicit. A strong object reference protects storage lifetime; it does not by itself make scheduler state, wait-registration fields, or the run queue SMP-safe.

**Decision:** the existing thread object is the correct lifetime anchor for deferred tokens, but no enqueue/dequeue reference API is added yet. The next implementation must pair object references with generation validation and a bounded, auditable full-queue retry owner. The kernel remains single-CPU for scheduler/run-queue ownership; the host MPMC test is not SMP proof.

**Exact inspected blobs:** `kernel/thread.c` `4619084a7256b8e8ae2bb5d49bd925c980909f90`; `kernel/object.c` SHA captured during this audit; `kernel/include/thread.h` `8d62d50b6c848885c1966b267d864c1d0136e46d`; `kernel/include/wait_completion.h` SHA captured during this audit.


### Reference-owning deferred token API — implementation checkpoint (2026-12-09)

- [x] Added `pros_wait_deferred_queue_push_owned()`: it obtains a strong reference through a trusted retain callback before acquiring the queue lock, then transfers that reference to the queue only on successful insertion.
- [x] Duplicate coalescing and queue-full/corrupt rollback release the attempted reference only after dropping the queue lock. Queue-full remains `-2`; the producer retains its independent retry obligation/reference.
- [x] Successful pop transfers the token's release callback and strong reference to the consumer. `pros_wait_deferred_token_release()` clears the token before invoking the release callback, preventing accidental double-release through the same token object.
- [x] The original borrowed-token API remains for host model tests and non-owning uses; production producers must use the owned API after stabilizing the thread pointer under the appropriate owner lock/reference.
- [x] Added lifecycle coverage for successful ownership transfer, duplicate reference rollback, pop/release, exactly-once token release, full-queue and corrupt-queue rollback, malformed-generation token release, and final reference counts. The test script asserts these new source/test contracts.
- [ ] This is an ownership primitive, not yet a scheduler worker. No kernel-global deferred queue, worker wakeup/idle handshake, retry list, or production EVENT/IPC producer migration is claimed.
- [ ] The callback API requires the producer to already possess a valid lifetime guard while calling retain. It does not make arbitrary stale pointers safe and does not make scheduler/registration state SMP-safe.
- [ ] Exact-head CI is required before acceptance; the repository workflow runner has not yet reported a run for this checkpoint.

- [ ] The latest reference-release hardening commit is `b4843518748bfd5e983d155415d2e6a22404856b`; exact-head CI must include this commit, not only the earlier in-flight run.


### CI reconciliation for reference-owning queue checkpoint — 2026-12-09

- Security Architecture run #13434 for commit `500eecb4b032cac21007028cafe71db61e8ff38a`: **SUCCESS**. Its lifecycle job ran the queue lifecycle and exactly-once completion stress steps, including the owned-token API, duplicate/full rollback tests, and source-contract assertions present at that head.
- Build/Boot run #13947 for that commit: **CANCELLED** during the build job after dependency setup and architecture/documentation/path-map/desktop-script checks had completed. Kernel build and ISO/BIOS QEMU steps did not complete; no boot pass is claimed.
- Later hardening commits `acafd3c374b6f5ecd9fd93991467a8ad71d5c317`, `b4843518748bfd5e983d155415d2e6a22404856b`, and documentation commit `68dd976146f1526c4dfd3414b0e723e0c004b3b4` are now on the PR head. No workflow run or combined status is currently surfaced for exact head `68dd976146f1526c4dfd3414b0e723e0c004b3b4`.
- Therefore the most recent security PASS is a prior checkpoint, not exact-head acceptance. The malformed-generation release and corrupt-queue owned-reference rollback additions remain unverified by CI.



### Deferred worker feasibility audit — 2026-12-09 (exact source head `cad0084e63746dd2b3edb84498329d9b68c9e761`)

This checkpoint re-audits the scheduler and deferred queue before any production producer is migrated. It is an implementation gate, not a claim that a worker exists.

**Verified scheduler facts:**

- `thread_manager_init()` initializes the run queue, current-thread pointer, registry, and preemption flag only. It does not create or register a scheduler service/worker.
- `thread_bootstrap()` invokes a kernel thread's entry once; when the entry returns it marks the thread DEAD, clears `current_thread`, restores the bootstrap stack, and halts. A persistent worker therefore needs an explicit non-returning service loop or a deliberate worker-exit/restart contract.
- `thread_enqueue()`, `thread_dequeue()`, and scheduler/run-queue state have no internal IRQ-save/restore or SMP lock. The source explicitly documents the stack allocator as single-CPU until scheduler/run-queue locking exists. No SMP safety is inferred.
- The deferred ring is a bounded 64-entry queue with a spinlock. Its header contract requires local IRQ exclusion around queue operations; otherwise an interrupt on the same CPU can re-enter and spin on a lock held by the interrupted context.
- Owned queue insertion retains before the queue lock and rolls back duplicate/full/corrupt references after unlocking. Pop transfers the retained reference to the consumer. This solves token storage lifetime only; it does not wake a worker or preserve a queue-full retry obligation by itself.
- No existing scheduler idle/wait primitive or worker notification/acknowledgement handshake was found in the inspected scheduler entry points. A bare `sti; hlt` loop is used for terminal parking, not as a reusable worker wait protocol.

**Required worker contract before code integration:**

1. One statically owned scheduler service record and one explicit worker lifecycle state machine: STOPPED, STARTING, RUNNING, PARKING, PARKED, STOPPING, FAILED. Initialization must be idempotent and publication must occur only after the worker's stack/object are fully valid.
2. Producers must publish the owned token first, then publish a monotonic pending-work sequence and request a wake. The worker must compare the sequence while IRQs are disabled immediately before its atomic park operation; the park/wakeup transition must prevent the classic check-empty-then-sleep lost wakeup.
3. The wake request must be safe from IRQ context, nonblocking, and must not acquire an owner/object lock. Do not use a lock that can be held by the interrupted worker/producer.
4. Queue-full (`-2`) is not success. The producer/backend must retain an independently owned retry obligation and a bounded retry owner; retry must be re-signaled when capacity becomes available. No unbounded allocation, silent drop, or spin in interrupt context.
5. The worker pops a token, validates its generation and registration/coordinator state while the token reference is held, performs detach-all and scheduler publication only after releasing the source owner lock, then releases the token reference exactly once on every path.
6. Stale-generation tokens are safely abandoned and released. Corrupt queue state fails closed and leaves the service in a diagnosable FAILED/quarantined state rather than dropping unknown references.
7. Teardown must stop new producer publication, drain/reconcile queued tokens and retry obligations, prove all token references are released, then stop/reap the worker. Worker teardown must not race thread/object finalization.
8. Tests must deterministically cover enqueue-before-park, enqueue-during-park, repeated coalesced wake, full-queue retry, stale generation, worker shutdown with pending work, failed scheduler enqueue/retry, reference balance, and IRQ re-entry constraints. Host tests are not a substitute for kernel QEMU validation.

**Decision:** do not implement a worker by adding a polling loop to `thread_bootstrap()` or by treating `hlt` as a complete handoff. First implement and self-test a small scheduler park/wake primitive with an IRQ-safe pending sequence and explicit worker lifecycle. Only after that gate passes should the deferred ring become a production scheduler service and EVENT be migrated. IPC remains unchanged until EVENT passes the same lifetime/retry tests.

**Validation:** exact-head Build/Boot run #13950 and Security Architecture run #13437 both SUCCESS on `cad0084e63746dd2b3edb84498329d9b68c9e761`. These runs validate the current source and tests, not the proposed worker protocol; this audit is documentation-only.


### Atomic deferred-worker park gate — implementation checkpoint (2026-12-09)

The previous feasibility audit is now followed by a small protocol primitive and host regression coverage. This is deliberately not a production worker or EVENT/IPC migration.

**Implementation:**

- Added `pros_wait_worker_gate` to `kernel/include/wait_completion.h`: a monotonic 64-bit notification sequence and atomic RUNNING/PARKING/PARKED lifecycle state.
- Worker ordering is explicit: snapshot the sequence **before** checking/draining the queue; after the queue is empty, with local IRQs disabled, transition RUNNING -> PARKING, compare the sequence, then atomically commit PARKING -> PARKED. The caller may execute only an adjacent `sti; hlt` pair after a successful park result.
- Producers publish work before signaling. Signal increments the sequence and atomically cancels PARKING/PARKED. Return 1 tells the platform wake path that a wake is required; return 0 means the worker is already active.
- The state CAS closes the race where a producer signals between the worker's final sequence check and PARKED publication. The sequence snapshot before queue drain closes the earlier queue-empty-check / producer-publication race.
- Added deterministic lifecycle tests for park/resume, notification after PARKED, notification between observe and park, repeated active notifications, and the PARKING cancellation path.
- Added a 1,000-round two-thread host race test. It checks that a committed PARKED transition always pairs with a producer wake request and that both sides leave the gate RUNNING after the race.
- The lifecycle script now asserts the gate API and both new test cases are present.

**Explicit limits / integration gate:**

- This is a lock-free state/sequence handshake only. It does not enqueue work, retain thread references, manage queue-full retries, create a kernel worker, or drain wait registrations.
- No platform IPI/wakeup backend is implemented. The return-1 wake request must be wired to the correct CPU wake mechanism before any SMP use; current scheduler/run-queue ownership remains UP-oriented.
- Caller must serialize queue publication before signal, snapshot before queue drain, disable local IRQs for park preparation, and execute adjacent `sti; hlt` after a successful park. No current production caller does this yet.
- STOPPING/FAILED values are reserved for the upcoming lifecycle controller; no stop/drain API is claimed.
- Host race tests validate this atomic protocol model only. Kernel/QEMU runtime validation is still required before production integration.

**Next gate:** compile/run the lifecycle test and exact-head Build/Boot + Security Architecture CI. If green, integrate the gate into one statically owned kernel worker and test real interrupt wake/queue drain before migrating EVENT. IPC remains unchanged.

No production wait backend was migrated in this checkpoint. PR #767 remains Draft/Open/Unmerged.


**CI failure reconciliation:** Security Architecture run #48243784420 initially failed because both new static test functions were defined but not registered in `main()`; `-Werror=unused-function` correctly rejected the test binary. Commit `ef3ff398f071dec31090c830fa5568b4fd32f856` adds both `RUN_TEST` registrations. This is a test wiring fix, not a change to the gate algorithm. Exact-head CI must rerun before the gate is considered validated.


**CI reconciliation after test registration fix:** Security Architecture run #13445 (workflow run ID `48243906157`) completed **SUCCESS** on the PR head containing the two `RUN_TEST` registrations. The lifecycle stress step therefore compiled and executed the new worker-gate contract and race tests successfully. Build/Boot run #13958 (workflow run ID `48243906181`) is still **IN_PROGRESS**; kernel/boot artifact build is running, while ISO and native BIOS QEMU steps have not started. No exact-head Build/Boot PASS is claimed.


### Worker gate shutdown/failure lifecycle extension — 2026-12-09

Extended the atomic gate with explicit terminal transitions:

- `pros_wait_worker_gate_stop()` atomically enters STOPPING. It returns 1 when the worker was PARKING/PARKED and the platform must arrange a wake; it returns 0 when already active or already stopping; FAILED remains an error.
- `pros_wait_worker_gate_fail()` atomically quarantines the gate in FAILED. It requests a wake if the worker may be parked and is idempotent once FAILED.
- `pros_wait_worker_gate_resume()` now distinguishes RUNNING (0), STOPPING (1: caller should exit its worker loop), and FAILED/invalid (-1).
- Producer signal now checks lifecycle state before publishing its sequence and rechecks after the increment, so a concurrent STOPPING/FAILED transition is not reported as a successful notification.
- Added lifecycle assertions for stop while PARKED, idempotent stop, signal rejection after stop, failure from STOPPING, failure while PARKED, and terminal resume results. The lifecycle script asserts the new stop/fail APIs.

**Important boundary:** STOPPING/FAILED do not themselves stop producer publication, drain/reconcile queued tokens, release retry obligations, join the worker, or make worker-object destruction safe. A caller must still coordinate producer quiescence and queue drain before reclaiming service storage. The gate is not yet connected to a kernel worker or platform interrupt wake backend.

**Validation:** previous exact-head Build/Boot and Security Architecture workflows passed on `9b73e4f4e00b8d80293bcb8a71ed8ee33950a7b2`. This lifecycle extension is a new code/test change and requires its own exact-head CI; no result is claimed yet.



### Exact-head scheduler handoff audit and CI reconciliation — 2026-12-09

This section supersedes the earlier pending-CI note above for the worker-gate
shutdown/failure extension.

**Exact PR head:** `5a30d6452c90a4f0f10cf9694036ebf60d1ac750`.

**Exact-head required workflows:**

- Build and boot-test workflow run `48247136164`: completed successfully;
  both `select-runner` and `build` jobs completed with success.
- Security architecture workflow run `48247136339`: completed successfully;
  both `select-runner` and `security-design` jobs completed with success.

These results validate the checked-in build and security/lifecycle test
contracts at this exact head. They do not prove a live scheduler worker,
interrupt wakeup, EVENT/IPC producer integration, CPL3 wait liveness, or SMP
correctness.

**Fresh source audit at this exact branch head:**

- `kernel/include/wait_completion.h` contains the worker gate
  (RUNNING/PARKING/PARKED/STOPPING/FAILED), observe/signal/prepare-park/resume,
  stop, and fail operations. The gate is a header-level protocol primitive;
  it is not referenced by `kernel/thread.c`.
- `thread_manager_init()` initializes the run queue, current-thread pointer,
  registry, preemption flag, and stack-slot bitmap. It does not create or
  publish a persistent deferred-completion worker.
- `thread_bootstrap()` invokes a thread entry once. When it returns, the
  thread is marked DEAD, the bootstrap stack is restored, and execution parks
  permanently. It is not a persistent worker loop.
- `thread_enqueue()` and `thread_dequeue()` directly mutate the scheduler
  run queue and thread links without taking the local IRQ-save guard or a
  scheduler lock. The scheduler remains UP-oriented; a producer/worker design
  must not treat the gate's atomics as run-queue synchronization.
- Existing kernel startup references to a local `worker_thread` are part of
  scheduler self-test setup, not evidence of a production deferred completion
  service.

**Implementation decision:** do not add a worker by merely looping inside
`thread_bootstrap()`, and do not connect EVENT/IPC producers yet. The next
scheduler milestone must first supply a scheduler-owned, persistent kernel
thread lifecycle and a safe run-queue publication/block/wake handoff. The
handoff must preserve interrupt state, avoid lost wakeups across the
PARKING/PARKED transition, and define how a wake request is delivered while
the worker is parked. On the current UP target, this can be proven with a
local interrupt/timer wake path before any SMP claim; later SMP support still
requires run-queue locking and a remote-CPU wake mechanism.

**No scope inflation:** the passing host race tests exercise the gate state
machine, not the actual scheduler, interrupt controller, or worker stack.
PR #767 remains Draft/Open/Unmerged. The next change must be separately
audited against existing scheduler/process work before implementation; no
duplicate worker or run-queue subsystem is to be introduced.



### Parallel kernel scheduler/run-queue audit — 2026-12-09

This is the kernel-side workstream paired with the independent userspace DML
workstream recorded in the desktop implementation log.

**Direct run-queue mutation audit at PR #767 source head:**

- The queue is represented by global `runq_head`/`runq_tail` and per-thread
  `next`/`prev` links in `kernel/thread.c`.
- `thread_enqueue()`, `thread_dequeue()`, `thread_remove_queued()`, and
  `thread_requeue_dequeued_candidate()` mutate queue links without acquiring
  an internal IRQ-save guard or scheduler lock.
- The dispatch scan in `thread_dequeue_for_dispatch()` walks and rotates the
  same queue; cooperative and interrupt dispatch paths also enqueue rollback
  candidates and the previous running thread.
- Process termination contains a separate direct queue-unlink loop while its
  caller holds local IRQ exclusion. That protection is local to the termination
  transaction and is not a common queue API guarantee.
- Scheduler self-tests inspect and manipulate the same queue directly. Any
  synchronization change must preserve these deterministic test semantics and
  must not accidentally treat test-only probes as production threads.
- The existing scheduler is UP-oriented. No SMP safety is claimed.

**Decision for safe parallel implementation:** the next kernel patch must
centralize queue mutation and inspection under one documented UP critical
section that saves/restores the caller's interrupt state. It must account for
nested calls (an inner operation must preserve an already-disabled IF state),
all direct queue unlink/scan paths, scheduler rollback, and process teardown.
Do not add a spinlock alone: an interrupt handler spinning on a lock held by
the interrupted context can deadlock. Do not claim SMP safety; an SMP design
needs a separate lock/ownership and remote wakeup proof.

The worker gate remains a separate state protocol. It must not be wired to
run-queue operations until this synchronization boundary and the persistent
worker lifecycle are implemented and tested. No EVENT/IPC migration is
authorized by this audit.


### 2026-12-09 — UP run-queue IRQ critical-section implementation

- [x] Added save/restore of the caller's interrupt flags to queue membership
  inspection, enqueue, dequeue, and removal. Nested operations restore the
  prior IF state rather than unconditionally enabling interrupts.
- [x] Protected the dispatch queue-length snapshot, candidate scan, dequeue,
  and incompatible-continuation rotation as one UP transaction. The
  cooperative scheduler already holds an outer IRQ-save section across
  dispatch and context activation; nested restoration preserves that state.
  The interrupt dispatch caller executes from an interrupt-gate path and
  likewise preserves the disabled state.
- [x] Protected scheduler manager initialization.
- [x] Re-audited direct queue access: process-termination unlink remains inside
  its existing IRQ-save transaction; scheduler self-test probes and
  self-test-only reset remain boot/test-only and are not a concurrent runtime
  API. `thread_has_runnable()` now protects its queue traversal.
- [ ] Exact-head Build/Boot and Security Architecture validation is required
  for the implementation commit. Do not claim SMP safety: this is UP local
  interrupt exclusion only.
- [ ] Persistent worker creation/wake/park, queue-full retry ownership, EVENT
  and IPC producer integration, CPL3 wait liveness, and SMP remain separate
  unimplemented gates.


## 2026-12-09 — Follow-up run-queue access audit

- [x] Enumerated every direct reference to the private runq_head and
  runq_tail symbols in kernel/thread.c at the audited branch head.
- [x] Confirmed production queue reads/mutations are confined to the
  IRQ-protected membership, unlink, enqueue, dequeue, runnable-scan, and
  dispatch paths. thread_dequeue_for_dispatch() holds one outer IRQ-save
  transaction across its initial length snapshot, candidate scan, dequeue,
  and incompatible-candidate rotation; nested helpers restore the
  already-disabled IF state.
- [x] Confirmed process-termination queue unlink is inside the existing
  IRQ-save teardown transaction in thread_process_termination_preflight().
- [x] Classified remaining direct queue accesses as scheduler initialization,
  boot/self-test setup and assertions, or speculative-dispatch rollback that
  is only called from the protected dispatch transaction.
- [x] Confirmed the host stress test and UP IRQ exclusion do not establish
  SMP safety. No claim of SMP-safe queue synchronization is made.
- [ ] Keep auditing thread-registry lifetime and process teardown separately;
  queue exclusion alone does not prove descriptor lifetime or worker wake
  correctness.
- [ ] Persistent worker wake/park integration, EVENT/IPC producer migration,
  queue-full retry ownership, CPL3 wait liveness, and SMP support remain
  pending runtime/design gates.


### Exact-head CI and production wait-backend boundary — 2026-12-09

**Exact PR #767 head:** `530c85f32e922571cea9f833e102bc421ab31cd8`.

**Exact-head validation:**

- Build and boot-test workflow run `48258306357`: completed **SUCCESS**.
- Security architecture workflow run `48258306383`: completed **SUCCESS**.
- Build job completed the kernel/required boot-artifact build, ISO QEMU boot test, and native BIOS QEMU boot test successfully.
- These results are exact-head build and boot evidence. They do not establish SMP safety, CPL3 wait liveness, or production multi-owner wait support.

**Production backend cross-check at this head:**

- `kernel/object.c` still registers EVENT waits through the legacy `pros_thread_wait_ops` table (`event_waiter_ops`) and `thread_block_with_ops()`. EVENT links are published in the event's bounded waiter array; signal/revoke retry and detach still run through the legacy callbacks.
- `kernel/ipc.c` still uses the legacy IPC wait callback path (`thread_block()`, `thread_ipc_wait_ops`) and the channel-owned waiter array. Send/revoke paths wake and detach waiters under the channel lock.
- `kernel/include/wait_completion.h` contains the typed `pros_wait_owner_ops` contract and coordinator link publish/claim/drain primitives, but the inspected EVENT and IPC production backends do not bind or invoke those typed operations.
- Therefore the typed coordinator is not yet a production multi-owner wait implementation. Do not expose WaitAny/WaitAll or claim multi-object wait support.
- The earlier UP run-queue audit/implementation remains limited to local IRQ exclusion. It is not an SMP lock or remote-CPU wakeup proof.

**Next implementation gate:**

1. Design the EVENT adapter against the exact owner-operation contract, including owner retain/release, lock token semantics, publish/validate/claim/recheck, detach/cancel, and retry.
2. Resolve lock ordering before coding: object lifetime retention must not be attempted while holding an owner lock if it re-enters the same object lock. Owner references must be acquired before queue publication under a separately proven lifetime guard.
3. Define how the coordinator's deferred drain is actually scheduled. The worker gate remains a protocol primitive only; there is no production worker or platform wake backend.
4. Add deterministic EVENT backend tests for signal-before-arm, signal-during-arm, duplicate/competing outcomes, revoke, cancellation, failed scheduler publication, and balanced owner references.
5. Migrate IPC only after the EVENT adapter passes the same lifecycle and QEMU gates.

No production EVENT/IPC migration is included in this checkpoint. PR #767 remains Draft/Open/Unmerged; no merge is authorized by this audit.



### Exact-head EVENT owner-lock and reference audit — 2026-12-09

Rechecked the production EVENT implementation and the typed attach/publish and
arm/drain helpers at PR #767 head `2a60a009cdeb0af00e38d51d6860c64897caa98c`.
This is an implementation-design checkpoint; it does not migrate EVENT.

**Concrete lock identity:**

- `object_event_set()`, EVENT revoke, EVENT waiter validation, retry, cancel,
  and detach all use `object_irq_save()` / `object_irq_restore()`.
- `object_irq_save()` disables local interrupts and acquires the single
  `object_handle_lock`. It is therefore both the handle/object-table lock and
  the production EVENT owner lock; it is not a separate per-event lock.
- `object_retain()` and `object_release()` acquire that same global lock.
  Calling either from a typed EVENT callback while the EVENT owner lock is
  already held would recursively acquire the non-recursive lock and deadlock.
- The typed owner-ops contract invokes `retain_owner` from the caller's
  owner-locked publication transaction. The typed adapter cannot simply point
  that callback at `object_retain()`.

**Lifetime consequence:**

- The EVENT object has an owner reference. `object_release_owner_deferred()`
  refuses to drop that owner reference unless the object refcount is exactly
  one. A published waiter reference must therefore prevent owner teardown from
  reaching finalization.
- A future EVENT `retain_owner` callback may increment the validated EVENT
  refcount directly while the already-held `object_handle_lock` protects it;
  it must check object type/state and overflow and must not call a helper that
  reacquires the lock.
- The release lock mismatch has now been corrected in
  `thread_wait_owner_release_dispatch()`: deferred release tokens are
  dispatched only after the original owner lock has been dropped, then the
  dispatcher reacquires exactly that owner's lock before invoking
  `release_owner()`. If lock acquisition fails, the token remains PENDING and
  can be retried; after callback entry the token is consumed to prevent a
  double decrement. The direct attach-failure rollback helper remains an
  owner-locked operation, matching the callback contract.
- The kernel thread self-test now requires release callbacks to observe owner
  lock depth exactly one. The host lifecycle test likewise performs the
  retain/release fixture callbacks while holding the owner lock. Exact-head
  CI is required before this fix is considered validated.
- Before EVENT implementation, still prove all owner-destruction paths obey
  the refcount gate and account for failure/teardown paths that can bypass
  `object_release_owner_deferred()`.

**Queue and scheduler constraints:**

- EVENT's bounded waiter array already stores
  `pros_wait_registration_link *`, so the queue node representation can be
  reused; however, `object_event_valid_locked()`, lookup, signal handoff,
  cancellation, and revocation currently insist on the legacy thread-wide
  `wait_kind / wait_channel / wait_ops` tuple and BLOCKED state. They must be
  explicitly generalized to validate typed links without weakening legacy
  validation.
- `thread_wait_registration_publish_link_with_ops()` expects the caller to
  hold the EVENT lock, and the publish callback must be all-or-nothing. Any
  failed publication must return a deferred owner-release token and unwind
  queue membership plus registration metadata in reverse order.
- The generic coordinated arm path rechecks each owner under its lock; the
  EVENT recheck must observe persistent manual-reset state and preserve
  auto-reset signal assignment semantics. An auto-reset signal cannot be
  consumed merely because a different owner wins the coordinator.
- The generic drain path locks one owner at a time, detaches under that
  lock, unlocks, and dispatches the deferred release token; the dispatcher
  reacquires the same owner lock solely for the release callback. EVENT
  callbacks must not call legacy wake helpers that enqueue the thread while
  holding the global object lock; scheduler READY/runqueue publication remains
  a separate post-drain operation.

**Implementation gate:** implement the EVENT adapter as a separate, testable
backend layer first. Add tests for lock recursion avoidance, owner-reference
balance, final-owner-release rejection while linked, queue rollback, signal
during ARMING, manual-reset broadcast, auto-reset handoff, revoke/cancel races,
and stale generations. Only after those tests pass should the production EVENT
queue accept typed links. IPC remains unchanged until EVENT passes exact-head
Build/Boot and Security Architecture validation.

No production EVENT adapter, WaitAny/WaitAll API, timeout worker, SMP support,
or CPL3 wait liveness is claimed by this audit. PR #767 remains Draft/Open/
Unmerged.



### Exact-head CI and EVENT lifetime audit refresh — 2026-12-09

**Exact PR #767 source head audited:** `7924c3f076404d5ea79709fdaea86e197026a4f7`.

**Exact-head validation:**

- Security Architecture workflow run `48263978919`: completed **SUCCESS**.
- Build and boot-test workflow run `48263978935`: completed **SUCCESS**.
- The Build job `148164697410` completed the kernel/required boot-artifact build, ProsenjitFS block-init diagnosis, exFAT formatter verification, ISO QEMU boot, and native BIOS QEMU boot steps successfully.
- The PR merge-checkout/head verification step also passed. This is exact-head CI evidence; it is not physical-hardware, SMP, or CPL3 wait-liveness proof.

**EVENT object lifetime source audit:**

- `object_irq_save()` is the single global `object_handle_lock` acquisition path. The production EVENT backend uses it as its owner lock; generic `object_retain()` and `object_release()` acquire the same lock.
- EVENT waiter attach increments `event->object.refcount` directly while that lock is already held. Detach removes the queue link, unpins the generation-bound thread registration, then calls `object_release_unlocked()` under the same lock. This avoids recursive lock acquisition.
- `object_release_owner_deferred()` requires `refcount == 1`. Therefore an attached waiter reference prevents owner release/finalization until the waiter has detached and released its reference.
- EVENT revoke sets the revoked flag and drains/wakes registered waiters while holding the object lock; finalizer dispatch is after unlock. EVENT signal, retry, cancel, and detach likewise collect any finalization event and dispatch it after releasing the lock.
- Handle close/duplicate/transfer and Linux FD close paths use generic object references, but the audited paths do not provide an alternate EVENT owner-finalization route. Process owner teardown uses `object_release_owner()`; process-object references are separate from EVENT objects. IPC has its own channel lock and owner teardown path.
- The targeted callsite scan covered `kernel/object.c`, `kernel/process.c`, and `kernel/linux_vfs_fd.c`. It is not a proof that every external subsystem or future caller obeys the EVENT lifetime contract; re-run a repository-wide callsite audit before enabling a production adapter.
- Current EVENT operations remain legacy single-owner callbacks in `kernel/object.c`; the EVENT object has no production typed `pros_wait_owner_ops` adapter. The existing self-tests cover manual/auto-reset state, waiter capacity, cancellation, revoke, and enqueue-failure retry, but they do not prove the typed production adapter.

**Additional edge requiring explicit treatment in adapter tests:**

- `object_event_wait_block()` retains the EVENT reference and calls `thread_block_with_ops()` before resolving the newly attached link pointer. The missing-link branch is treated as registration corruption and returns failure, but it does not attempt to unwind the now-blocked thread/reference. This branch should remain fail-closed and must be covered by a corruption-injection test or replaced with a safe, proven rollback protocol before refactoring the legacy path. Do not attempt an ad-hoc unpin after the link lookup has failed: the registration may already be corrupt.
- Owner release must remain rejected while waiter references are outstanding. No finalizer may run while a queue link or registration link can still dereference the EVENT storage.
- A typed EVENT adapter must acquire/release owner references without recursively calling `object_retain()`/`object_release()` under `object_handle_lock`; its release callback must follow the now-tested owner-lock reacquisition contract.

**Next kernel actions (no production migration in this audit):**

1. Add deterministic corruption-injection coverage for the EVENT missing-link failure branch and verify that the selected recovery/quarantine behavior cannot strand a reusable thread or reclaim a referenced event.
2. Build the typed EVENT adapter as a distinct layer with direct locked refcount operations, immutable generation validation, all-or-nothing queue publication, locked condition recheck, detach/cancel, and post-unlock release dispatch.
3. Add production-backed lifecycle tests for signal-before-arm, signal-during-arm, competing completion, manual-reset broadcast, auto-reset handoff preservation, revoke/cancel races, scheduler enqueue failure, and balanced references.
4. Keep IPC on its legacy path until EVENT passes those tests and exact-head QEMU gates. Do not expose production WaitAny/WaitAll or claim timeout-worker/CPL3 support.

PR #767 remains Draft/Open/Unmerged. No merge is authorized by this audit.

### Superseding source correction — EVENT link publication and detach order (2026-12-09)

This section supersedes the earlier edge notes in this document that said production `object_event_wait_block()` blocks before resolving its link, or that EVENT detach removes the queue entry before unpinning.

Audited exact code head: `cd39e29d386eba45578bc8711e82520ab434373d`.

- `object_event_wait_block()` now calls `thread_block_with_ops_link()`. The scheduler validates and returns the generation-bound primary link while the thread is still RUNNING; only after successful validation does it publish BLOCKED state. A corrupt/missing link returns the quarantine result before BLOCKED publication, and the EVENT reference is preserved as a quarantine pin.
- The boot-time synthetic fixture uses `thread_register_wait_link()`, which returns the validated link before publishing wait metadata. It no longer performs a post-registration link lookup that could strand an already-BLOCKED synthetic waiter.
- Both link-returning APIs validate against `wait_registration.generation`, which is the generation created by the pin operation. `thread_wait_completion_begin()` then commits that same generation to `thread->wait_generation`. Using the prior thread generation was incorrect and is fixed.
- `event_waiter_detach_locked()` now validates the retained reference and unpins the generation-bound registration before shifting/removing the queue entry. If unpin fails, queue membership and the strong EVENT reference remain intact. A deterministic self-test corrupts the registration pin count, verifies rollback preserves the link/reference, restores the count, and cancels/releases cleanly.
- These changes harden the existing legacy single-owner EVENT path. They do **not** migrate production EVENT/IPC to typed per-link `pros_wait_owner_ops`; coordinated multi-owner completion/drain is still not wired into those queues.

Exact-head validation for this code head:
- Security Architecture run [48283493627](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/48283493627): **SUCCESS**.
- Build/Boot run [48283494037](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/48283494037): **SUCCESS**, including warnings-as-errors kernel build, ProsenjitFS diagnosis, exFAT formatter, ISO QEMU, and native BIOS QEMU.

Remaining production gates: typed EVENT/IPC adapters, coordinated signal/cancel/revoke/termination drain, timeout/deadline worker, atomic WaitAny/WaitAll, guest wait syscall and bounded usercopy, Win32 wait results/LastError, CPL3 liveness, SMP proof, and physical hardware validation. PR #767 remains Draft/Open/Unmerged.


### Latest exact-head validation — 2026-12-09

Source head: `d8948c8b972da3a160f9845113930b92624a678a`.

- Security Architecture run `48360187427`: completed **SUCCESS**.
- Build/Boot run `48360187451`: completed **SUCCESS**.
- Build job `148504445041`: kernel/required boot artifacts, ProsenjitFS
  block-init diagnosis, exFAT formatter, ISO QEMU boot, and native BIOS QEMU
  boot all completed successfully.
- This validates the current scheduler cancellation/quarantine and retry
  regressions at the exact PR head. It is not physical hardware, SMP, or
  CPL3 wait-liveness evidence.

The source audit still finds a strict separation between the coordinator
foundation and production wait backends: EVENT and IPC queues have not yet
been migrated to typed multi-owner `pros_wait_owner_ops`; there is no
deadline queue/worker, no production atomic WaitAny/WaitAll syscall, and no
Win32 wait result/LastError mapping. Do not count those as completed based
only on coordinator self-tests.

Next implementation sequence remains: (1) typed EVENT backend and production
queue integration with lifecycle/race tests; (2) coordinated cancellation
integration with process/thread teardown; (3) deadline owner/worker and
timeout races; (4) WaitAny/WaitAll guest syscall plus bounded usercopy and
Win32 result mapping; (5) CPL3 and SMP validation. Keep IPC migration behind
the EVENT exact-head gate to avoid simultaneous backend refactors.


### Deferred completion worker service — implementation checkpoint (2026-12-10)

The worker service/lifecycle foundation is now implemented on PR #767 code head
`cedabebbee03845a203ae9d8521498dbe00a51bc`.

- Added `kernel/wait_worker.c` and `kernel/include/wait_worker.h`, compiled and linked by `scripts/build.sh`.
- The static kernel worker consumes generation-tagged deferred tokens, validates the registration/coordinator state, and calls the coordinated detach-before-READY completion path.
- The worker keeps a token in its private pending slot through bounded completion retries. If the transaction remains invalid after the retry budget, the worker fails closed and preserves the token reference rather than allowing the target thread to be reaped.
- Producers use `thread_wait_worker_submit_pre_retained()` only after acquiring a strong thread-object reference while the owner lock still stabilizes the waiter. EVENT's future adapter must use `object_retain_locked()` under the shared object lock; submission happens only after dropping that lock. The submit API consumes the pin on every return path.
- The worker uses the existing sequence-based gate and an IRQ-disabled final-empty/park handshake followed by adjacent `sti; hlt`. CPL3 timer preemption remains narrow: the worker is selected only when queued/pending deferred work exists (or shutdown needs service), and the interrupted thread's owned kernel stack is validated.
- Shutdown stops new submissions, drains accepted work, transitions the worker to BLOCKED, and exposes an explicit reap operation after the worker is no longer current and its saved continuation can be retired.
- Exact-head Security Architecture run #13828 and Build/Boot run #14341 both SUCCESS. Build/Boot included kernel compilation, ISO QEMU and native BIOS QEMU.

**Boundary:** this checkpoint implements the consumer and worker lifecycle, not producer migration. EVENT and IPC still use their legacy single-owner wait callbacks and do not yet call the pre-retained submit API. The service is single-CPU only; no SMP safety, production multi-owner EVENT/IPC wait, timeout/deadline worker, atomic WaitAny/WaitAll, guest wait syscall/usercopy/result mapping, CPL3 wait liveness, or physical-hardware validation is claimed. Keep PR #767 Draft/Open/Unmerged.

**Next implementation order:** migrate EVENT to the typed `pros_wait_owner_ops` contract and connect its terminal claims to the deferred worker; validate signal/revoke/cancel and enqueue-failure retry at exact head. Keep IPC on its legacy path until EVENT passes those gates.


### EVENT adapter implementation audit — 2026-12-10 (follow-up)

The latest source audit confirms the remaining EVENT boundary is not solved by the worker service alone:

- `object_event_wait_block()` still uses the legacy `thread_block_with_ops_link()` path and publishes the legacy primary wait tuple.
- `event_waiter_ops` is the legacy `pros_thread_wait_ops` table. It does not implement the typed `pros_wait_owner_ops` callbacks.
- `object_event_valid_locked()` currently assumes every queue member is BLOCKED and has the legacy `wait_kind/wait_channel/wait_ops` tuple. It must be extended to validate both legacy entries and typed coordinated links without weakening either invariant.
- The current `event_wake_waiters_locked()` calls `thread_wake_from_wait_owner_outcome()` and immediately detaches one EVENT entry. That is correct only for the legacy single-owner path. A coordinated link must claim the shared coordinator, retain the target thread while the EVENT lock stabilizes the registration pointer, then defer worker submission until after the EVENT lock is released. It must not detach itself or publish READY while another owner link may still be attached.
- The worker submission pin cannot be acquired by calling `thread_wait_deferred_retain()` under the EVENT lock: that callback reacquires the shared object lock. Add/use a lock-held retain primitive (`object_retain_locked()` through a narrowly scoped thread helper) and transfer that pre-retained pin to the worker only after unlocking.
- The generic drain already acquires one owner lock at a time, calls typed `validate_locked/detach_locked`, then clears registration metadata and dispatches the retained-owner release. EVENT's typed `detach_locked` must therefore remove only its queue node; it must not call the legacy `thread_wait_registration_unpin()` path.
- Auto-reset EVENT needs explicit reservation semantics across mixed legacy/coordinated queue members. A claimed auto-reset signal is consumed once; if the first candidate has already lost the coordinator race, continue to the next eligible waiter without duplicating the signal. Manual-reset/revoke can notify every eligible coordinated waiter.

**Implementation sequence (do not skip):**

1. Add the EVENT typed owner-ops table and callbacks: lock/unlock, locked retain/release, all-or-nothing queue publication, strict dual-mode validation, condition recheck/claim, detach-only queue removal, and cancellation preflight.
2. Add a bounded stack-local post-unlock notification batch for EVENT set/revoke/retry paths. Under the EVENT lock, claim the coordinator and acquire a strong thread pin; after unlocking, submit each `(thread,generation)` to `thread_wait_worker_submit_pre_retained()`. On batch overflow or retain failure, preserve the event/wait state and fail closed; never drop a claimed notification pin.
3. Add a coordinated EVENT attach entry point that requires an already-started thread registration and uses `thread_wait_registration_publish_link_with_ops()`. Keep `object_event_wait_block()` unchanged for legacy callers.
4. Add boot/host regressions for: ARMING signal recheck; manual-reset fanout; auto-reset exactly-one reservation across legacy and typed waiters; revoke; owner release after detach; queue-full/retain failure; duplicate notification; enqueue failure/retry; and two-owner drain proving EVENT is detached before READY.
5. Run Security Architecture and Build/Boot on the exact new head. Do not mark the EVENT adapter production-ready until both workflows and all regression cases pass.

**Current status:** this is a source-audit/design checkpoint only. No EVENT typed adapter or producer migration is claimed by the worker-service commits. PR #767 remains Draft/Open/Unmerged.


### Exact-head compile regression correction — 2026-12-10

The self-test extension for locked object retain/release introduced a duplicate
local declaration of `revoked_retain_rc`. Exact-head Build/Boot run
`48505833123` exposed the compiler error in `kernel/object.c`; this was a
C compile failure, not a runtime EVENT failure. The duplicate declaration was
removed and the existing variable is reused.

Corrected source head:
`1d2a75a479a8e9f87e4b965e2189c52402d228a9`.

Exact-head validation for that corrected commit:
- Build and boot-test ProsenjitOS run `48508573710`: completed **SUCCESS**.
- Security architecture checks run `48508573731`: completed **SUCCESS**.

This validates compilation and the configured Build/Boot and Security
Architecture checks for the corrected head. It does not validate a production
typed EVENT adapter: the EVENT queue still uses the legacy primary wait
callbacks, and the deferred worker still has no EVENT producer integration.
The next implementation remains the typed EVENT owner adapter plus
post-unlock notification batch and coordinated attach path. Keep PR #767
Draft/Open/Unmerged until those production gates and their tests pass.


### Coordinated arm/recheck call-graph audit — 2026-12-10

Rechecked the thread lifecycle and EVENT queue after the deferred-worker
foundation. This audit narrows the adapter boundary before production edits:

- `thread_wait_registration_arm_and_block_coordinated()` transitions ARMING
  to PENDING, then visits each published link, acquires exactly that owner's
  lock, validates the link, and invokes `recheck_locked()`. If a recheck
  claims completion, it calls the coordinated completion/drain path without
  sleeping. Otherwise it commits RUNNING to BLOCKED only while the coordinator
  remains PENDING.
- The generic production arm path does not call `claim_locked()` directly;
  the owner-specific `recheck_locked()` must claim through
  `pros_wait_registration_claim_link()`. The typed owner callback matrix in
  `thread.c` exercises callback shape, but it is not an EVENT queue integration
  test.
- The EVENT queue validator currently rejects any registration that does not
  carry the legacy BLOCKED + `wait_kind/wait_channel/wait_ops` tuple. Therefore
  merely adding an EVENT `pros_wait_owner_ops` table or attaching typed links
  would make existing EVENT validation fail. Dual-mode validation must
  distinguish legacy links from typed coordinator-bound links and verify each
  mode's separate invariants.
- Existing `event_wake_waiters_locked()` immediately calls the legacy
  scheduler wake path and detaches the queue node. A typed link must instead
  claim the shared coordinator and acquire a strong thread pin while the
  global object lock stabilizes the registration. It may submit the worker
  token only after dropping that lock. It must not be detached by the signal
  producer: generic coordinated drain owns detach-before-READY.
- The hardest unresolved EVENT invariant is auto-reset signal ownership when a
  different wait-set member wins. The EVENT adapter must preserve/reassign an
  already-reserved signal if this EVENT link loses the coordinator race;
  consuming it at claim time or dropping it during detach would lose a valid
  signal. Mixed legacy and typed waiters must retain exactly-one assignment.
- The typed `retry` callback is used by legacy scheduler retry only when a
  thread has a primary `wait_channel/wait_ops` tuple. A coordinated registration
  intentionally has no such tuple, so its retry/republication contract must
  be driven by the deferred worker and owner notification path, not by
  pretending it is a legacy wait.

**Safe implementation order:** first implement typed EVENT queue validation,
locked owner lifetime callbacks, all-or-nothing publish, and detach-only queue
removal; then add the bounded post-unlock notification batch and auto-reset
reservation transfer; finally expose the coordinated EVENT attach wrapper and
test signal-during-ARMING, signal-vs-other-owner winner, manual broadcast,
auto-reset handoff, revoke, and worker enqueue retry. Do not enable typed
attachments before the producer batch and signal-preservation path are present.

No production EVENT migration is claimed by this audit. PR #767 remains
Draft/Open/Unmerged.


### Follow-up CI disposition — 2026-12-10

The previously observed Build/Boot run for documentation head
`135ccae05f0ef4f3da0528efa2286b6d9af76b92` has now reached a terminal
state: **cancelled** (run `48512485658`). Its `build` job was still
in progress at the last job inspection; no successful exact-head build/boot
result was produced. Security Architecture run `48512485788` completed
successfully. The later documentation head
`9e2d4acc9e7b38b69c7dc2870a29ffd2e50c20df` has no associated pull-request
workflow run in the queried run list.

This is not a source-code regression result and must not be recorded as a
Build/Boot pass. The next code-bearing commit must receive fresh exact-head
Build/Boot and Security Architecture checks; if GitHub does not trigger them
for the PR head, dispatch/trigger the repository's supported workflow rather
than reusing an older run.

### Exact source refresh (2026-12-10, PR #767 head 1cf3b60a30cc42a724f6f459aa815fed2086082a)

The implementation was re-read from the PR branch before any EVENT changes. This refresh supersedes earlier statements that the thread-level arm/block and deferred worker foundations were absent.

Confirmed existing thread/scheduler integration:

- `thread_wait_registration_arm_and_block_coordinated()` verifies the active generation and complete typed-link publication, arms the coordinator, locks and rechecks each owner independently, completes synchronously if a condition wins during recheck, and otherwise commits RUNNING to BLOCKED.
- `thread_wait_registration_drain_coordinated()` transitions COMPLETED to DRAINING, then acquires one owner lock at a time, validates and detaches that owner's queue link, accounts the coordinator drain, unlocks, and only then dispatches the owner-reference release.
- `thread_wait_registration_complete_coordinated()` retires the coordinator after all links drain, copies the immutable result into the thread completion record, and publishes READY only after drain. If run-queue enqueue fails, it restores BLOCKED and the original syscall frame so the deferred worker can retry.
- `wait_worker.c` owns a retained thread token until the complete detach-before-READY transaction succeeds. It retries completion a bounded number of times and quarantines rather than dropping an unresolved pin.
- `thread_wait_deferred_retain_locked()` is available for acquiring the producer-side strong thread pin while the EVENT owner lock stabilizes the registration pointer. The pin must be submitted after dropping the EVENT lock through `thread_wait_worker_submit_pre_retained()`, which consumes the pin on every return path.

Confirmed remaining EVENT production gap:

- `object_event_valid_locked()` currently accepts only BLOCKED waiters whose thread-wide `wait_kind / wait_channel / wait_ops` tuple names the legacy `event_waiter_ops`. It does not validate coordinator-bound typed links.
- `event_waiter_detach_locked()` uses legacy `thread_wait_registration_unpin()`; this is not the typed coordinator drain protocol and must not be reused for coordinated links.
- `event_wake_waiters_locked()` calls `thread_wake_from_wait_owner_outcome()` and detaches while the EVENT lock is held. The coordinated path must instead claim the shared coordinator and acquire a strong thread pin under the EVENT lock, then submit the deferred token after unlock. The legacy path must remain unchanged.
- Auto-reset EVENT signal assignment is represented by `wake_pending[]`. The typed migration must preserve or reassign an assigned signal if another wait-set owner wins; it must not consume the signal merely because this EVENT link attempted a claim.
- The current code has no EVENT `pros_wait_owner_ops` adapter or coordinated EVENT queue-publication entry point. Do not claim EVENT multi-owner support until both exist and the mixed legacy/typed invariants and regressions pass.

Validation at this exact PR head:

- Security architecture checks: completed SUCCESS.
- Build and boot-test ProsenjitOS: completed SUCCESS.
- These exact-head workflows validate the existing code and tests; they do not establish production EVENT/IPC multi-owner integration, timeout support, WaitAny/WaitAll syscalls, or SMP safety.

Next safe implementation slice remains the EVENT adapter as a complete unit: locked retain/release and lock callbacks; all-or-nothing typed queue publication; strict dual-mode queue validation; persistent-condition recheck/claim; detach-only queue removal; cancellation preflight; and a bounded post-unlock notification batch with retained thread pins. Add focused mixed-mode, ARMING recheck, manual-reset fanout, auto-reset handoff, revoke, queue-full, and worker retry tests before migrating IPC. Keep PR #767 Draft/Open/Unmerged until those tests and exact-head CI pass.

### EVENT self-test coverage audit (same source refresh)

The existing `object_selftest()` already covers substantial legacy EVENT behavior and these tests must be preserved:

- Manual-reset persistence and explicit reset; auto-reset single-consumption.
- Scheduler-backed legacy waiters, enqueue-failure rollback, retry of the same assigned auto-reset waiter, and prevention of cancellation while an auto-reset signal is assigned.
- Manual-reset wake retry after reset; revocation wake; malformed/foreign legacy wait-ops rejection.
- Duplicate waiter registration, bounded queue capacity, retained EVENT reference accounting, and fail-closed detach corruption.

The test fixture `object_event_selftest_register_waiter()` builds legacy single-owner registrations. The current tests therefore do **not** establish any of the following typed/coordinated cases:

- EVENT owner-ops publication/rollback and typed link lifetime.
- A single thread linked to EVENT plus another owner, with one winner and detach-before-READY ordering.
- EVENT notification claiming a shared coordinator while preserving the retained thread pin until the worker consumes it.
- Auto-reset reservation transfer when a different wait-set member wins.
- Mixed legacy and typed waiters in one EVENT queue, including manual-reset fanout and revocation.
- Queue-batch overflow or worker-submit failure with a claimed coordinator and retained pin.

Implementation guard: do not replace or weaken the existing legacy tests. Add separate coordinated fixtures using a real active coordinated registration and generation-bound typed links. Until these tests exist and execute on the exact PR head, retain the current legacy-only production EVENT path.

## IPC production adapter migration checkpoint — 2026-12-10

The IPC backend has now been connected to the existing coordinator and deferred
worker rather than merely defining an unused operations table:

- ipc_channel_wait() selects the coordinated registration path whenever
  thread_wait_worker_is_ready() confirms the worker lifecycle and gate are
  RUNNING. CPL3 entry is reached only after the kernel starts that worker.
- The production registration reuses the existing channel->waiters[] array
  and pros_wait_registration_link records. It does not create a second queue
  or parallel reference counter.
- Owner condition check, object retain, typed link attachment, coordinator
  publication, and channel queue insertion are one channel-lock transaction.
  The ARMING state suppresses premature worker submission; the arming pass
  rechecks the channel condition before BLOCKED publication.
- IPC send, revoke, retry, cancellation, and worker drain route coordinated
  links through the IPC owner-ops table. Thread pins and channel references
  are released only after the corresponding detach/worker transaction.
- A legacy single-owner path remains only for boot-time scheduler regressions
  that execute before worker initialization. It shares the same waiter array
  and is bypassed by runtime CPL3 waits after worker startup.

The source migration and a source-integration regression are committed
on the existing Phase 2 branch. The regression checks the single owner-ops
table, public wait dispatch, coordinator registration sequence, deferred send
and revoke handoff, worker startup ordering, and one bounded waiter array.
Exact-head Security Architecture run #13999 and Build/Boot run #14512 both
passed on commit 29e8342, including kernel build, ISO QEMU and native BIOS QEMU.
This is not an end-to-end IPC runtime stress pass; SMP and physical hardware
remain separate gates.

### Production EVENT worker handoff integration — 2026-12-11

The existing EVENT backend already contains the typed `pros_wait_owner_ops`
adapter and routes `object_event_wait_block()` through coordinated
begin/publish/arm. This checkpoint avoids adding a second EVENT waiter queue:
it retains the existing bounded `pros_event_object.waiters[]` array and
`wake_pending[]` state.

Implementation changes on the current Phase 2 branch:

- The deferred worker now cooperatively yields immediately after draining
  queued work and before entering the idle park handshake. This allows a kernel
  continuation made READY by the worker to resume through the cooperative
  dispatcher instead of waiting for an interrupt-frame dispatch or another IRQ.
- Added a boot regression that blocks the real bootstrap scheduler thread
  through the public EVENT wait entry, signals the EVENT, schedules the
  deferred worker, and checks queue detach, coordinator retirement, channel
  reference release, thread-object pin release, and auto-reset consumption.
- Added a second production-path regression for EVENT revocation and worker
  completion, checking that the waiter is detached before the bootstrap
  continuation resumes.
- EVENT deferred-notice commit now rolls back its reserved queue slot and
  pre-retained thread pin on non-retryable commit errors.
- The EVENT producer now acquires the thread-object pin before claiming the
  coordinator outcome. A failed pin acquisition therefore cannot leave a
  terminal COMPLETED coordinator without a deferred worker token. Losing
  claims release the pin through a lock-aware non-finalizing reference path.
- Blocking EVENT registration now fails before publication unless the deferred
  worker is started and accepting work. The already-signaled fast path remains
  available before worker startup because it does not require a worker.
- EVENT revocation is retryable after its persistent revoked flag is set. If
  bounded notification capacity is temporarily unavailable, a repeated revoke
  can process remaining waiters; the API now reports wake/commit failures
  rather than silently returning success.
- Security source guards check the single typed EVENT owner table, public
  coordinated wait path, existing bounded queue, revoke retry path, and boot
  regression marker. Build/Boot now requires the runtime marker in both ISO
  and native BIOS QEMU logs.

Added a deterministic object self-test for mixed legacy/coordinated auto-reset
handoff: a coordinated waiter receives an assigned signal, loses to
cancellation before worker completion, and its signal is transferred exactly
once to the next legacy waiter. The test checks both registrations detach,
the EVENT owner reference returns to baseline, and the legacy waiter is
published READY exactly once.

Added production worker-queue saturation regressions for both EVENT
operations. They reserve every bounded deferred-queue slot, verify the first
revoke or SetEvent returns failure without claiming or detaching the waiter,
release the reservations, retry the persistent operation, and verify worker
completion and reference retirement. Both paths check that the coordinator
remains PENDING until a token can be reserved. The mixed auto-reset,
SetEvent-retry, and revoke-retry regressions are required by the ISO and native
BIOS QEMU serial-log gates.

The source is committed, but this new runtime regression has not yet been
executed. Exact-head Security Architecture and Build/Boot (including both QEMU
paths) remain deferred until the EVENT implementation and cross-check are
complete. EVENT mixed legacy/coordinated auto-reset handoff stress, worker
queue saturation/revoke retry, WaitAny/WaitAll, timeout/deadline worker,
Windows HANDLE wait syscall/result mapping, and SMP validation remain open.


### IPC production runtime handoff and teardown regression repair — 2026-12-11

A follow-up exact-source review found that the IPC coordinated adapter was
wired into the production queue but did not yet have the same CPL3-bootstrap
worker handoff coverage that had been added for EVENT. Added a boot regression
through the public `ipc_channel_wait()` path using the existing
`channel->waiters[]` array and generation-bound registration links.

The new regression covers:

- IPC receive readiness notification through `ipc_channel_send()`, with the
  message remaining queued until the receiver calls `ipc_channel_receive()`;
- IPC channel revocation and deferred worker detach;
- complete deferred-worker queue saturation during send, proving the message
  is rolled back and the coordinator remains PENDING until capacity is freed;
- complete deferred-worker queue saturation during revoke, followed by a
  successful retry after capacity is freed;
- waiter-link removal, owner/thread reference balance, and registration
  retirement after each completion.

The ISO and native BIOS QEMU workflows now require both IPC production
handoff markers, and the wait-coordinator source guard checks the runtime
fixture and retry assertions. No second IPC queue or waiter representation was
introduced.

The latest prior exact-head Build/Boot run exposed a separate teardown defect:
a fully completed coordinated registration was retired with a terminal
SIGNALED result, but generic process termination validation treated the
retired registration as invalid and only accepted CANCELLED. The thread
registration validator now recognizes a retired, idle generation only when
the coordinator and completion records agree on the same terminal outcome and
winner. Process termination preflight accepts that already-detached terminal
generation, while still rejecting active/undrained non-cancelled waits. A
kernel scheduler self-test now exercises signal completion, drain, retirement,
and process termination preflight.

These changes are on the finalization work branch and have not yet been
validated by exact-head CI. The current branch remains UP-only; SMP safety,
physical hardware, timeout/deadline worker, production atomic WaitAny/WaitAll,
and the Windows HANDLE wait syscall/result mapping remain open gates.


### Shared registration deadline worker implementation — 2026-12-11

The finalization branch now implements a typed TIMEOUT owner link and bounded
deadline queue in the existing deferred worker. EVENT and IPC timed-wait
entry points publish the timeout link as part of the same coordinated ARMING
generation; immediate expiry is rechecked before BLOCKED publication. The
worker claims TIMED_OUT only after reserving queue capacity and retaining the
thread, then drains every owner link before READY publication. A full deferred
queue leaves the registration PENDING and retryable. Worker shutdown is
blocked while deadline links remain.

Boot regressions cover asynchronous EVENT timeout completion and immediate
IPC timeout registration. Exact-head CI has not yet been run for this work
branch. Windows HANDLE syscall/result mapping, atomic production WaitAny/All,
process/thread wait owner queues, SMP and physical hardware remain open.

### Production EVENT WaitAll owner integration — 2026-12-11

The coordinated EVENT owner now supports WaitAll in the same registration
lifecycle used by WaitAny and the deadline worker:

- Added registration-level WaitAny/WaitAll mode and expected object count.
  Mode selection is rejected once owner links have been published.
- WaitAll readiness is scanned across all linked EVENT owners while holding
  the shared object/EVENT spinlock. The coordinator is claimed once only after
  every event is ready. Auto-reset signal state is consumed as one commit;
  manual-reset state is preserved.
- If only a subset is ready, the registration stays PENDING and no signal is
  consumed. Timeout/revocation/cancellation detach returns any auto-reset
  reservation through the existing post-detach handoff path.
- Boot regressions cover partial readiness, atomic success, manual-reset
  persistence, initial auto-reset consumption, duplicate object rejection,
  timeout rollback and revocation rollback.

The new code is committed on
phase2/waitability-finalization-20261211; exact-head Build/Boot and Security
Architecture CI have deliberately not been run yet.

Remaining production gates are explicit: blocking PROCESS/THREAD HANDLE owner
queues, complete Win32 WAIT_FAILED/LastError mapping, true CPL3 blocking and
resume validation, and whole-kernel SMP support/stress. The existing EVENT
spinlock is cross-CPU atomic, but process/thread registries and scheduler
state remain UP-oriented; no SMP safety claim is made.


## 2026-12-11 — PROCESS/THREAD coordinator regression hardening

The finalization branch now has stronger boot regression fixtures for the
coordinated PROCESS and THREAD owner adapters:

- Mixed PROCESS+THREAD WaitAll begins with both owners unsignaled. The test
  arms and blocks the waiter, transitions only the PROCESS owner to ZOMBIE,
  and verifies the coordinator remains PENDING and the waiter remains BLOCKED.
  The THREAD owner then transitions to DEAD; only the second recheck may
  complete the wait.
- PROCESS WaitAny registers two distinct process owners and signals only the
  second. The immutable completion record must report winner index 1.
- Both terminal paths inject a one-shot scheduler enqueue failure. The first
  completion attempt must preserve BLOCKED state and the already-published
  result; retry must queue the waiter once and preserve the exact outcome and
  winner index.
- Cleanup assertions verify all owner wait queues are empty, strong owner
  references return to their baseline counts, registration metadata is idle,
  and the synthetic READY waiter is removed before its stack-local owner
  objects leave scope.

These fixtures test the coordinator/owner adapters directly. They do not
claim that PROCESS/THREAD Windows HANDLE wait queues or their guest syscall
entry points are production-integrated.

SMP remains a separate whole-kernel blocker. The wait-completion contract
explicitly describes the current integration as UP-only; process/thread
registries and scheduler run-queue/current-thread state are not yet protected
by a per-CPU scheduler design and global synchronization. Do not infer SMP
safety from atomic coordinator primitives or the shared object-owner lock.

No compilation, runtime test, QEMU, or CI was run for these changes. Exact-head
Build/Boot and Security Architecture workflows remain deferred until the
remaining implementation and hardening gates are complete.


### Host-parallel WaitAny/WaitAll aggregation stress

The host lifecycle suite now includes four pthread signalers racing on one
WaitAny/WaitAll set across 10,000 generations per mode. It asserts exactly one
signal call reports the winner, the completion record is terminal exactly
once, WaitAny retains the winning object index, and WaitAll returns no winner
index. The source guard requires this regression to remain present.

This is a concurrency test of the atomic wait-set/coordinator primitive only.
It does not exercise kernel run queues, process/thread registries, IRQ
exclusion, owner queue lifetime, or AP startup. Whole-kernel SMP remains
unverified and blocked on a per-CPU scheduler/registry synchronization design.
The host test has not yet been compiled or run.
 
### Timeout-versus-signal concurrency gate

A second host stress scenario races four independent object signals against
the timeout completion source for both WaitAny and WaitAll, across 10,000
generations per mode. It requires exactly one successful terminal claimant
and validates that the immutable outcome and winner index match that claimant.
The lifecycle script checks that this regression remains present.

This remains a host test of atomic coordinator primitives. It does not close
the kernel SMP gate or establish scheduler/registry safety. It has not yet
been compiled or executed.


### SMP foundation audit — 2026-12-11

A fresh source audit of the finalization branch confirms that a safe scheduler
spinlock cannot be added as a local edit to `thread_irq_save()`:

- `kernel/thread.c` still has global `runq_head`, `runq_tail`,
  `current_thread`, and `thread_registry` state. Its IRQ-save critical
  sections disable interrupts on the calling CPU; they do not serialize a
  second CPU.
- `kernel/process.c` has a single global `process_irq_depth` and global
  process registry/current-process state. The source comments explicitly
  describe the process callback/owned-slot model as UP-only.
- The audited kernel/thread/process source files contain no AP startup,
  per-CPU current-thread storage, or CPU-local lock-owner/recursion mechanism.
  No APIC/LAPIC startup path was found in these files.
- A naive global spinlock around `thread_irq_save()` would deadlock on nested
  calls and can introduce lock-order inversion with object-owner locks.
  Correct conversion requires a designed per-CPU execution identity, nested
  IRQ-lock semantics, and a whole-kernel lock-order audit across scheduler,
  process, object, IPC, and timer paths.

Therefore no unsafe partial SMP lock conversion is being committed. The
coordinator's host-parallel signal and timeout races are strengthened, but
whole-kernel SMP remains a hard blocker. The new stress cases and all kernel
regressions remain uncompiled/unexecuted pending completion of the source
hardening phase; CI/CL is still intentionally deferred.
