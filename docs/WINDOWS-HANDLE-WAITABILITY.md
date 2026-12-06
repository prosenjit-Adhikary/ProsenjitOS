# Windows HANDLE waitability contract

Status: architecture contract plus nonblocking event state, retained process/thread object lifetimes, and process/thread signal-state queries. The kernel now has typed EVENT objects with manual-reset/auto-reset state, set/reset/query, and nonblocking try-acquire semantics. Owned process/thread descriptors survive registry reap while HANDLE references remain. Blocking waits, scheduler waiter registration/wakeup, wait-any/wait-all, timeouts, and guest syscalls are not implemented.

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

1. Add typed waitable state and object lifetime ownership; self-test state
   transitions without blocking.
2. Add a single-object wait queue and blocked-syscall completion path.
3. Add process/thread signaled publication on exit, with retained object
   lifetime across registry reap.
4. Add manual-reset and auto-reset events.
5. Add wait-any and then wait-all with an atomic wait-set coordinator.
6. Add timeout, cancellation, revocation, and deterministic Win32 error
   mapping.
7. Add syscall/usercopy integration and a CPL3 guest fixture.
8. Run warnings-as-errors, architecture/security checks, ISO QEMU and native
   BIOS QEMU. Keep SMP and physical hardware validation as separate gates.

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
