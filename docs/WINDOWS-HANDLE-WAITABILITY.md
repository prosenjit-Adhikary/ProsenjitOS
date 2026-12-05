# Windows HANDLE waitability contract

Status: architecture contract plus an initial event-state primitive. The kernel now has typed EVENT objects with manual-reset/auto-reset state, set/reset/query, and nonblocking try-acquire semantics. Blocking waits, scheduler waiter registration, process/thread signaling, wait-any/wait-all, timeouts, and guest syscalls are not implemented by that primitive.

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

- Add a guest `SYNCHRONIZE` access right for process, thread, and event
  HANDLEs. It is a guest access bit, not a native pointer or native capability.
- `DuplicateHandle` may only preserve or reduce granted access; it must not
  amplify SYNCHRONIZE or event mutation rights.
- Event mutation rights (set/reset) are distinct from SYNCHRONIZE.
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
