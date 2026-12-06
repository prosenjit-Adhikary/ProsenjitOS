# Windows HANDLE Timeout — Exact-Head Audit

Date: 2026-12-06  
Repository: ProsenjitOS  
PR: #767  
Audited branch head: `f6b8d2601c1d76e5ed3448b0d34b2d611351ea40`

## Scope

Audit the current timeout integration boundary before changing scheduler, EVENT queue, or timer IRQ behavior. This document records source facts and implementation blockers; it does not claim timeout support is implemented.

## Exact-source findings

### Timer

- `kernel/timer.c` exposes `timer_ticks()`, `timer_frequency_hz()`, and `timer_uptime_ms()`.
- `timer_dispatch()` only increments `ticks` and `irq_count`; it does not inspect deadlines, expire waiters, or schedule deferred timeout work.
- `timer_uptime_ms()` computes `ticks * 1000 / timer_hz`. Multiplication can overflow at extreme uptime; timeout arithmetic should use a monotonic unit with checked/saturating conversion and subtraction-based expiry comparisons.
- PIT tick granularity is not a high-resolution clock. Finite timeout semantics must document rounding and avoid claiming sub-tick precision.

### Interrupt and scheduler path

- `kernel/idt.asm:isr32` calls `timer_dispatch()`, then `timer_should_preempt()`, acknowledges the PIC, and may call `thread_schedule_interrupt()`.
- Timer preemption currently occurs only on selected ticks and explicitly skips CPL3-origin timer frames.
- Therefore a timeout implementation cannot assume that expiring a waiter in timer IRQ context immediately schedules a woken CPL3 thread.
- IRQ0 enters with interrupts disabled. Any expiry path must be bounded, allocation-free, and must not run finalizers, usercopy, or blocking operations in interrupt context.

### Waiter and EVENT ownership

- `struct pros_thread` currently has `wait_kind`, `wait_channel`, `wait_ops`, and `blocked_syscall`, but no timeout deadline, completion outcome, or timeout-queue membership fields.
- The production EVENT backend in `kernel/object.c` uses the global `object_handle_lock` (with local IRQ exclusion) to serialize event state, waiter membership, object references, wake-pending state, and detach.
- EVENT registration retains the event object before publishing the blocked thread and queue entry.
- EVENT cancellation detaches the waiter and releases the registration-held event reference. Auto-reset pending-signal handoff is handled in the same critical section.
- EVENT wake completion uses `thread_wake_from_wait_owner()`; a failed enqueue leaves the waiter linked for retry.
- There is no shared completion record that lets signal, timeout, cancellation, and revocation arbitrate one terminal result. The current EVENT queue is a single-object wake mechanism, not yet a multi-object wait coordinator.

## Blocking issues before timeout code can be safely merged

1. **Single completion authority:** define a wait registration/completion object with a terminal state and one commit operation. Signal, timeout, cancellation, termination, and revocation must all compete through this same authority.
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

- Source inspection only at this audit head.
- No timeout implementation is claimed.
- No CI was run, in accordance with the requested single final exact-head CI plan.
- Native BIOS and physical hardware validation remain separate pending gates.
