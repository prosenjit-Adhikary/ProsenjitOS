# Kernel Synchronization Contracts

**Status:** foundational short-critical-section primitive only. This document does not claim that the kernel scheduler, process/thread registries, IPC wait queues, allocator, address spaces, or device lifecycle are SMP-safe.

## Local interrupt state

`pros_irq_save_disable()` saves the incoming RFLAGS value and disables maskable interrupts on the current CPU. `pros_irq_restore(flags)` restores the caller's incoming IF state: it enables interrupts only when IF was set on entry and otherwise leaves them disabled.

This is strictly per-CPU interrupt-state management. It prevents a maskable interrupt on the same CPU from re-entering a critical section and deadlocking on a lock held by the interrupted context. It does not stop another CPU, does not serialize shared memory by itself, and does not block NMI delivery.

## Ticket lock

`pros_ticket_lock_acquire()` obtains a FIFO ticket using an atomic relaxed increment and waits for the owner counter with acquire ordering. `pros_ticket_lock_release()` advances the owner counter with release ordering, then restores the incoming IF state. Unsigned 32-bit ticket wrap is supported provided fewer than 2^31 tickets can be outstanding at once; callers must not permit unbounded waiter accumulation.

The local IF mask and the atomic ticket counters serve different purposes:
- local IF masking prevents same-CPU maskable-interrupt re-entry;
- atomic ticket ownership serializes participating CPUs;
- acquire/release ordering publishes protected data between CPUs.

Every access to a protected object must follow the same lock protocol. Local IRQ masking alone is never an SMP lock.

## Critical-section restrictions

This is a short, non-sleeping spin lock, not a mutex. While holding it, code must not:
- recurse into the same lock or acquire locks in an undocumented order;
- sleep, block, yield, schedule, or perform a context switch;
- perform blocking I/O, wait for hardware completion, or invoke callbacks with unknown lock behavior;
- acquire it from NMI context.

The lock does not provide NMI reentrancy, priority inheritance, owner-death recovery, or a sleeping wait queue. Keep the critical section bounded and limited to operations whose worst-case execution time is understood.

## PCI configuration consumer

PCI Configuration Mechanism #1 uses the shared ticket lock to keep each public 32-bit address-port write and corresponding data-port access serialized as one transaction. Separate public calls are not atomic as a multi-register group; any future compound operation must hold the lock across all raw accesses. This protects cooperating PCI configuration callers; it is not a general device lifecycle lock and does not establish DMA, interrupt routing, BAR lifetime, or driver teardown safety.

## Explicit non-claims and next gates

The primitive's host tests cover incoming IF-state restoration, deterministic FIFO ticket order, 32-bit wraparound, and contended mutual exclusion. Kernel build and ISO/Native BIOS QEMU boot tests exercise integration.

These tests do not establish:
- AP startup or AP scheduler participation;
- SMP-safe scheduler run queues or thread/process registries;
- atomic IPC wake/block transitions across CPUs;
- address-space residency tracking or remote TLB shootdown acknowledgement;
- safe cross-CPU object/process/thread reclamation;
- NMI-safe locking.

Those remain separate dependency gates. Do not enable production AP scheduling or claim general SMP readiness merely because this lock primitive passes.

## Review rule

Any new shared kernel structure must name its protecting lock, lock ordering, interrupt/NMI context constraints, lifetime protocol, and teardown behavior. A local interrupt mask is not an acceptable substitute for cross-CPU ownership. Tests must exercise the production primitive or production call path; source-pattern tests alone are not runtime proof.


## IPC channel and scheduler lock order

IPC channel operations may acquire the channel spin lock and then enter the
scheduler's run-queue critical section through `thread_block()` or
`thread_wake()`. The permitted order is therefore:

`IPC channel lock -> scheduler run-queue lock`.

The reverse order is forbidden. In particular, the interrupt scheduler must
publish the saved interrupt-frame pointer and its USER-frame kind before it
calls `ipc_channel_wake_one()`; it must not hold the run-queue lock while that
call acquires the channel lock. Teardown cancellation enters the channel lock
without retaining the run-queue lock.

A deferred wake (`thread_wake() == 1`) keeps the FIFO head registered until
the CPL3 frame is published. A rejected/stale waiter (`< 0`) is skipped when
selecting a wake target so it cannot indefinitely block a later live receiver.
Only a successful enqueue (`== 0`) removes the waiter from the channel queue;
the receiver's object pin remains until receive retry or teardown cancellation.
The SMP scheduler contract script checks these ordering and ownership rules.
