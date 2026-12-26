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


## Implemented: shared kernel paging-tree lock (2026-12-26)

- Public kernel paging APIs now serialize the shared kernel PML4 tree with an IRQ-save FIFO ticket lock. This covers kernel mapping, region mapping/unmapping, leaf unmap, translation/query and physical-limit updates.
- Mapping rollback uses internal lock-held unmap helpers; it must not recursively acquire the public paging lock.
- The one permitted nested order is paging lock -> PMM lock. PMM never enters paging. NMI handlers must not take either lock.
- Raw kernel PML4 pointer export was removed. Address-space creation copies kernel PML4 entries under the paging lock.
- `paging_init()` remains a BSP-only boot operation and must finish before any AP can be online.

### Still mandatory before AP scheduling

- The per-process user page-table tree in `address_space.c` still needs per-space mutation/read-side synchronization and lifecycle exclusion. Its user map/unmap/translate/destroy/owned-page-list operations are not made SMP-safe by the kernel-tree lock.
- Kernel PML4 entries added after an address space is created are not automatically propagated to already-existing roots. The root snapshot is atomic, but the root propagation/lifetime policy still has to be designed and tested.
- Local `INVLPG` is not a remote shootdown. No per-CPU active-address-space mask, IPI delivery/EOI/reschedule dispatch, generation-based shootdown acknowledgement, timeout quarantine or safe page-table/user-page reclamation is claimed.
- PMM serialization and kernel paging serialization still do not protect scheduler run queues, current-thread ownership, thread/process registries, thread references, IPC waiter references or cross-CPU teardown.
- AP startup remains disabled; mailbox/trampoline tests are not actual AP C-entry or online publication.


## Validation reconciliation — 2026-12-26

- Initial paging-chain Build/Boot run #51926315530 reached the PMM concurrency gate and failed at the aggregate worker-failure assertion in `tests/pmm_concurrency_test.c`. The paging-lock source contract itself passed.
- The PMM stress fixture now reports categorized counts for allocation exhaustion, invalid/duplicate live-page claims, release-claim mismatch, allocator-state mismatch, and user-page classification/free mismatch. This is diagnostic instrumentation only; it does not weaken the assertion or convert a failure into a pass.
- Do not mark PMM/paging ready, run later validation as passed, or enable AP scheduling until the categorized failure is resolved and the exact updated head passes the full test matrix.


## PMM stress fixture race correction — 2026-12-26

- Reconciled the paging-chain PMM test against the newer parent-branch fixture. The previous worker queried a user page immediately after freeing it; another worker could legally reallocate the same page before that query, turning valid reuse into a false test failure.
- The corrected fixture records released user-page addresses and checks their final free/non-user state only after every worker has joined. It separately reports invalid/duplicate claims, invalid releases, allocation exhaustion, metadata mismatches and user-page mismatches; all failure assertions remain strict.
- Restored the documented stress workload: 8 workers × 1,200 batches × 12 ordinary pages = 9,600 batches and 115,200 ordinary single-page allocation/free operations, in addition to user and contiguous-page paths.
- This fixes a test-harness race; it is not evidence of PMM correctness until exact-head Build/Boot and Security CI complete and all downstream steps run.
