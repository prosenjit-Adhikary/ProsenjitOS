# Windows HANDLE Timeout — Exact-Head Audit

Date: 2026-12-06  
Repository: ProsenjitOS  
PR: #767  
Audited branch head: `17066df7a9cb929b5120a14b57cd155734764d2c`

## Scope

Audit the current timeout integration boundary before changing scheduler, EVENT queue, or timer IRQ behavior. This document records source facts and implementation blockers; it does not claim timeout support is implemented.

## Exact-source findings

### Timer

- `kernel/timer.c` exposes `timer_ticks()`, `timer_frequency_hz()`, and `timer_uptime_ms()`.
- `timer_dispatch()` only increments `ticks` and `irq_count`; it does not inspect deadlines, expire waiters, or schedule deferred timeout work.
- `timer_uptime_ms()` now uses quotient/remainder conversion and saturates at `UINT64_MAX`, avoiding the overflowing intermediate `ticks * 1000`. `timer_selftest()` checks zero, one-second, sub-second rounding at the actual PIT frequency, and saturation with a low-frequency boundary fixture. This change is committed but still requires exact-head CI on the latest branch head.
- PIT tick granularity is not a high-resolution clock. Finite timeout semantics must document rounding and avoid claiming sub-tick precision.

### Interrupt and scheduler path

- `kernel/idt.asm:isr32` calls `timer_dispatch()`, then `timer_should_preempt()`, acknowledges the PIC, and may call `thread_schedule_interrupt()`.
- Timer preemption occurs only on selected ticks. General CPL3-origin frames remain fail-closed; the ISR now has a narrow boot-regression allow-list for the single VFS-spawned CPU-bound test child, with repeated frame/IF/TSS-RSP0 observations. This does not enable arbitrary CPL3 callers.
- Therefore a timeout implementation cannot assume that expiring a waiter in timer IRQ context immediately schedules a woken CPL3 thread.
- IRQ0 enters with interrupts disabled. Any expiry path must be bounded, allocation-free, and must not run finalizers, usercopy, or blocking operations in interrupt context.

### Waiter and EVENT ownership

- `struct pros_thread` now embeds a generation-tagged exactly-once completion record alongside `wait_kind`, `wait_channel`, and `wait_ops`; it still has no timeout deadline or timeout-queue membership fields.
- The production EVENT backend in `kernel/object.c` uses the global `object_handle_lock` (with local IRQ exclusion) to serialize event state, waiter membership, object references, wake-pending state, and detach.
- EVENT registration retains the event object before publishing the blocked thread and queue entry.
- EVENT cancellation detaches the waiter and releases the registration-held event reference. Auto-reset pending-signal handoff is handled in the same critical section.
- EVENT wake completion now supplies explicit SIGNALED or REVOKED outcomes to the per-thread completion record. A failed enqueue leaves the waiter linked and the first terminal result immutable for retry. The completion record is shared by thread wake, EVENT and IPC owner paths, but it is not yet a wait-set coordinator and has no timeout-queue linkage.

## Blocking issues before timeout code can be safely merged

1. **Single completion authority:** extend the existing per-thread completion record into the wait-registration lifecycle so timeout, signal, cancellation, termination, and revocation all compete through one authority; ensure multi-object wait sets share one record.
2. **Queue ownership and lock order:** do not add an independent timer lock that nests unpredictably with `object_handle_lock` or scheduler state. Define one owner for registration, deadline membership, completion, and detach. On the current UP kernel, local IRQ exclusion is not an SMP lock.
3. **Timer-to-scheduler handoff:** IRQ0 may mark deadlines due and enqueue bounded deferred work only. Scheduler wake, waiter-owner callbacks, object release/finalizers, and any operation that can take unrelated locks must execute in a safe non-IRQ context.
4. **Lifetime:** timeout entries must retain the wait registration/thread until removal is complete. Cancellation must unlink the deadline before storage can be reclaimed; stale timer pointers are forbidden.
5. **Auto-reset correctness:** a timeout must not consume an EVENT signal. If signal and timeout race, the winning completion must decide signal consumption under the same serialization point as EVENT state.
6. **Time conversion:** define signed Win32 timeout conversion, INFINITE handling, overflow rejection/saturation, and PIT tick rounding. Compare absolute monotonic deadlines with wrap-safe arithmetic.
7. **Wake retry:** a failed run-queue enqueue must preserve exactly one committed outcome and allow retry without consuming a second signal or releasing references twice.
8. **CPL3 progress:** the timer path currently gates CPL3-origin preemption. The wait syscall's blocked continuation and kernel idle/scheduler path must be proven to make timed-out user threads runnable and eventually resumed.
9. **SMP gate:** the current object/scheduler registries are UP-oriented. Do not describe this timeout path as SMP-safe until shared state has real cross-CPU synchronization and stress coverage.

## Safe implementation sequence

1. Specify the shared wait-completion state machine and ownership contract, including terminal result values and reference ownership.
2. Implement the coordinator/registration lifecycle in non-IRQ context, initially retaining the explicit UP gate.
3. Add a bounded, allocation-free timer expiry handoff that only marks due registrations and defers completion work.
4. Integrate EVENT signal and timeout arbitration under the coordinator's serialization point.
5. Add cancellation/termination/revocation unlink paths and retry-safe enqueue failure handling.
6. Add deterministic tests for deadline ordering, equal deadlines, timeout-vs-signal, timeout-vs-cancel, revoke-vs-timeout, repeated cancel, queue saturation, and reference counts.
7. Only then proceed to wait-any/wait-all and guest ABI/CPL3 work.
8. Keep the requested final exact-head CI deferred until all implementation and hardening gates are complete.

## Validation status

- Source inspection plus overflow-safe timer conversion hardening is recorded at the audited head.
- No timeout queue, shared completion coordinator, or deferred timer worker is implemented; no timeout support is claimed.
- Exact-head Build/boot-test run `47650460925` and Security Architecture run `47650460889` passed on `17066df7a9cb929b5120a14b57cd155734764d2c`. ISO QEMU passed; native BIOS QEMU was skipped.
- Physical hardware and SMP validation remain separate pending gates.


## Post-EVENT source audit and timeout design gate (2026-12-06)

### Current branch facts

- The production EVENT backend is now present: `object_event_wait_block()`
checks signal state, retains the event object, installs a typed EVENT wait
registration, and publishes the waiter under `object_handle_lock`.
- Manual-reset and auto-reset signaling, bounded waiter membership,
`wake_pending`, owner-locked wake/retry, cancellation handoff, and revocation
wake/detach are implemented and covered by boot-time regression fixtures.
- `object_handle_lock` is a global atomic spinlock acquired with local IRQ
exclusion. It serializes object refs, handle tables, event state, waiter
membership, and revocation. It is not safe for an IRQ handler to spin on this
lock on another CPU; the timer IRQ must not acquire it.
- `timer_dispatch()` still only increments the monotonic tick and IRQ count.
There is no deadline queue, timeout scan flag, or deferred timeout worker.
`timer_should_preempt()` currently requests preemption only every tenth tick.
- `kernel/idt.asm:isr32` still explicitly skips scheduler entry for CPL3-origin
timer frames. A CPU-bound guest thread can therefore delay any design that
depends on timer-driven scheduling until a syscall or other kernel entry.
- There is no dedicated idle/deferred-work thread. The existing interrupt
scheduler can select runnable threads, but that does not itself provide a
safe thread-context executor for timeout finalization.
- The event waiter queue is still single-object and stores thread pointers. Each
  thread now embeds a generation-tagged exactly-once terminal completion record
  (SIGNALED/TIMED_OUT/CANCELLED/TERMINATED/REVOKED) with an immutable winner
  index. EVENT and IPC owner wake paths publish explicit SIGNALED/REVOKED
  outcomes, and enqueue retry preserves the first result. This is not yet a
  reference-counted shared wait-registration/wait-set coordinator: there are
  no multi-object links, no registration-owned object/thread pins, and no
  deadline membership.

### Required coordinator contract before timeout implementation

Use one wait-registration object as the lifetime and completion authority.
The registration must pin the waiting thread and every referenced waitable
object until all object-queue links and timeout-queue membership are detached.
Its state must be explicit and monotonic:

`PENDING -> SIGNALED | TIMED_OUT | CANCELLED | TERMINATED | REVOKED`

Only one transition out of PENDING may commit. The winner stores the final
Win32-compatible outcome and, for wait-any, the original handle-array index.
All losing paths become no-ops; they must not consume another auto-reset
signal or release a reference twice.

The event state and wait completion must share one serialization point.
Signal must not mark an auto-reset event consumed unless the signal completion
wins. Timeout must not consume any event state. Wait-all must test every object
and consume all auto-reset events in one commit; partial success consumes none.

### Timer and deferred-work constraints

- Use absolute monotonic PIT ticks for deadline ordering. Do not build a
deadline from `timer_uptime_ms()` and then compare rounded milliseconds.
- Convert finite millisecond intervals to ticks with checked quotient/remainder
arithmetic and round up to the next PIT tick. Treat Win32 `INFINITE` as a
separate no-deadline state. Reject or saturate overflow deterministically.
- `timer_dispatch()` must remain bounded and allocation-free. It must not
walk object wait queues, acquire `object_handle_lock`, invoke owner callbacks,
run finalizers, release object references, perform usercopy, or block.
- Establish a deferred-work execution path before adding timeout completion.
The IRQ path may publish only a bounded pending indication. A safe kernel
worker/scheduler context must scan due registrations, arbitrate completion,
detach links, wake threads, and release references outside IRQ context.
- The design must prove how the deferred worker is made runnable even when
there is no ordinary runnable thread, and how a CPU-bound CPL3 thread is
preempted often enough for finite timeout semantics to hold.
- A failed run-queue enqueue must preserve the committed timeout/signal result
and retain the registration for retry. It must not re-arm the deadline or
consume a second signal.
- The first timeout implementation remains explicitly UP-only unless the
scheduler/run queue, timer handoff, wait coordinator, and process/thread
registries all have real cross-CPU synchronization and stress evidence.

### Updated implementation order

1. Define the shared registration structure, ownership/reference rules, terminal
state machine, lock order, and wait-result representation.
2. Refactor the current single-object EVENT queue to store/complete that
registration without regressing manual-reset, auto-reset, enqueue-retry,
cancellation, and revocation behavior.
3. Add a safe deferred-work worker and CPL3 timer-preemption proof; keep IRQ0
free of object callbacks and reference finalizers.
4. Add a bounded timeout queue with cancellation-safe unlink and due-work
retry; use absolute PIT ticks and checked millisecond-to-tick conversion.
5. Add deterministic signal-vs-timeout, timeout-vs-cancel, revoke-vs-timeout,
equal-deadline, queue-saturation, reference-balance, and worker-starvation tests.
6. Add atomic wait-any and wait-all over the same registration coordinator.
7. Add the guest wait syscall, bounded usercopy, access checks, Win32 results
and LastError mapping, then CPL3 end-to-end stress.
8. Run the final exact-head CI only after implementation and hardening are
complete. Native BIOS and physical hardware remain separate gates.

### Verification boundary

The source audit and timer conversion edit are not timeout implementation.
The latest exact-head CI was run on descendant candidate `17066df7a9cb929b5120a14b57cd155734764d2c`: Build/boot-test run `47650460925` and Security Architecture run `47650460889` both completed successfully. The ISO QEMU step passed; native BIOS QEMU was skipped by changed-path policy.
Native BIOS and physical hardware validation remain separate.


## IPC cancellation regression follow-up (2026-12-06)

The latest boot regression exposed a distinct cancellation-contract gap that must not be hidden by the test-only recovery sequence:

- `ipc_channel_cancel_waiter()` removes the thread from the channel waiter array but leaves `wait_kind`, `wait_channel`, and `wait_ops` attached to the blocked thread.
- The generic `thread_wake()` path validates an attached typed owner through its backend. Since the IPC queue entry has already been detached, that validation correctly rejects the stale registration.
- The current boot fixture explicitly clears those three fields before calling `thread_wake()`. This makes the regression fixture pass, but it is not a production cancellation API and must not be treated as proof that cancellation and wake are safely composed.
- A production fix must make detach and registration retirement one owner-serialized operation, or introduce a scheduler-owned cancellation/completion operation with an explicit terminal result. It must preserve retry behavior if run-queue enqueue fails and must not permit a concurrent signal/revoke/timeout path to act on a detached registration.
- Do not simply clear the fields in callers or relax `thread_wait_registration_valid()`; either approach can bypass owner lifetime and race protection.

**Status:** documented blocker; production IPC cancellation/registration retirement remains to be implemented and covered by a focused regression. The passing CI confirms the current boot fixture, not this broader production contract.


## IPC cancellation production fix (2026-12-06)

The production cancellation gap identified above has now been addressed in source:

- Added `thread_retire_wait_from_owner()`, a trusted-backend helper that requires the owner lock to be held and verifies the thread is still blocked, the typed owner kind and pointer match, and the registered wait-ops table is complete before clearing the three registration fields.
- `ipc_channel_cancel_waiter()` now performs registration retirement while still holding the IPC channel lock and before removing the waiter-array entry. If the typed registration does not match, it leaves the queue entry intact and fails closed.
- The boot regression no longer manually edits `wait_kind`, `wait_channel`, or `wait_ops`. It asserts cancellation has retired all three fields, confirms a repeated cancel returns EEMPTY, and then verifies the generic scheduler wake resumes the blocked syscall continuation.
- The scheduler still owns the BLOCKED-to-READY transition; cancellation only detaches the IPC owner registration. This preserves the intended split while making detach and typed-owner retirement atomic with respect to IPC send/revoke/cancel operations.

**Validation boundary:** source edits are committed on the PR branch. Exact-head Build/boot-test and Security architecture CI are pending for the current branch head. The prior CI pass does not validate this new production fix. This change does not implement timeout deadlines, a deferred worker, shared wait completion, wait-any/wait-all, CPL3 timeout progress, or SMP safety.


## Shared wait-registration design gate (2026-12-06)

The current source audit confirms that IPC and EVENT still use separate owner queues containing raw `pros_thread *` entries. The thread carries one typed owner tuple (`wait_kind`, `wait_channel`, `wait_ops`); EVENT separately retains its object while queued, while IPC's waiter lifetime is bounded by its owner/channel teardown contract. This is not yet a shared registration suitable for wait-any/wait-all or deadlines.

The shared coordinator must be a per-wait registration with an explicit, single-winner terminal transition:

```
IDLE -> PENDING
PENDING -> SIGNALED | TIMED_OUT | CANCELLED | TERMINATED | REVOKED
```

Required invariants before implementation is considered complete:

1. One registration owns the blocked thread reference and every referenced waitable object until all owner-queue links and timeout-queue links are detached.
2. All completion sources arbitrate through one serialization point. No event/IPC owner may independently publish a second completion after the registration has left PENDING.
3. A committed terminal result is immutable. If run-queue enqueue fails, the registration retains that same result and a retry only republishes the already-committed wake; it must not consume another auto-reset signal or release any reference twice.
4. Wait-any stores the winning input index in the registration. Wait-all checks every object and consumes auto-reset state atomically or consumes none.
5. Cancellation, process termination, object revocation and timeout all detach every registered owner link before the registration can be reclaimed.
6. The timer IRQ only records bounded due-work state. It must not walk wait queues, take object locks, allocate, usercopy, run finalizers, or release references.
7. Until a deferred worker is proven to make progress while all ordinary threads are blocked and while CPL3 code is CPU-bound, timeout delivery is not considered live.
8. The first implementation remains explicitly UP-only. The current global object lock disables local IRQs but is not an SMP lock; per-channel IPC locking and scheduler/run-queue mutation also lack a complete SMP protocol.

### Implementation order after the IPC cancellation fix

- Introduce the registration state/result/index and reference ownership, initially for one object only.
- Migrate EVENT to use it while preserving manual-reset, auto-reset, wake-pending and enqueue-retry behavior.
- Migrate IPC to the same completion and cancellation protocol; remove legacy single-owner fields only after all call sites and teardown paths are converted.
- Add deferred worker liveness and a bounded absolute-tick timeout queue.
- Add deterministic winner/race/refcount/queue-saturation tests, then wait-any and wait-all.
- Only then expose the Windows guest wait syscall and its Win32 result/LastError mapping.

**Current status:** this section is a design gate, not an implementation claim. No shared registration state machine, timeout queue, deferred worker, wait-any/wait-all, or guest wait syscall has been added by this documentation change.


## Checked finite-timeout duration conversion (2026-12-06)

- Added `timer_ms_to_ticks_ceil(milliseconds, ticks_out)` as a bounded,
  overflow-checked conversion from finite millisecond durations to the
  monotonic PIT tick domain.
- Conversion uses quotient/remainder arithmetic, rounds non-zero fractional
  ticks upward (so a timeout cannot expire early), rejects an uninitialized
  timer and null output, and rejects multiplication/addition overflow.
- Timer self-tests cover zero duration, a one-millisecond duration, exact
  one-second conversion, null output, and a maximum-duration overflow case.
- This is only a time-unit conversion primitive. It does **not** create
  deadlines, add a timeout queue, arbitrate signal/timeout races, or provide
  deferred worker progress. Deadline addition must still be checked by the
  future wait coordinator.
- Source commits: `7751b339eee19369bb03ea76c01240eae910fcf0` (header) and
  `b1603cb0d877bf47eb6fa2bf49f30d9599d48181` (implementation/self-test).
- Exact-head build/QEMU and security CI have not yet been run for these commits.


### Maximum-duration conversion self-test correction (2026-12-06)

- Cross-check found the first conversion self-test incorrectly assumed
  `UINT64_MAX` milliseconds must overflow for every PIT frequency. The
  kernel currently initializes the PIT at 100 Hz, where that duration is
  representable in a 64-bit tick count.
- Corrected the self-test: at frequencies up to and including 1000 Hz it
  verifies the exact quotient/remainder result; above 1000 Hz it requires
  overflow rejection. The conversion implementation itself was unchanged.
- Fix commit: `5b72ba6c6b4696a52544ed35b6f0092325b42012`.
- Exact-head Build/Boot run `47666234518` is queued/in progress; Security
  Architecture run `47666234595` passed. No exact-head build/QEMU pass is
  claimed until the build job completes.


## Per-thread completion integration update (2026-12-06)

The thread now owns a generation-tagged completion record for each typed wait.
A new registration initializes a fresh generation before queue publication.
Owner wake paths claim a terminal reason once; a failed run-queue enqueue
retains the result and a later retry republishes the same winner. EVENT and IPC
supply explicit signal/revocation reasons. Owner-serialized cancellation
retirement commits CANCELLED unless a prior terminal result already won.

This does not satisfy the full timeout coordinator gate above: wait registrations
are still represented by owner-specific thread queues and a typed owner tuple;
there is no independent refcounted registration, deadline queue, deferred
worker, multi-object wait-set or wait-any/all support. Timer IRQ remains
allocation-free and does not perform waiter completion.


### Win32 DWORD timeout decoding (2026-12-06)

- Added `timer_win32_timeout_deadline()` as the ABI-boundary conversion primitive:
  - `UINT32_MAX` (Win32 `INFINITE`) returns 1 and leaves the output untouched;
  - finite values, including zero, return 0 with a checked absolute PIT-tick deadline;
  - a null output or unrepresentable finite deadline returns -1.
- The implementation delegates finite values to the existing ceil-rounded,
  overflow-checked millisecond-to-tick and deadline-addition path.
- Added timer self-test coverage for INFINITE output preservation, zero-time
  immediate deadline, finite one-millisecond deadline, and invalid output.
- This does not implement a wait registration, deadline queue, deferred
  worker, timeout arbitration, or a Win32 wait syscall. INFINITE must be
  represented by absence of timeout-queue membership in the future coordinator.
- Commits: `9eb916752aea121bd4383eea8c9901c414ad3506`,
  `262f40e4aead44a8046941b8654bfd1a54f53912`,
  `e115b172eb835939822054751b4af2c37382b02b`.
- Exact-head CI must be checked against the final commit, not earlier runs.


### WaitAny / WaitAll result aggregation primitive (2026-12-06)

- Added a bounded 32-object result aggregator to
  `kernel/include/wait_completion.h`.
- WaitAny records the object index that wins the shared completion CAS.
- WaitAll uses an atomic 32-bit signal bitmap, ignores duplicate reports, and
  publishes success only after every configured index has reported signaled.
- Timeout/cancel/terminate/revoke outcomes use the same single-winner record.
- Added kernel self-test coverage for WaitAny winner identity, WaitAll partial
  and duplicate reports, the 32nd bit, timeout winning before later signals,
  and invalid object-count/mode/index inputs.
- This is deliberately **not** the shared registration coordinator. It does
  not retain object/thread references, attach/detach owner queue links, lock
  multiple event objects, reserve auto-reset events, or schedule a blocked
  thread. No Win32 wait syscall is wired to it yet. Those lifecycle operations
  must be implemented before exposing WaitAny/WaitAll to user mode.
- The aggregator's signal bitmap is atomic, but the overall kernel wait path
  remains UP-only until scheduler/object lock and lifetime rules are audited
  for SMP.
- Commits: `6fceffecf4d964c831f845b67fd6b53a80b065a4`,
  `ed6e01acf133c9ddb957be945e403b9a380a22e4`,
  `b7054869033ebb741367228d75a9126bc741fcca`.
- Exact-head CI must be checked on the final commit.

## Exact-head correction — shared registration links and waitability boundary (2026-12-07)

This section supersedes older statements in this document that describe the EVENT/IPC queues as storing raw thread pointers or say that no shared registration-link record exists. Those statements predate the registration-link migration and are stale.

### Verified at branch head 9e7cfa1839a13cd79865b32a2a7a9be096f22bfe

- `pros_thread` embeds a generation-tagged `pros_wait_registration`; EVENT and IPC queue entries are pointers to `pros_wait_registration_link` nodes, not raw `pros_thread *` entries.
- The registration tracks a base reference plus one reference per linked owner/deadline node, and validates registration identity, generation, owner, kind, link state, and reference/link-count consistency.
- `thread_wait_registration_attach_link()` and `thread_wait_registration_detach_link()` support independent attachment and detachment of additional links. The scheduler self-test exercises a primary EVENT link plus two additional links, completion, and independent detach.
- The current registration link table reserves one additional slot for a future deadline link. This is storage capacity only; there is no production deadline queue or timer-owned link yet.
- The thread still has one primary `wait_kind / wait_channel / wait_ops` callback tuple. Current production EVENT and IPC backends each register one primary owner. Additional registration links do not yet have a general per-link callback/owner lifecycle, so this is not yet a complete multi-object wait coordinator.
- `pros_wait_set` now supports up to 64 objects and carries WaitAny winner-index / WaitAll aggregation results. It remains an aggregation primitive: it does not atomically acquire/consume multiple EVENT states, manage all owner queues, or itself wake a blocked thread.
- `thread_wake_from_wait_owner_result()` preserves a committed WaitAny winner index across enqueue failure/retry. This is scheduler result plumbing, not production WaitAny.
- `timer_dispatch()` still only increments monotonic ticks and IRQ count. It does not scan deadlines, enqueue deferred work, or complete timed-out registrations.
- `kernel/idt.asm:isr32` consults a narrow test allow-list for CPL3-origin frames: the dedicated VFS-spawned regression child has passed repeated timer-driven handoff in ISO and Native BIOS QEMU, while all other CPL3 threads remain fail-closed. This is not yet a general CPL3 timeout-progress guarantee; no deadline queue or deferred timeout worker exists.
- No dedicated deferred timeout worker / idle-work executor was found in the current implementation audit. IRQ0 must not acquire the object lock, invoke owner callbacks, release references, or run finalizers.

### Correct remaining implementation boundary

1. Generalize primary owner callbacks into safe per-link owner operations, preserving owner-lock serialization and exact detach semantics.
2. Make the registration itself the single completion/lifetime authority, including thread pinning, all object pins, terminal result and winner index; migrate EVENT and IPC without regressing enqueue-retry, cancellation, and revocation.
3. Establish a deferred-work execution path with a liveness proof when no ordinary thread is runnable. Keep IRQ0 bounded and allocation-free.
4. Add the absolute-PIT-tick deadline queue, cancellation-safe unlink, and timeout/signal/cancel/revoke winner arbitration. `INFINITE` must have no deadline link.
5. Implement atomic multi-object WaitAny/WaitAll, including all-or-none auto-reset event consumption and rollback on failed acquisition.
6. Add the stable guest wait syscall ABI, bounded handle-array usercopy, SYNCHRONIZE access checks, Win32 wait result and LastError mapping.
7. Generalize CPL3 preemption beyond the single boot-test child with register-sentinel, multiple-user-thread, idle/no-successor, enqueue-failure, invalid-frame and CR3-rollback coverage. Then prove finite-timeout progress and add deterministic race/refcount/queue-saturation tests.
8. SMP remains a separate gate: local IRQ exclusion and the current scheduler/object lock arrangement are not a cross-CPU synchronization proof.

### Validation boundary

At this exact branch head, Security Architecture workflow run 47742969777 and Build/Boot workflow run 47742969772 both completed successfully. This confirms the current checked-in tests/build/ISO QEMU/native BIOS QEMU workflow, but does not validate functionality that is not implemented. SMP and physical hardware remain unvalidated. PR #767 remains Draft/Open/Unmerged and must not be marked ready.


## Exact-source refresh — 2026-12-09 (PR #767 branch)

This refresh supersedes older status statements above where they conflict with the current branch source. It is a source audit, not a timeout-support claim.

### Implemented foundations confirmed at branch head `480004e3470891768971df44dbd6624120e2bf8b`

- `pros_thread` embeds a generation-bound wait registration with per-link owner metadata, reference accounting, and a coordinator lifecycle.
- The thread layer now has coordinated begin/abort, per-owner link attach/publish, arm-and-block with owner-locked condition rechecks, drain, and completion helpers. The arm/block helper verifies every published link, rechecks each owner's persistent condition under that owner's lock, and blocks only while the coordinator remains PENDING.
- Per-link owner operations include retain/release, lock/unlock, publish/detach, validation, and condition recheck callbacks. This is a stronger primitive than the earlier audit described.
- `pros_wait_set` provides up to 64-object WaitAny winner-index and WaitAll signal-bitmap aggregation. It is still result aggregation only; it does not atomically reserve/consume auto-reset EVENT state or itself register a production multi-object wait.
- Timer conversion includes checked millisecond-to-PIT-tick rounding, absolute deadline arithmetic, and Win32 INFINITE decoding.

### Production integration still absent

- Production EVENT `object_event_wait_block()` still registers through the legacy single-owner `thread_block_with_ops()` path. EVENT set/wake still completes through the legacy owner callback path.
- Production IPC wait registration/wakeup likewise remains on the legacy single-owner callback path. The coordinated multi-link helpers are not yet wired into the EVENT and IPC production queues.
- The coordinator has no production deadline link or timeout queue. `timer_dispatch()` only increments monotonic ticks and IRQ count; it does not scan deadlines or publish deferred timeout work. No safe deferred timeout worker/idle executor is present.
- The guest Windows wait syscall, bounded handle-array usercopy, Win32 wait-result/LastError mapping, and CPL3 end-to-end wait tests are not implemented.
- WaitAny/WaitAll do not yet provide all-or-none auto-reset acquisition. A signal bitmap alone is not a correct wait-all consumption protocol.
- Scheduler/run-queue and object/process/thread registry synchronization remains UP-oriented. No SMP-safety or physical-hardware claim is made.

### Exact-head validation evidence

- Build/Boot workflow run `48226540703` completed successfully on this exact head. Its job passed the DML unit-test step, warnings-as-errors kernel build, ISO QEMU boot, and Native BIOS QEMU boot.
- Security Architecture workflow run `48226540710` completed successfully on this exact head, including the wait-coordinator lifecycle and exactly-once completion race tests.
- These passes validate the implemented source and tests on this head; they do not close the production integration gaps listed above. Keep PR #767 Draft/Open/Unmerged until those gaps and their exact-head tests are complete.


### Production deadline owner and deferred timeout worker — 2026-12-11

The previous audit described only timeout conversion. The finalization branch
now adds a production deadline owner link to the shared generation-bound wait
registration:

- `PROS_THREAD_WAIT_TIMEOUT` is a typed owner kind with a single bounded
  deadline queue owned by the existing deferred wait worker. Each thread has
  one active absolute PIT deadline; the deadline is represented by a normal
  registration link, not a parallel per-thread waiter queue.
- The queue has bounded capacity, validates count/slot uniqueness and exact
  registration generation, and rejects duplicate or stale links. The
  registration's link count and the thread's deadline-active bit are cross
  checked by the scheduler validator.
- Deadline publication is part of the coordinated ARMING transaction.
  `thread_wait_registration_arm_and_block_coordinated()` rechecks the
  deadline under the deadline-owner lock, so an already-expired finite
  timeout completes synchronously without a lost wake.
- The worker scans absolute deadlines in thread context after each idle HLT
  wake. IRQ0 remains bounded: it only advances the monotonic tick source and
  never acquires owner locks, releases references, or invokes callbacks.
- For a due deadline, the worker reserves deferred completion capacity and
  retains the thread before claiming TIMED_OUT. If capacity is unavailable,
  the coordinator remains PENDING and the deadline stays linked for retry.
  Signal, timeout, cancellation, process termination, and revocation still
  arbitrate through the one registration coordinator.
- A finite deadline keeps the worker eligible for timer-driven service while
  a CPL3 thread is running. Worker shutdown/reap is rejected while deadline
  links remain.
- Added timed EVENT and IPC kernel entry points. The boot regressions require
  asynchronous EVENT timeout completion through the worker and immediate IPC
  timeout registration/retirement; ISO and native BIOS QEMU must emit the
  corresponding markers.

The branch is not yet exact-head validated. The new deadline queue and tests
must pass warnings-as-errors, Security Architecture, ISO QEMU and native BIOS
QEMU before the implementation can be called complete.

**Remaining gates:** Windows HANDLE wait syscall and usercopy/result mapping;
production multi-object WaitAny/WaitAll with all-or-none auto-reset acquisition;
process/thread wait owner queues; repeated timeout/signal/cancel/revoke stress;
SMP synchronization proof and physical hardware validation. The current
scheduler/object locking remains UP-only.
