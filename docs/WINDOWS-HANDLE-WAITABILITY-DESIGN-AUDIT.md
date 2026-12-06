# Windows HANDLE Waitability — Scheduler/Locking Design Audit

Date: 2026-12-06  
Scope: PR #767, branch `phase2/windows-waitability-contract-20261205`

## Audit result

The current event object is a nonblocking signal-state primitive. It is **not** a scheduler waitable object yet. Do not expose blocking Win32 wait calls until the scheduler registration, signal, cancellation, and lifetime contracts below are implemented and tested.

## Source facts verified on the PR branch

- `kernel/include/object.h` defines `struct pros_event_object` with manual-reset and Boolean signaled state.
- `kernel/object.c` protects object references, revocation, and event state with the private global `object_irq_save()` / `object_irq_restore()` lock.
- `object_event_set()` currently changes only the Boolean signal state; it does not notify or wake threads.
- `kernel/include/thread.h` reserves `PROS_THREAD_WAIT_EVENT`, but the public blocking API remains `thread_block(void *wait_channel)`.
- `kernel/thread.c:thread_block()` currently installs the IPC wait kind and IPC wait operations unconditionally. It cannot safely be reused as an EVENT registration API.
- `thread_wake_from_wait_owner()` is a trusted owner-locked wake primitive. Its caller must already hold the relevant owner queue lock and must have proved exact waiter membership. Ordinary `thread_wake()` still performs the registered validation callback.
- The scheduler and several registries are explicitly single-CPU foundations; local IRQ exclusion is not an SMP mutual-exclusion design.

## Required scheduler contract before EVENT queue implementation

1. Add a generic, typed wait-registration entry point that accepts only trusted kernel-provided operations (`validate`, `retry`, and `cancel`). Keep the existing IPC API as a compatibility wrapper, and reject unknown wait kinds or incomplete operation tables.
2. Make the condition-check, waiter publication, and transition to BLOCKED one atomic owner operation. A caller must not publish a waiter after releasing the lock that protects the condition.
3. Define a single lock order for event state, object revocation/reference state, and waiter queue state. The current event signal state is guarded by the global object lock; adding an independent event lock without a proven ordering is prohibited.
4. A waiter registration must hold a strong event-object reference before it becomes visible. Every completion path must detach the registration exactly once before releasing that reference.
5. Signal, timeout, explicit cancellation, thread termination, and object revocation must converge on one exactly-once completion transition. Failed run-queue enqueue must leave the registration and event state recoverable.
6. Do not invoke usercopy, object finalizers, storage reclamation, or arbitrary callbacks while holding the event/owner lock.
7. Keep the implementation explicitly UP-only until scheduler/run-queue, object, and process/thread registry synchronization is redesigned for SMP.

## Event semantics that tests must enforce

- Manual-reset: one successful set releases all currently registered waiters and remains signaled until reset.
- Auto-reset: a set releases at most one eligible waiter; otherwise the Boolean signaled state remains pending for one future successful wait. Repeated sets do not accumulate permits.
- Wait-any: select and consume exactly one eligible auto-reset event only when the wait operation commits successfully.
- Wait-all: verify every object first, then consume auto-reset states as one atomic commit; a failed attempt consumes none.
- Revocation and handle closure must not free an event while a waiter registration retains it.
- A wake enqueue failure must not lose a waiter, consume an auto-reset signal twice, or leave a dangling wait-owner pointer.

## Implementation gate

Do not add production EVENT waiter queues, timeout handling, Win32 wait syscalls, or claim HANDLE waitability complete until the scheduler registration contract and lock ordering are implemented, cross-checked, and covered by deterministic regression tests. Then add timeout/cancellation/revocation race tests, CPL3 ABI tests, and stress coverage before the single final CI pass requested for PR #767.

Physical hardware validation remains a separate gate after CI; it cannot be inferred from QEMU results.
