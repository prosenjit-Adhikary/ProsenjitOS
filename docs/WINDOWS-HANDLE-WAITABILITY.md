# Windows HANDLE waitability contract

## Current source checkpoint — 2026-12-11

The kernel syscall path currently accepts EVENT, PROCESS, and THREAD HANDLEs,
validates SYNCHRONIZE rights, and routes blocking waits through the shared
coordinator. WaitAny/WaitAll, finite/INFINITE timeout handling, and typed
terminal-state owner adapters are present in source. This is source status,
not a runtime PASS.

The shared ABI now defines the Win32 error values and
`pros_win32_error_from_syscall()` mapping for syscall failures. The kernel
returns syscall status codes; a future Win32 userspace wrapper must translate
those codes, return `WAIT_FAILED`, and store the mapped value in the calling
thread's TEB `LastErrorValue`. The syscall cleanup path preserves an already
committed wait result and the internal block handoff if releasing a temporary
HANDLE reference reports an invariant failure. The repository currently has no Win32 API
wrapper, TEB implementation, `GetLastError`, or `SetLastError`; this gate
remains open. The kernel thread structure also has no Win32 LastError field,
and the kernel must not substitute a kernel-global or process-global value.

The host ABI mapping test is added as `make win32-wait-abi-test`, and
`make cpl3-handle-wait-fixture-test` guards a real CPL3 assembly fixture for
initially-signaled WaitAny/WaitAll, zero-timeout, EVENT reset/set, invalid
user-array pointer, and HANDLE close. Neither target has been run. The CPL3
fixture covers only immediate/nonblocking outcomes; a genuine blocked CPL3
waiter resumed by a separate signaler, whole-kernel SMP conversion, and final
exact-head CI/QEMU remain open.

Historical design and implementation snapshots follow. They must not override
this current checkpoint.

Status: production coordinated EVENT WaitAny/WaitAll registration and atomic auto-reset consumption are now present, with timeout/deadline links and regression coverage. Guest EVENT HANDLE create/set/reset/close and a bounded wait syscall are also present; terminal PROCESS/THREAD handles can satisfy already-ready waits, but their blocking queues remain unintegrated. The wait syscall validates and copies up to 64 guest HANDLEs, checks SYNCHRONIZE access and generations, and supports finite/INFINITE timeouts. Blocking waits on PROCESS/THREAD HANDLEs, complete Win32 LastError translation, a real-IRET CPL3 guest wait fixture, SMP scheduler/object lifetime conversion, and exact-head CI remain incomplete.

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


## 11. Production EVENT wait-set and guest syscall update (2026-12-11)

The working branch `phase2/waitability-finalization-20261211` now contains the
following source changes:

- Coordinated registrations carry an explicit WaitAny/WaitAll mode and bounded
  object count. WaitAll scans all published EVENT links under the shared
  object/EVENT lock, claims the single coordinator result, and only then
  consumes auto-reset signal reservations. Manual-reset state remains set.
- Added `object_event_wait_all_block()` and its absolute-deadline variant.
  The EVENT regression covers partial auto-reset readiness, atomic success,
  manual-reset persistence, and returning a partially reserved auto-reset
  signal when timeout wins.
- Added guest ABI calls for EVENT create, set, reset, close, and HANDLE wait.
  EVENT creation installs a finalizer-backed object in the process Windows
  HANDLE table; wait copies a bounded HANDLE array into kernel storage and
  retains every validated EVENT while it publishes the wait registration.
- Wait syscall arguments are: `rdi` = user pointer to a 64-bit HANDLE array,
  `rsi` = count (1–64), `rdx` = wait-all flag (0/1), `rcx` = timeout in
  milliseconds (`UINT32_MAX` means INFINITE), and `rbx` = reserved zero.
  WaitAny returns the original zero-based index; WaitAll returns
  `WAIT_OBJECT_0`; finite expiry returns `WAIT_TIMEOUT` (258). Invalid
  operations return the kernel's errno-style failure values for the Win32
  compatibility layer to map.
- EVENT create arguments are `rdi` = manual-reset flag, `rsi` = initial
  state, `rdx` = access mask (SYNCHRONIZE and/or EVENT_MODIFY_STATE),
  `rcx` = inheritable flag, and `rbx` = reserved zero. Set/reset/close take
  the HANDLE in `rdi`; remaining argument registers must be zero.
- A syscall-dispatch regression exercises bounded usercopy, WaitAny index
  selection, WaitAll auto-reset consumption, event set/reset, and zero-timeout
  behavior using a CPL3-shaped frame on the owned kernel stack. It is not yet
  a real IRET-to-CPL3 guest integration test.

**Explicit limitations:** the wait syscall currently accepts EVENT HANDLEs
only. PROCESS and THREAD objects have retained HANDLE lifetimes and
nonblocking signaled-state queries, but their blocking wait-owner queues are
not wired into this wait set; they are rejected rather than approximated as
EVENTs. The kernel-side timeout worker exists, but the complete Win32
LastError/WAIT_FAILED mapping and true CPL3 blocking/resume fixture remain
open. The scheduler and process/thread registries are still UP-oriented;
the shared EVENT lock alone does not establish whole-kernel SMP safety.

No CI was run for these changes. Per the implementation gate, exact-head
Build/Boot and Security Architecture CI must run only after the remaining
implementation and hardening work is complete.

## 12. EVENT WaitAll implementation and regression hardening (2026-12-11)

The working branch now includes production WaitAll mode in the shared coordinated
registration, rather than relying on the standalone pros_wait_set bitmap helper.

- pros_wait_registration records wait_mode and the expected event-object
  count. The mode is selected only after the coordinator is bound and before
  the first owner link is published; consistency checks validate the metadata.
- object_event_wait_all_block() and
  object_event_wait_all_block_until() share the existing coordinated EVENT
  owner queue and timeout link. The all-ready check is performed under the
  shared object/EVENT lock. Auto-reset reservations are consumed only after
  the coordinator commits SIGNALED; partial readiness remains reserved and is
  returned on timeout/revocation/cancellation detach. Manual-reset events
  remain signaled.
- Boot regressions now cover two-auto-reset partial readiness and atomic
  completion, initially signaled auto-reset consumption, manual-reset
  persistence, duplicate-handle rejection without state changes, timeout
  rollback of a partial auto-reset reservation, and revocation rollback.
- Existing guest syscall ABI supports bounded EVENT HANDLE WaitAny/WaitAll,
  usercopy, synchronize-right validation, finite/infinite timeout conversion,
  and Win32 WAIT_OBJECT_0 / WAIT_TIMEOUT values. This syscall still accepts
  EVENT HANDLEs only; PROCESS and THREAD HANDLE blocking wait queues are not
  implemented. Full Win32 WAIT_FAILED/LastError translation and a true
  CPL3 blocking/resume fixture remain open.
- The scheduler, process registry and thread registry remain UP-oriented.
  The global EVENT/object spinlock serializes EVENT state across CPUs, but it
  does not prove whole-kernel SMP safety. No SMP stress or hardware validation
  is claimed.

Implementation commits on phase2/waitability-finalization-20261211:
a8a0eeb2be150b36c366914e7227ce0ff8bd4418,
14a832cee87ddfb1c28ad50fa76365f33fce9278,
60555f742d5760e294a79dcecc25030c663c9847,
c5808242de02e3fbd1c71c6978262a4becd57fbe,
91b81ca7c4a5dd36c2739268b95b16a1837a9673,
877ff8392829d903999f21c61ab8278706299dd1.

No CI was run. The final exact-head Build/Boot and Security Architecture
workflows remain deferred until the remaining implementation and hardening
gates are closed.

## 13. Wait-set registration validation hardening (2026-12-11)

The registration mode setter now checks the coordinator's expected link count:
it must match the object count, or object count plus one optional deadline
link. The mode cannot be changed after the first owner link is attached.

The host lifecycle suite now contains focused cases for timed/untimed WaitAll,
multi-object WaitAny, mismatched expected-link counts, and post-attachment
mode mutation. The source guard requires these cases and the production
WaitAll APIs/regression markers.

This is not a test result: the host suite and final CI have not been run.


## 14. Auto-reset reservation race hardening (2026-12-11)

A second source audit found two signal-ownership races around coordinated wait sets:

- If an auto-reset EVENT was already signaled before the first waiter was
  published, leaving `signaled` set allowed a later immediate acquire to steal
  a signal that the queued WaitAll had already observed. Publication now
  assigns that signal to the oldest waiter (`wake_pending`) under the shared
  object lock and commits any deferred wake only after releasing the lock.
- If another wait source had already won the coordinator, a losing EVENT link
  must keep its assigned auto-reset signal attached to that link until detach.
  It must not publish the signal back to `event->signaled` during the
  completion-to-drain window, where a new immediate waiter could steal it.
  The post-detach handoff now decides whether the signal is consumed by the
  winning link or returned to the next waiter.
- WaitAll cancellation preflight now accepts partial auto-reset reservations:
  the coordinated detach/post-detach path records and returns those signals,
  so process/thread teardown is not blocked indefinitely by an incomplete
  WaitAll set.

A boot regression now covers an initially-signaled auto-reset member in a
partially-ready WaitAll and verifies that a non-waiting acquire cannot steal
the reserved signal. Existing timeout and revocation rollback regressions
continue to cover returning partial reservations.

These are source changes only. No host tests, Build/Boot CI, Security
Architecture CI, QEMU run, SMP stress, or physical-hardware validation has
been performed for this updated head. The exact-head validation gate remains
open.


## 15. Manual-reset WaitAll readiness correction (2026-12-11)

The WaitAll readiness scan now treats manual-reset and auto-reset events
separately. A manual-reset event contributes readiness only while its current
`signaled` state is set; a stale `wake_pending` notification left by an earlier
SET cannot satisfy WaitAll after RESET. Auto-reset events continue to use the
per-waiter reservation bit so a signal assigned to this registration is not
lost before the whole set becomes ready.

A boot regression now performs SET(first), RESET(first), SET(second), verifies
that WaitAll remains pending, then SET(first) again and verifies successful
completion with both manual-reset events remaining signaled.

This change has not been built or executed. The final Build/Boot and Security
Architecture workflows remain deferred until implementation and hardening are
complete; SMP and hardware validation remain open.


## 16. PROCESS/THREAD HANDLE immediate wait semantics (2026-12-11)

The guest HANDLE wait syscall now accepts EVENT, PROCESS, and THREAD objects
with SYNCHRONIZE access. PROCESS and THREAD terminal states are observed via
their existing retained-object state queries. Already-satisfied mixed WaitAny
and WaitAll sets can complete immediately; a mixed WaitAll consumes its EVENT
subset through the existing atomic EVENT WaitAll backend, honoring the
original timeout deadline during recheck. A WaitAny that selects an auto-reset
EVENT consumes that EVENT exactly once.

Blocking waits that include an unsignaled PROCESS or THREAD remain unsupported:
zero timeout returns WAIT_TIMEOUT, while nonzero or INFINITE timeout returns
ENOSYS rather than registering an EVENT-only wait that could miss process or
thread termination. EVENT-only blocking waits continue through the coordinated
EVENT backend. This is a deliberate fail-closed intermediate step, not full
PROCESS/THREAD blocking wait integration.

The syscall self-test now exercises the shared object-type dispatch for
active and terminal PROCESS/THREAD objects and releases its probe references.
This is test code only; it has not been executed on this branch yet.

Source changes only; no build, boot, QEMU, or CI validation has been run.


The 2026-12-11 immediate PROCESS/THREAD HANDLE support does not change the
UP-only scheduler or claim blocking PROCESS/THREAD wakeup support. Mixed WaitAll
reuses the EVENT coordinator for its EVENT subset only after all PROCESS/THREAD
members are already terminal; an unsignaled PROCESS/THREAD member fails closed
rather than creating a wait that could miss its terminal transition.
