# IRQ-safe SMP ticket-lock contract

The ticket lock is a short-critical-section primitive for shared kernel state.
Acquisition saves the local interrupt-enable state and disables maskable
interrupts before reserving a ticket. This prevents a maskable interrupt on
the owning CPU from recursively waiting behind the interrupted context.
Atomic ticket counters provide FIFO mutual exclusion between CPUs.

Rules:

- Every access to protected state must participate in the same lock protocol.
- Do not recurse, sleep, yield, perform blocking I/O, or context-switch while
  holding the lock.
- NMI handlers must not acquire it; disabling maskable interrupts does not
  block NMI delivery.
- Keep critical sections short. Ticket waiters spin with `pause`.
- Unsigned 32-bit ticket wrap is supported provided fewer than 2^31 tickets
  are outstanding simultaneously.
- This primitive alone does not make the physical page allocator SMP-safe.
  PMM integration requires a separate lock-coverage and lock-order audit.
- It does not establish CPU-local identity, AP startup safety, scheduler
  correctness, or interrupt-handler lock ordering.

The host test checks exact IF-state restoration, FIFO admission, counter
wraparound, and contended mutual exclusion. It is a primitive-level test,
not proof that all kernel shared state is protected.
