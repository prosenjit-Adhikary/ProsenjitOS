# SMP locking and lifecycle dependency audit

Updated: 2026-12-26

## Current verified prerequisites

| Layer | Current implementation | Verified boundary | Still missing |
|---|---|---|---|
| CPU inventory | ACPI/E820-derived bounded topology | Firmware identity validation; unsupported x2APIC rejected | x2APIC identity path |
| CPU-local state | Per-CPU record registry, descriptor preparation, CPUID xAPIC resolver, GS_BASE cross-check | Offline candidate identity is distinct from online/current CPU; exact-head ISO/native boot | Real AP C-entry and AP-private hardware activation |
| CPU lifecycle | DISCOVERED -> STARTING -> READY -> ONLINE, plus STOPPING/OFFLINE/FAILED | READY and ONLINE are separate release/acquire lifecycle states in host tests | Real AP-owned READY publication and BSP online admission |
| Shared lock primitive | IRQ-save/restore FIFO ticket lock | FIFO/contention/IF-restore/wrap tests; PCI config transactions converted | Lock ownership/order audit for every shared subsystem |
| PMM | One ticket lock around all public allocator metadata APIs | Eight-thread host uniqueness/free-count stress plus ISO/native boot tests (pending exact-head CI for this branch) | Physical CPU stress after AP startup; allocator client ownership/lifetime |

## Mandatory order before enabling AP scheduling

1. **PMM:** complete metadata serialization and audit every allocator entry point, including contiguous paths, user classification, managed extents and statistics. Boot memory-map initialization stays single-threaded before AP publication.
2. **Paging:** add a documented cross-CPU page-table mutation lock and a strict lock order. Audit map/unmap/rollback/large-page paths; prevent concurrent table reclamation. Do not call PMM while holding an incompatible lock or create reverse-order acquisition.
3. **Address-space residency:** track each CPU using an address space before it can execute it; update residency atomically across CR3 switches. A process address space cannot be destroyed while any CPU is active in it or preparing to enter it.
4. **TLB shootdown:** add APIC IPI delivery/dispatch, per-CPU request/ack generations, timeout/failure quarantine, and acknowledgements for all CPUs that may cache a translation. Unmap/free is forbidden until the shootdown protocol proves no CPU retains the mapping.
5. **Scheduler:** protect run queues and scheduler metadata with explicit locks/atomics, per-CPU current/idle thread state and CPU ownership. Define lock ordering; no lock may be held across a context switch, blocking operation or lock acquisition on a path that can switch.
6. **Thread/process lifetime:** add references for registry, run queue, executing CPU, parent/child and outstanding asynchronous users. Destruction must be deferred until all references and CPU execution ownership are gone; a dead thread's active stack cannot be freed by itself.
7. **IPC:** serialize channel queues and waiter transitions with explicit waiter references. Define channel->scheduler lock ordering; close/cancel/wake races must leave each waiter in exactly one terminal state and release exactly one reference.
8. **Object/handle and heap metadata:** audit all shared registries, generation tables, heap arenas and allocator metadata for cross-CPU concurrency. Local interrupt masking alone is not cross-CPU exclusion.
9. **LAPIC/IPI:** validate BSP/AP LAPIC mode, per-CPU EOI and interrupt routing, reschedule IPI and TLB IPI paths. Do not admit APs until timer/IPI lifecycle is reliable.
10. **AP startup and teardown:** copy the trampoline into a validated low-memory SIPI page, send INIT/SIPI through the admitted BSP LAPIC, verify bounded C-entry/READY handshake per AP, and quarantine failures. CPU offline must drain scheduler/interrupt/TLB ownership before resources can be reclaimed.
11. **Validation:** QEMU with 2 and more vCPUs, repeated start/stop/failure injection, simultaneous process creation/exit, cross-CPU IPC wakeups, concurrent map/unmap, TLB invalidation and stress with retained filesystem/ATA/CPL3 regression markers.

## Explicit disabled boundary

Until paging, address-space residency, TLB shootdown, scheduler queues, thread/process/IPC lifetime and APIC IPI admission all pass exact-head multi-vCPU tests, APs must remain offline and AP scheduler participation must remain disabled. A mailbox, trampoline image, lifecycle state machine, single ticket lock, or host pthread test alone is not proof of SMP readiness.
