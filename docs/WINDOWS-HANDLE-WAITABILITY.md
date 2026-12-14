# Windows HANDLE waitability contract

Status: typed production wait-owner queues exist for EVENT, PROCESS, and THREAD; the generic HANDLE wait-set dispatcher supports WaitAny/WaitAll, per-object reference retention, coordinated completion, and finite deadlines through the deferred worker. Current CPL3 end-to-end fixtures exercise EVENT HANDLEs, mixed PROCESS/EVENT WaitAny and WaitAll finite timeouts, and PROCESS/THREAD HANDLE terminal-signal queries; PROCESS/THREAD HANDLE blocking signal CPL3 fixtures, user-mode Win32 wrappers and GetLastError translation, mixed-owner race stress, SMP synchronization, and physical-hardware validation remain open.

This contract defines the next Windows HANDLE milestone on top of the existing
object lifetime, process-owned HANDLE namespace, attenuating cross-process
transfer, and object-wide revocation primitives. It is intentionally separate
from the Linux FD ABI.

## 1. Required observable semantics

The first guest-visible wait milestone must provide the documented Windows
wait result model for:

- `WaitForSingleObject` on process, thread, and event HANDLEs.
- `WaitForMultipleObjects` with both `bWaitAll=FALSE` (wait-any) and
  `bWaitAll=TRUE` (wait-all), subject to the Win32 maximum handle count.
- Finite timeout and `INFINITE` timeout, with timeout accounting based on a
  monotonic kernel clock rather than scheduler tick counts.
- `WAIT_OBJECT_0`, indexed wait-any results, `WAIT_TIMEOUT`, and
  `WAIT_FAILED` with deterministic `GetLastError` mapping.

Mutexes, semaphores, abandoned-mutex semantics, alertable waits/APCs, and
waitable timers are explicitly outside the first milestone. They must not be
silently approximated as events.

## 2. Object signal semantics

### Process and thread objects

- A process object becomes signaled only after its exit status and terminal
  state are committed. It remains signaled while the process object is alive.
- A thread object becomes signaled only after its terminal state is committed.
- Reaping a process descriptor must not invalidate a HANDLE that still owns
  the process object. The object lifetime and process registry lifetime are
  distinct; a retained HANDLE must never become a dangling pointer.
- Exit status retrieval is a separate operation and must not race the
  signal publication.

### Event objects

- Manual-reset event: set changes the state to signaled and wakes every waiter;
  it remains signaled until reset.
- Auto-reset event: set releases one eligible waiter, or stores one signaled
  state if no waiter is eligible. A successful wait consumes that state.
- Repeated set operations on an already-signaled auto-reset event must not
  accumulate an unbounded count.
- Reset clears the signaled state; it does not retract a wait already
  completed and committed.

## 3. Wait registration and lost-wakeup prevention

- A wait operation must retain every referenced object before publishing its
  wait registration. It must validate HANDLE generation, object liveness,
  object type, and SYNCHRONIZE access before blocking.
- The check-for-signaled and enqueue-as-waiter transition must be atomic with
  respect to signal publication. A signal between those operations must not
  be lost.
- Wait-any must atomically choose exactly one satisfied object and return its
  original array index. Competing signals must not complete the same wait
  twice.
- Wait-all must observe all objects signaled at one serialized commit point.
  Auto-reset events are consumed only when the complete wait-all succeeds;
  partial success must not consume any event.
- Timeout, thread cancellation, process termination, and object revocation
  must race through one completion state machine. Exactly one outcome wins;
  all other paths become no-ops and release their retained references.
- No scheduler switch, provider callback, object finalizer, or usercopy may
  execute while an object namespace lock or wait-queue lock is held.

## 4. Scheduler integration

- Blocking uses the existing thread blocked-syscall continuation contract.
  A woken guest thread must resume at the wait syscall instruction with its
  result placed in the saved user frame, following the established
  `thread_wake()` repair-before-runqueue-publication rule.
- The wait registration owns references to the thread and all wait objects
  until completion or cancellation has been fully detached.
- The initial implementation may remain explicitly UP-only, but every lock
  and ownership boundary must be designed so a later SMP conversion can add
  per-CPU scheduling without relying on local IRQ exclusion as a global lock.
- Do not hold a spinlock across a blocking operation. Do not free a wait
  registration while a signaler, timeout path, or cancellation path can still
  reference it.

## 5. Access control and revocation

- Guest `SYNCHRONIZE` and `EVENT_MODIFY_STATE` access bits are now
  defined and mapped to the minimum native READ/WRITE capabilities. Type
  validation restricts SYNCHRONIZE to process/thread/event objects and event
  mutation to EVENT objects only.
- `DuplicateHandle` continues to preserve or reduce granted access; the new
  object self-test verifies a synchronize-only duplicate cannot regain event
  mutation rights.
- Event mutation rights (set/reset) remain distinct from SYNCHRONIZE.
- Object-wide revocation makes new waits fail closed and must safely complete
  already-registered waits with a documented failure result before references
  are released.
- Cross-process transfer continues to require the existing process-object
  `DUP_HANDLE` authorization and native TRANSFER capability.

## 6. Syscall and usercopy boundary

- Guest HANDLE arrays are copied and validated into bounded kernel-owned
  storage before any wait registration is published.
- Reject zero count, count above the ABI limit, invalid pointers, duplicate
  handles where prohibited by the selected Win32 contract, stale generations,
  wrong object types, and insufficient access.
- Never retain a guest pointer across a block or scheduler switch.
- Define exact 32-bit guest return values, signed timeout conversion, reserved
  argument validation, and `GetLastError` mapping in the syscall ABI document
  before implementation.
- A failed usercopy must leave no waiter registered and no auto-reset event
  consumed.

## 7. Required regression matrix

Before the waitability milestone can leave Draft, tests must cover:

1. Process and thread transition to signaled exactly once.
2. Manual-reset wake-all, persistence, and reset.
3. Auto-reset wake-one, stored signal, consumption, and non-accumulation.
4. Wait-any index selection and competing-signal single completion.
5. Wait-all atomicity, including no partial auto-reset consumption.
6. Zero, finite, and infinite timeout; timeout versus signal race.
7. Cancellation and process exit while blocked.
8. Object revocation while blocked; stale HANDLE and generation reuse.
9. HANDLE duplication/transfer with rights attenuation.
10. Invalid guest HANDLE arrays and usercopy failure with complete rollback.
11. Repeated wait/signal/close cycles with reference and waiter counts returning
    to baseline.
12. SMP stress once AP scheduling is enabled; UP tests do not establish SMP
    safety.

## 8. Implementation sequence and completion gates

1. **Implemented on this PR branch:** typed waitable state, retained
   process/thread object lifetime, and process/thread signaled-state queries.
2. **Implemented on this PR branch:** a production single-object EVENT waiter
   queue, typed scheduler wake/retry, and blocked-thread continuation repair.
3. **Implemented on this PR branch:** process/thread signaled publication on
   terminal state, with retained object lifetime across registry reap.
4. **Implemented on this PR branch:** manual-reset and auto-reset event state,
   wake-one/wake-all, cancellation handoff, enqueue retry, and revocation
   detach.
5. **Remaining:** wait-any and wait-all with an atomic wait-set coordinator.
6. **Remaining:** one shared completion state machine, timeout/deferred timer
   integration, cancellation/revocation arbitration, and deterministic
   Win32 error mapping.
7. **Remaining:** syscall/usercopy integration and a CPL3 guest fixture.
8. **Verification:** exact-head ISO QEMU and Security Architecture checks
   passed on the recorded candidate. Native BIOS QEMU was skipped by the
   changed-path policy; SMP and physical hardware validation remain separate
   gates.

This document is not evidence that any of these runtime steps have shipped.


## 9. Typed scheduler wait-owner hardening (2026-12-06)

The first scheduler hardening slice is now present on the PR branch:

- `struct pros_thread` carries an explicit `wait_kind`, opaque owner
  context, and a typed wait-operations table. The current values distinguish
  NONE, IPC, and the reserved EVENT backend.
- The existing `thread_block()` path installs the IPC operations table for
  validate/retry/cancel, preserving the current IPC caller contract.
- Scheduler early-wake retry now validates the complete typed wait-operations
  contract and dispatches through its callbacks without interpreting the
  opaque owner pointer. Invalid-frame cleanup invokes the registered
  cancellation callback. The only production backend remains IPC.
- Process termination preflight now validates the complete typed wait
  registration through its registered owner operations table. It no longer
  hardcodes the IPC operations-table identity.
- Termination delegates waiter detachment to the registered cancellation
  callback and clears the tag/pointer/ops tuple only after successful detach.
  The IPC backend remains unchanged; the EVENT self-test owner proves generic
  validation and teardown preflight without interpreting its opaque pointer
  as an IPC channel.
- Invalid-frame cleanup and scheduler early-wake retry use the same typed
  callback contract.

This remains scheduler groundwork only: no production EVENT registration,
waiter queue, exactly-once completion state machine, wait syscall,
wait-any/wait-all, or timeout handling exists. Retained process/thread objects
and nonblocking signal queries are separate runtime slices documented below.

## 10. Exact-source integration audit (2026-12-06)

The following scheduler and lifetime constraints were confirmed in the current
runtime source. They are implementation blockers, not merely future SMP
optimizations.

- `thread_schedule_interrupt()` validates the complete registered wait
  operations contract and dispatches retry only after the fresh USER frame is
  published. The IPC backend is the only production registration today; an
  EVENT-kind self-test exercises generic callback dispatch and wake cleanup,
  but there is no production EVENT operations table or waiter queue yet.
- `thread_process_termination_preflight()` now validates the complete
  typed wait-kind/pointer/ops tuple by calling the registered owner validator.
  `thread_terminate_process()` delegates detachment to that same owner's
  cancellation callback after preflight. The IPC implementation continues to
  validate exact channel waiter membership; future EVENT operations must
  provide equivalent queue-membership and lifetime guarantees.
- `thread_wake()` validates a typed owner registration through its operations
  table and performs saved USER frame repair before run-queue publication.
  Its failure leaves the thread BLOCKED. A signaler must retain the
  registration on this failure and the post-frame-publication retry must retry
  the same wait completion, not consume an auto-reset event twice.
- `struct pros_process` embeds a refcounted `pros_object`. The owned
  process pool now installs a one-shot object finalizer before publication.
  `process_unregister()` drops the registry/owner reference even when an
  external HANDLE still retains the object; the fixed pool slot is recycled
  only after the final HANDLE reference closes. The owned-spawn lifecycle
  regression retains a Windows process HANDLE across `process_wait()`, checks
  that the descriptor remains valid and the slot remains occupied after
  registry unlink, then closes the handle and verifies finalization returns the
  slot to baseline. Non-pool/stack process records still require sole-owner
  refcount at unregister and cannot use deferred storage reclamation.
  The kernel also exposes `process_object_is_signaled()`, a nonblocking
  query that reports signaled only for committed ZOMBIE/DEAD states and remains
  usable after registry unlink while the caller holds a retained object
  reference. The owned-spawn regression verifies active-unsignaled,
  post-exit-signaled, and still-signaled-after-reap behavior. This is a
  state-query primitive only: it does not register or block waiters, wake
  scheduler threads, or provide a guest syscall.
- `struct pros_thread` now embeds a refcounted THREAD object at the end
  of the structure, preserving the assembly-sensitive context offsets.
  Process-owned thread initialization retains its parent process object,
  increments an explicit per-process anchor count, and installs a one-shot
  thread-object finalizer that decrements the count and releases that anchor.
  During process reap, scheduler ownership of each thread object is dropped
  only after the complete reap preflight. A retained thread HANDLE therefore
  keeps the thread descriptor alive, and its parent-object anchor keeps the
  owned process slot alive even after both scheduler and process registries
  unlink. Non-pool process records and kernel-owned threads fail closed if
  external thread-object refs would outlive their caller-owned storage.
  The lifecycle regression installs both objects into the parent's
  actual Windows HANDLE namespace, acquires them with type/access validation,
  verifies active-unsignaled and exit-signaled transitions, closes the process
  HANDLE first, and proves the thread HANDLE alone still pins the slot until
  its final close. Kernel-owned threads are required to have no external refs at kernel
  reap. This establishes retained storage for process-owned thread descriptors;
  generic wait registration and guest syscall exposure are still absent.
- The current syscall ABI has no wait syscall number and no Win32 wait-result /
  LastError contract. Guest `SYNCHRONIZE` and `EVENT_MODIFY_STATE` access bits
  now exist with type restrictions and minimum native READ/WRITE mappings,
  but they are not consumed by a wait syscall. Add the syscall and bounded
  usercopy validation together, not as a kernel-only wait shortcut.
- The scheduler and process/thread registries are currently UP-oriented.
  Local IRQ exclusion is not inter-CPU mutual exclusion. The first milestone
  may be explicitly UP-only, but no SMP-safety claim is permitted.

### Required implementation order after this audit

1. Extend the typed wait-owner operations contract with a real EVENT backend,
   registration ownership, and retained references to the waiting thread and
   all wait objects.
2. Add EVENT waiter registration, lost-wakeup-safe set/reset coordination,
   and scheduler retry/wakeup only after a fresh USER frame is published.
3. Implement one exactly-once completion state machine for signal, timeout,
   cancellation, process/thread termination, and revocation; detach waiters
   before releasing object/thread references.
4. Add atomic wait-any/wait-all coordination and auto-reset consumption rules.
5. Add the wait syscall, bounded usercopy, Win32 wait-result/LastError mapping,
   and CPL3 end-to-end fixtures. SYNCHRONIZE and EVENT_MODIFY_STATE rights are
   already defined and type-checked, but are not yet consumed by a wait syscall.
6. Add repeated signal/wait/close stress, then cross-check and harden the full
   lifecycle.
7. Only after implementation and hardening are complete, launch the full CI
   matrix together.

Until these steps land, PR #767 remains a contract plus nonblocking event
state primitive, not a Windows HANDLE waitability implementation.


## 11. Production EVENT waiter backend and exact-head verification (2026-12-06)

This section supersedes the earlier Section 9/10 statements that the EVENT
backend was only a test fixture or that no production EVENT waiter queue existed.

- `object_event_wait_block()` now performs the event signaled check, retains
the event object, installs the typed EVENT wait registration, and publishes
the waiter while holding the object lock. This prevents a set/register lost
wake window.
- The production EVENT queue supports manual-reset wake-all and auto-reset
wake-one semantics. Its `wake_pending` state preserves a committed wake when
run-queue enqueue fails; retry does not consume a second auto-reset signal.
- Event cancellation, termination, and revocation detach the waiter and
release the registration-held event reference. Auto-reset cancellation hands
a pending signal to the next eligible waiter.
- The exact-head CI exposed an IPC cancellation regression in the boot-time
scheduler fixture: direct channel cancellation detached the queue entry, but
the fixture did not clear the scheduler-owned typed wait metadata before
calling generic `thread_wake()`. The production teardown paths already clear
the typed tuple after successful detach. The fixture now models that contract
explicitly; no validation was weakened.
- Fix commit: `ecbaf8c9a9ea33b1877f33c234099d90ecdf456d`.
- Build/boot-test run [47649024773](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/47649024773): SUCCESS. ISO QEMU serial output confirms both
`IPC waiter cancellation and wake recovery regression passed` and
`TSS RSP0 follows interrupt-frame scheduler switches passed`, plus the EVENT,
process/thread HANDLE lifecycle and filesystem regression markers.
- Security architecture run [47649024754](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/47649024754): SUCCESS.
- Native BIOS QEMU was SKIPPED by this workflow's changed-path policy; this
run is not evidence of native BIOS boot validation. Physical hardware and SMP
stress are also not validated.

Still not implemented: one shared exactly-once completion coordinator for
signal/timeout/cancellation/termination/revocation, timeout queue integration,
wait-any/wait-all, guest wait syscall and bounded usercopy, Win32 result and
LastError mapping, and CPL3 end-to-end wait tests. The current scheduler and
process/thread registry integration remains UP-only.

## 12. Win32 timeout conversion boundary and latest exact-head CI (2026-12-06)

- `timer_win32_timeout_deadline()` now provides the narrow ABI-boundary
  conversion for a Win32 DWORD timeout:
  - `UINT32_MAX` (`INFINITE`) returns the sentinel result 1 and leaves the
    deadline output untouched;
  - finite values, including zero, return 0 with a checked absolute PIT-tick
    deadline;
  - null output pointers and unrepresentable finite deadlines return -1.
- The timer self-test checks sentinel preservation, invalid pointers, zero
  timeout, and one-millisecond conversion. Its deadline assertions bracket
  the conversion with monotonic tick samples so a PIT IRQ between sampling and
  assertion does not create a false failure.
- This is conversion only. It does not register a waiter, enqueue a deadline,
  arbitrate timeout against signal/cancellation, or wake a blocked thread.
  `INFINITE` must be represented by no deadline-queue membership when the
  shared registration coordinator is implemented.
- Exact-head commit:
  `f22872b69208b56ed67c8af76c040f0afaff2e0c`.
- Security architecture checks run
  [47675734439](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/47675734439):
  SUCCESS.
- Build and boot-test run
  [47675734451](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/47675734451):
  SUCCESS, including warnings-as-errors kernel build, ISO QEMU boot, and
  native BIOS QEMU boot.
- These CI results do not establish physical-hardware validation or SMP
  correctness.

The next implementation gate remains the shared wait-registration lifetime
model. Current EVENT and IPC owner queues retain raw thread pointers; a
registration-owned thread pin and common detach/reclaim protocol must be
implemented and tested before timeout queue integration or multi-object wait
sets. See the design audit's lifetime gate.


## 18. Retired coordinated-wait teardown validation (2026-12-11)

The latest ISO QEMU failure exposed a lifecycle gap after a coordinated wait
had already completed successfully. The completion worker detached every
owner link and retired the registration, but the thread retained the immutable
coordinator/completion result for syscall return and diagnostics. Generic
process teardown validation previously accepted only active registrations and
CANCELLED terminal outcomes, so it rejected a fully detached SIGNALED wait.

The validator now distinguishes:

- **Active registration:** every generation-bound owner link is validated
  under its own lock; process termination may cancel only a still-pending
  registration or one whose CANCELLED result already won.
- **Retired registration:** the owner-link count and references are zero, the
  registration is idle/RETIRED, the coordinator is RETIRED, the thread and
  completion generations match, and the immutable completion outcome/winner
  exactly matches the coordinator. Any valid terminal result is then safe for
  later teardown because no owner queue or deferred link remains attached.

The in-kernel ARMING/recheck regression now asserts that a synchronously
completed SIGNALED registration passes both generic validation and process
termination completion preflight. This is a teardown-lifecycle correction; it
does not implement multi-object WaitAny/WaitAll, deadlines, or guest wait
syscalls.

Implementation commit: `88555c81d76a82860cffdaf66659d2e4b64090e4`.
The fix has not yet been built or boot-tested. Exact-head validation remains
pending after the remaining waitability implementation/hardening batch.


### READY-thread teardown follow-up

The retired-registration validator also accepts a READY thread, but only when
that thread is present on the run queue. This covers process teardown racing
with the deferred worker after owner-link retirement and READY publication but
before the resumed syscall executes. The in-kernel regression exercises this
state. Code commit: `8406e705e0e044815ace8a08f36c5738ebd71ec9`.
This follow-up has not yet been built or boot-tested.


### Duplicate HANDLE array validation (2026-12-12)

- `WaitForMultipleObjects` now rejects repeated identical guest HANDLE values immediately after the bounded usercopy and before acquiring object references or publishing wait registrations.
- This enforces the Win32 distinct-HANDLE-array contract and guarantees the invalid-input path cannot consume an auto-reset event.
- The coordinator lifecycle script now guards the production syscall check. This source guard is not a substitute for CPL3 execution; the real guest fixture and LastError wrapper remain outstanding.


### CPL3 guest wait syscall regression fixture (2026-12-12)

- The existing Ring-3 `.user_text` boot fixture now invokes syscall 20 (`HANDLE_WAIT`) and syscall 21 (`HANDLE_WAIT_MANY`) using actual guest HANDLE values installed in the init process namespace.
- Coverage includes duplicate HANDLE rejection before event acquisition, auto-reset single-consumption, manual-reset persistence, WaitAny winner-index mapping, WaitAll timeout with an unsignaled member, and preservation of the signaled auto-reset member after the incomplete WaitAll timeout.
- Kernel setup uses three persistent EVENT objects and a bounded user data page containing the guest HANDLE array inputs. The test runs from CPL3 through the real `int 0x80` entry and syscall dispatcher; it is not a host-only source simulation.
- The lifecycle script now checks that the kernel fixtures, user data layout, and actual CPL3 syscall instructions remain connected.
- This fixture currently exercises zero-timeout paths. Blocking finite/infinite waits, resumed continuation from CPL3, LastError translation, and SMP execution remain separate validation gates until they have their own end-to-end tests.

### CPL3 finite-timeout continuation fixture (2026-12-12)

- Extended the existing Ring-3 boot fixture with a finite single-HANDLE wait on
  the persistent unsignaled manual-reset EVENT.
- The guest requests a 100 ms timeout. The expected path is a real blocked
  syscall, deadline-queue expiry serviced by the deferred wait worker, complete
  EVENT/deadline-link drain, scheduler continuation, and return through the
  private wait-completion token as `WAIT_TIMEOUT`.
- This specifically tests the continuation path that zero-timeout probes do
  not exercise. The source fixture and lifecycle-script guard are implemented;
  the result is **not yet tested** until exact-head QEMU runs complete.
- This does not yet cover an infinite wait, a signal winning a blocking race,
  blocking WaitAny/WaitAll, user-mode Win32 wrappers or `GetLastError`.


### CPL3 finite WaitAll continuation fixture — 2026-12-14

- Extended the existing Ring-3 guest fixture so syscall 21 performs a real
  finite 100 ms WaitAll on the already-signaled auto-reset EVENT plus the
  unsignaled manual-reset EVENT. The syscall must block and resume through
  the shared deadline worker with `WAIT_TIMEOUT`.
- The following single-HANDLE probe still requires the auto-reset EVENT to be
  signaled, proving a timed-out partial WaitAll did not consume its member.
- The lifecycle source guard now requires the finite WaitAll timeout argument
  in the actual CPL3 assembly fixture.
- Commits: `decdea31322e7cc94707bef027dbc4683374aa09` (guest fixture) and
  `4401ac50bad5ba34d8bb8892ea17ef6d7eb33391` (source guard).
- Exact-head Build/Boot and Security Architecture validation is pending.


## 19. Generic PROCESS/THREAD/EVENT wait-set integration (2026-12-14)

The guest wait syscall path now consumes the PROCESS and THREAD wait-owner
backends as well as EVENT. This closes the previous mismatch where
SYNCHRONIZE access allowed PROCESS/THREAD handles but the syscall accepted
only EVENT handles.

- Added the implementation of the already-declared
  `object_waitable_wait_many()`. It resolves each object to the matching
  typed owner operations table: EVENT, PROCESS, or THREAD. THREAD owner
  resolution uses `offsetof(struct pros_thread, waitable_object)`; it does
  not assume the embedded object is at offset zero.
- The immediate path samples all members under the UP IRQ exclusion gate.
  WaitAny consumes only the selected auto-reset EVENT. Immediate WaitAll
  consumes auto-reset EVENT members only after every member is ready.
  PROCESS and THREAD readiness is persistent and is never consumed.
- The blocking path publishes one generation-bound owner link per object,
  then an optional deadline link. It acquires and releases each owner lock
  independently; it does not nest EVENT, PROCESS, and THREAD owner locks.
  Existing coordinator rechecks, deadline arbitration, deferred worker
  drain, and EVENT auto-reset reservation rollback remain the completion
  authority.
- Both guest syscall 20 (single HANDLE) and syscall 21 (multiple HANDLEs)
  now acquire any supported waitable object type and delegate to the generic
  path. Unsupported types and invalid/revoked objects fail closed.
- Added CPL3 boot fixtures for the current PROCESS and THREAD handles and
  mixed PROCESS/EVENT and THREAD/EVENT WaitAll timeouts. The mixed cases
  verify that a partially reserved auto-reset EVENT is restored when the
  other object remains unsignaled.
- Added lifecycle source guards for type dispatch, guest HANDLE acquisition,
  and the real CPL3 fixtures.

The kernel syscall returns Win32 wait-result constants. A user-mode
`WaitForSingleObject` / `WaitForMultipleObjects` wrapper and
`GetLastError` translation are not claimed: the repository currently has
no Windows PE user-mode runtime, TEB implementation, or kernel32/ntdll
compatibility modules. Those wrappers belong to the separately gated
Windows compatibility-runtime phase; inventing a kernel-global LastError
would be incorrect because LastError is thread-local. The native wait ABI
must remain explicit until that runtime exists.

**Validation status:** source and CPL3 fixtures are committed; exact-head
warnings-as-errors, Security Architecture, ISO QEMU and Native BIOS QEMU
results must be checked for the final code-and-fixture head before this
integration is called verified. The scheduler/object/process registries
remain UP-only; no SMP or physical-hardware claim is made. PR #767 remains
Draft/Open/Unmerged.

### Blocking mixed-owner WaitAny continuation fixture (2026-12-14)

- Added a CPL3 syscall-ABI case with the current unsignaled PROCESS object and
  an unsignaled EVENT, using WaitAny and a finite timeout.
- The guest must block with both owner links published, let the shared deadline
  worker win, drain both links, and resume with WAIT_TIMEOUT.
- This complements the existing PROCESS/EVENT and THREAD/EVENT WaitAll timeout
  cases: it specifically exercises multi-owner WaitAny timeout rather than
  only the immediate or WaitAll path.
- The lifecycle script guards the exact user-mode fixture and HANDLE-array
  layout. Exact-head CI/QEMU results are required before claiming runtime pass.
