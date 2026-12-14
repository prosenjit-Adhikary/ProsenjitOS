# SMP Ticket-Lock Foundation

**Status:** Primitive and host stress test only. No scheduler, PMM, heap, paging,
IPC, or driver lock migration is claimed. AP startup remains disabled.

## Contract

- `pros_ticket_lock` is a FIFO ticket lock. Reservation uses an atomic
  fetch-add; ownership is granted only when `now_serving` equals the reserved
  ticket; release advances the owner with a release compare/exchange.
- The 32-bit ticket counters use modulo arithmetic. The kernel topology is
  bounded to 64 CPUs, so fewer than 2^31 outstanding tickets is an explicit
  system invariant.
- Kernel code must use `pros_ticket_lock_acquire_irqsave()` and
  `pros_ticket_lock_release_irqrestore()`. The first captures IF and executes
  CLI before reserving/waiting; the second releases ownership before restoring
  IF only when it was enabled on entry. Each nested acquisition needs its own
  token.
- Raw acquire/release are for host-side concurrency tests or callers that
  already guarantee local interrupt non-reentrancy. They are not a substitute
  for the IRQ-save API in kernel code.
- Locks are non-recursive. Never acquire a lock from NMI context, never sleep,
  schedule, perform synchronous I/O, or wait on a condition while holding one.
  Keep critical sections bounded.
- The lock type has a 64-byte footprint but only 8-byte alignment, preserving
  compatibility with the current heap's 16-byte allocation alignment. Place
  heavily contended lock instances on cache-line boundaries when the owning
  object layout can guarantee it.

## Current boundary

This change only introduces the primitive, its IRQ-save wrapper, and a host
stress test. Existing global scheduler queues, thread registry, PMM bitmaps,
heap metadata, page-table structures, and several subsystem-private locks
remain independently synchronized or single-CPU-only. A working ticket lock
does not make those subsystems SMP-safe by itself.

The existing nested IRQ guard in PR #706 is explicitly UP-only and is not
reused as an SMP lock. Private locks in IPC, PCI, block, USB DMA, xHCI, USB MSC,
and ATA have different blocking/interrupt contracts; they must be audited
before any migration to the common primitive.

## Validation required before AP startup

1. Run the host ticket-lock test (single-owner, wrong/double release,
   counter-wrap, and six-thread mutual-exclusion stress).
2. Run Build/Boot, Security Architecture, ISO QEMU, reserved-LINT0 QEMU, and
   native BIOS QEMU on the exact PR head.
3. Integrate and test scheduler/runqueue and thread-registry locking.
4. Integrate and test PMM, heap, and page-table mutation synchronization,
   including lock ordering and rollback paths.
5. Audit private subsystem locks and interrupt/NMI call contexts.
6. Keep AP INIT/SIPI execution disabled until all required global state and
   per-CPU architecture state are safe under concurrent execution.

QEMU validation does not replace physical multi-CPU hardware validation.
