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
- The kernel test/stack (PML4[256]), MMIO (PML4[384]) and firmware alias (PML4[416]) windows reserve supervisor-only PDPT roots during BSP `paging_init()`. Address spaces copy those stable entries, so later leaf mappings in these windows are visible through previously created roots. A new kernel-half virtual window must add its PML4 slot to the boot-time reservation list and the shared-root self-test.
- Local `INVLPG` is not a remote shootdown. No per-CPU active-address-space mask, IPI delivery/EOI/reschedule dispatch, generation-based shootdown acknowledgement, timeout quarantine or safe page-table/user-page reclamation is claimed.
- PMM serialization and kernel paging serialization still do not protect scheduler run queues, current-thread ownership, thread/process registries, thread references, IPC waiter references or cross-CPU teardown.
- AP startup remains disabled; mailbox/trampoline tests are not actual AP C-entry or online publication.

## Current address-space synchronization boundary — 2026-12-26

- Each address-space object now owns an IRQ-safe ticket lock and an acquire/release `active_cpu_mask`. The mask is set by the executing CPU before the CR3 load and cleared only by that CPU after it has loaded a different root.
- Map, owned-map, unmap, translate, user-range validation and destroy operations serialize through the per-space lock. Destroy refuses any active CPU; mutation fails closed if a sibling CPU is resident because remote TLB shootdown is not yet implemented. A single resident local CPU can mutate under the lock and invalidates its own VA with `INVLPG`.
- `process_set_current()` enters the next address space before CR3 switch and retires the old residency after the switch. A same-root process change retains the one CPU residency bit.
- Lock nesting for mapping is address-space lock -> kernel paging lock -> PMM lock. PMM does not call paging/address-space code; kernel paging does not call back into an address space. NMI handlers must not acquire these ticket locks.
- This does not yet provide a remote TLB IPI, generation/ack protocol, timeout quarantine, active-CPU switch-vs-destroy proof on a multi-vCPU boot, or scheduler/thread/process/IPC lifetime references. APs remain offline. Exact-head QEMU SMP and host concurrency results are still required before AP scheduler admission.

## Shared kernel PML4 slot reservation — 2026-12-26

- Reserved the kernel test/stack, MMIO and firmware alias PML4 slots during BSP-only `paging_init()`, before any process address space is created.
- Each process root copies the stable supervisor-only PDPT pointers once. Later kernel leaf mappings in those windows therefore update tables shared by pre-existing roots rather than creating a PML4 entry visible only to the kernel root.
- The boot address-space self-test now creates an address space first, then creates kernel, MMIO and firmware mappings and walks the copied root to prove all three mappings are visible. It unmaps aliases and releases the test page on success or failure.
- Any new kernel-half VA window must reserve its PML4 slot before the first address-space copy and extend this regression. This is a root-sharing fix only; remote TLB shootdown and SMP scheduling remain disabled.

## Process address-space initialization correction — 2026-12-26

- The exact-head ISO boot exposed that `process_init()` was passing caller-owned, uninitialized stack storage directly to `address_space_create()`. The new per-address-space `root`, owned-page list, active-CPU mask and lock made that latent precondition visible as a nondeterministic initialization failure.
- `process_init()` now zero-initializes the complete caller-owned process object before address-space creation, including VM root/owned pages, lock/residency state, handles and reserved fields. The ELF rollback-isolation self-test poisons the entire incoming process object with `0xA5`, then requires initialization and rollback to succeed.
- This is a per-object initialization fix, not a lifetime/reference protocol; concurrent process construction, publication and teardown still require SMP-safe registry and object ownership.

## Mandatory CI validation execution — 2026-12-26

- The Build/Boot workflow now always executes CI changed-path mapping, QEMU timeout policy, Desktop script/DML unit tests, and Security Control Center functional/sanitizer tests for every pull request/push build. These no longer depend on path-selector booleans, so an otherwise green build cannot silently skip the requested regression gates.
- A no-base-SHA conservative fallback explicitly selects PMM and paging-lock tests as well as the existing build/boot matrix. Workflow changes select the full implemented validation matrix, including PMM and paging concurrency prerequisites.
- Exact-head evidence is still required; skipped steps from earlier candidate runs are not retroactively counted as passes.


## BSP LAPIC probe and ICR transport prerequisite — 2026-12-26

- The BSP boot path now makes an IF-preserving, read-only xAPIC ID/version admission attempt. Failure leaves the established PIC/PIT scheduler path intact.
- A bounded xAPIC ICR sender now exists behind an IF=0 hardware wrapper. Its pure state machine is host-tested for encoding, physical unicast, high-before-low ordering, pre-send busy refusal and post-send ambiguous timeout. The paired ICR transaction is serialized and lock acquisition itself is bounded.
- Fixed IPI vectors 0x42 (TLB shootdown) and 0x43 (reschedule) are reserved from generic allocation and IOAPIC routing. No IDT handler or EOI path for either vector is installed yet.
- No boot path invokes the IPI sender. No LAPIC software enable, INIT/SIPI, AP C-entry, READY/ONLINE publication, remote TLB acknowledgement or AP scheduling is enabled.
- The active-CPU mask in address_space.c remains admission metadata, not a shootdown protocol. A remote mutation/reclamation must still fail closed until generation-tagged requests are delivered and every target acknowledges or is quarantined before reclamation.


## Reserved LAPIC IPI receive path — 2026-12-26

- Installed IDT entries for reserved vectors 0x42 (TLB shootdown) and 0x43 (reschedule) through the existing paranoid-SWAPGS common interrupt entry.
- The host-testable TLB receive state machine validates a canonical page-aligned VA, performs local INVLPG, then release-publishes the matching generation ACK. Late ACKs after sender abandonment remain quarantined; duplicate/stale deliveries do not repeat invalidation.
- The reschedule vector only publishes reschedule_pending; it does not schedule, take scheduler locks, allocate, or block in hard-IPI context. Timer/scheduler consumption remains a separate gate.
- LAPIC SVR software delivery remains disabled; no sender is called by boot; ipi_ready is not published for APs; no remote shootdown publisher/collector, AP startup, or AP scheduling is enabled. APs remain offline.


## Object reference and handle-table hardening — 2026-12-26

- `pros_object.refcount` uses atomic compare/exchange retain/release. The unique 1-to-0 transition detaches and invokes an optional destructor exactly once.
- Each `pros_handle_table` owns an IRQ-safe ticket lock. Allocation, acquire/check, duplicate, close, close-all, and two-table transfer serialize entry mutation. `handle_acquire()` returns a retained object reference that callers must release.
- `handle_table_close_all()` detaches entries while locked and releases objects after unlocking. Move-transfer also defers object release and destructor callbacks until both table locks are dropped.
- Host pthread contention tests race handle acquisition against close and concurrently allocate/acquire/close entries in one table. The kernel boot self-test validates reference accounting, generation invalidation, table consistency, and single finalization.
- This does **not** yet implement process/thread registry references, per-CPU execution references, IPC waiter/channel pins, deferred thread-stack reclamation, or global heap/registry serialization. Those remain separate SMP gates; APs stay offline.


## Process registry, current-process and reap admission hardening — 2026-12-26

- Process-list membership, PID reservation, current-process ownership and reap admission now share an IRQ-safe ticket lock on the BSP. Production admission validates the current CPU record identity, logical/topology index, BSP flag and online publication; AP callers fail closed.
- `process_lookup_retain()` obtains a process object reference while registry membership is locked. A lookup that races a reap claim either pins the process before the claim (making the exact reference-count gate fail) or observes the reaping flag and cannot acquire a new reference.
- The CPU-current slot owns a process reference. `process_set_current()` pins the new process before switching CR3, publishes the new current pointer only after a successful switch, and drops the old pin after the old address-space residency is retired. `process_current_retain()` supports longer operations.
- Exit and wait use an explicit reaping admission state. Destructive thread-stack, handle-table and address-space cleanup runs outside the registry lock; final unlink revalidates ownership/reference counts. Failed preconditions leave the process registered and retryable.
- Process-owned thread creation is a two-phase transaction: pin the process before stack allocation; then revalidate membership/reaping under the registry lock while publishing the thread. If reap wins, thread creation releases its unused stack and temporary process pin.
- The handle-transfer syscall pins the target process while authorization and handle transfer use it.
- Host pthread tests cover current-process pin accounting, external references blocking reap, attachment-vs-exit exclusion, and deterministic lookup-vs-reap-claim order. Kernel process scheduler and thread registry remain BSP-owned until per-CPU run queues/current-thread state and full thread/IPC references are complete. No AP startup or AP scheduling is enabled.


## IPC operation and waiter lifetime hardening — 2026-12-26

- `process_acquire_handle()` now performs generation/rights/type validation and obtains an object reference in one handle-table-locked operation. The former raw-entry inspection in process handle-type and copy-transfer paths is removed.
- IPC SEND/RECEIVE syscalls pin the current process for the full operation and pin the channel object through the handle table before copying user buffers or touching ring state. All exit paths release both pins.
- A blocked IPC receiver owns an independent channel object reference stored in `thread->blocked_object`. Wait registration obtains the pin before blocking/publication. A successful wake removes the waiter under the channel lock but transfers the pin to the receiver until its retried receive has safely touched the channel; process/thread teardown also cancels and releases the pin when the receiver never retries. Cancellation removes any queued waiter under the channel lock and drops the retained reference only after unlocking.
- IPC ring/waiter bounds and count snapshots are validated under the channel lock. Lock IRQ masking uses the shared host-testable IRQ abstraction.
- Host regression covers owner-handle close while queued and after wake, pin retention through receive retry, failed-wake cancellation, teardown after wake, message receive, and duplicate cancellation. Kernel boot self-tests verify the corresponding waiter reference-count transitions.
- This closes channel object lifetime, not thread object/stack lifetime. A thread already removed from the wait queue remains governed by the separate thread execution-reference and deferred-stack reclamation gate; per-CPU scheduler and AP readiness remain incomplete.


## Global scheduler queue serialization and BSP execution fence — 2026-12-27

- The global run queue uses an IRQ-save FIFO ticket lock for queue links, membership reads, enqueue/dequeue, BLOCKED/READY transitions, snapshots and process-owned queue removal.
- The guarded kernel-stack slot bitmap has a separate short ticket-lock section. Slot reservation/release ends before paging or PMM work; this lock is never held across allocator, page-table, blocking or context-switch paths.
- Scheduler and thread-registry entry points validate CPU-local identity, topology index, BSP flag and acquire-observed online state. Non-admitted AP callers fail closed. Process policy, handle, current-process and registry APIs share the same predicate.
- These locks do **not** make the global current-thread pointer, thread registry, per-CPU execution references, thread-stack reclamation, user address-space page tables or AP scheduler execution SMP-safe. APs remain offline until per-CPU ownership and lifetime protocols are independently implemented and validated.
- Host validation adds CPU-admission cases and a static run-queue lock contract alongside existing ticket-lock contention tests. Exact-head Build/Boot must pass ISO and native BIOS QEMU with existing IPC, process-reap, ProsenjitFS, CPL3 and timer-preemption regressions.



## Four-vCPU SMP exact-head verification and remaining lifetime gates — 2026-12-28

- Exact code head `9e5d4a420f4e699f25c68eef9dbcba3d6dd26746` passed Build/Boot run [#18255](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/52212816033) and Security Architecture run [#17741](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/52212816030). The Build/Boot job completed the kernel/host suite, ProsenjitFS block-init diagnosis, exFAT formatter, ISO QEMU, UEFI/OVMF four-vCPU QEMU, and Native BIOS QEMU.
- UEFI runtime evidence on that exact head: BSP plus three APs ONLINE; each AP's periodic timer scheduled a registered process-owned CPL3 thread; reschedule IPI/EOI fanout completed; four remote TLB shootdown/ACK/owned-page-reclaim rounds passed with remote target mask `0x3` and active CPU mask `0xF`. The BSP CPL3 timer-preemption regression also passed with five observed same-process user-to-user handoffs and FS/GS restoration.
- Host tests added to the staged branch include a 256-round pthread IPC send-vs-waiter-cancel race and process-wait thread-reap failure/retry injection. These are host concurrency/fault-injection results, not a QEMU cross-CPU blocked-IPC test or a concurrent AP process-teardown stress test.
- AP scheduler admission validates the registered RUNNING process-owned current thread, matching CPU-local process, saved CPL3 interrupt frame, clear pending acquire/release slots, and a stable second CPU-local snapshot under the thread-registry lock. Interrupt-frame kind is invalidated before capture and atomically republished with the saved frame.
- **User-page pinning is still not implemented.** The address-space API has no explicit user-page pin/unpin reference. Mapping fails closed while sibling CPUs are resident; unmap can use the remote TLB shootdown coordinator and delays frame/table reclamation until target ACKs. Synchronous usercopy validates the range and then performs its fault-contained byte copy with local interrupts disabled; a remote shootdown must wait for that CPU's IPI acknowledgement. This does not replace a page-pin API for asynchronous I/O, DMA, deferred work, or a validation-to-copy race contract.
- **Concurrent multi-CPU teardown remains unverified.** Thread reaping checks registry/run-queue membership, blocked-object/wait state, per-CPU current and pending acquire/release slots, active RSP and TSS stack ownership, then revalidates under registry+run-queue locks. Existing process-reap fault injection verifies fail/retry ordering, but does not race process/thread destruction against AP execution on QEMU.
- **Cross-CPU blocked IPC remains an integration gate.** The current #948 CPL3 assembly path exercises send/receive and capability close, but its receive is not the #794 blocked-receive/kernel-worker wake/USER-frame-resume scenario. #794 contains that different scenario plus initramfs/VFS/file-syscall work; do not infer it is integrated into #948.
- Fresh changed-file comparison of #794 (head `a0c964004191df1a9ebe77d9d310d0d7cc17ee35`) and #948 (tested head above) finds ten shared paths: `.github/workflows/build.yml`, `boot/entry.asm`, `docs/DEBUG_LOG.md`, `kernel/context_switch.asm`, `kernel/include/thread.h`, `kernel/kernel.c`, `kernel/syscall.c`, `kernel/thread.c`, `scripts/build.sh`, and `scripts/test_timer_irq_assembly.sh`. The #794 changes include a real blocked CPL3 receive/wake and VFS initramfs round-trip; #948 changes include AP scheduling, CPL3 timer handoffs and SMP runtime probes. Reconcile by function/hunk and preserve both contracts; do not merge/cherry-pick #794 wholesale. The #794 process-root/VFS lifetime contract also needs a single process-lifetime protocol before integration.
- Current follow-up head `55143de61662617a7700b2ade5f0cc9dad9c67c2` removes temporary shell tracing from the segment-state/kernel-stack scripts and the workflow. Security Architecture run #17743 passed; Build/Boot run #18257 is revalidating the cleanup head. Do not transfer #18255's exact-head claim to this later SHA until #18257 completes.
- Keep PR #948 and its dependency PR #944 Draft. The leaf cannot merge independently; exact integrated dependency-chain verification, independent review, explicit user-page lifetime design, multi-CPU teardown stress, cross-CPU blocked IPC, and #794 overlap reconciliation remain release gates.


## 2026-12-28 follow-up — cross-CPU IPC and process teardown runtime evidence

The historical gaps recorded above are superseded only for the bounded scenarios below; they are not evidence of broad SMP stress or a completed integration into `main`.

- PR #953 exact head `4bd46adb92b2e45649ec1f1ff99b0436585f31ce` passed Build/Boot [run 52230151948](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/52230151948) and Security Architecture [run 52230151956](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/52230151956). Its UEFI/OVMF four-vCPU fixture emitted the cross-CPU blocked CPL3 IPC wake/resume PASS marker, with the receiver on logical CPU 0 and sender on logical CPU 1.
- PR #954 exact head `5033937028354a0913a168f693de5e3d189bf035` passed Build/Boot [run 52250451959](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/52250451959) and Security Architecture [run 52250452064](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/52250452064). Its UEFI/OVMF four-vCPU fixture emitted the multi-CPU process/thread teardown and deferred-stack-reclamation PASS marker for three remote AP targets.
- The PR #954 Build/Boot run executed and passed the required CI path-mapping/QEMU-timeout policy, architecture/documentation contracts, shared paging-tree lock tests, concurrent PMM test, Desktop/DML tests, Security Control Center service tests, timer/IRQ invariants, SMP scheduler/CPL3 contracts, kernel build, ProsenjitFS block-init diagnosis, exFAT formatter, ISO QEMU, UEFI/OVMF four-vCPU QEMU and Native BIOS QEMU. The Security Architecture job also passed on the same head.
- The #953 and #954 results are exact-head results on successive stacked PR heads, not a single integrated-branch or `main` validation. Both PRs remain Draft and unmerged pending ordered dependency integration and review.

### Remaining gates after these runtime probes

- Reconcile PR #794 by function/hunk before any VFS/initramfs integration. The current #794 and #948 file lists share 12 paths: `.github/workflows/build.yml`, `boot/entry.asm`, `docs/DEBUG_LOG.md`, `kernel/address_space.c`, `kernel/context_switch.asm`, `kernel/include/address_space.h`, `kernel/include/thread.h`, `kernel/kernel.c`, `kernel/syscall.c`, `kernel/thread.c`, `scripts/build.sh`, and `scripts/test_timer_irq_assembly.sh`. The #794 process/VFS lifetime implementation is from a separate single-CPU branch; do not merge or cherry-pick it wholesale.
- Repeat concurrent process/thread teardown and stack-reclamation stress across multiple APs, including deterministic transport/late-ACK and failure injection. #954 proves one bounded three-remote-AP teardown scenario, not exhaustive race coverage.
- Define explicit user-page lifetime/pinning for asynchronous I/O/DMA and deferred users; the address-space-wide synchronous user-range pin is not a per-page or DMA pin API.
- x2APIC, CPU hot-plug/stop, more than four vCPUs, Native BIOS AP startup and physical-hardware SMP remain unverified/out of scope. The positive SMP runtime fixture is UEFI/OVMF xAPIC with four vCPUs.
- No general production userspace process-spawn/exit service is claimed by this staged kernel-worker/supervisor teardown probe.


## Execution authorization lifecycle lock-order addendum — 2026-12-31

**Status:** design audit/reference only; no code change or runtime test is claimed by this addendum.  
**Reviewed source base:** \`c8df220a8652356612c3ff6fe4fa100db6c67117\`.  
**Canonical implementation plan:** [\`docs/EXECUTION-TRUST-SPEC.md\`](EXECUTION-TRUST-SPEC.md).

### Existing lock edges relevant to execution lifecycle

- The established address-space nesting remains **address-space lock -> kernel paging lock -> PMM lock**. Do not call allocation/free, page-table mutation, TLB shootdown/wait, or address-space destruction while holding process/thread registry admission locks.
- The process/thread publication path has the established **process_registry_lock -> thread_registry_lock** order. Preserve it; do not introduce the reverse edge.
- Existing two-phase thread attachment pins the process, performs stack allocation outside the admission lock, then revalidates process admission before registry publication. Execution-state admission must integrate with this protocol rather than bypass it.
- Existing final CPU-local thread publication uses process admission before the thread-registry lock. The execution authorization's final publish must compose with this path without adding a lock held over context switch or memory-management work.

### Required execution-state implementation strategy

- Use a single atomic per-process \`exec_state\`; remove \`exec_authorized\` rather than keeping two sources of truth.
- Use \`process_registry_lock\` for short state claims and commits. Release it for allocation, ELF mapping, address-space operations, unmapping, TLB shootdown, and other long work. The intermediate state (\`LOADING\`, \`PUBLISHING\`, or \`UNLOADING\`) excludes competing lifecycle operations.
- Reacquire admission and revalidate the process/state before commit. A stale state, failed CPU-admission check, or unknown ownership result must fail closed.
- This is not permission for uncoordinated direct map/unmap calls. Audit every address-space mutation/destroy caller and either route it through lifecycle ownership or prove it cannot touch the executable mapping.
- \`thread_process_has_live()\` currently returns an integer and can report zero when scheduler CPU admission fails. Replace this ambiguous result with an explicit NONE/LIVE/ERROR (or equivalent) result. LIVE and ERROR/UNKNOWN both prohibit destructive unload.
- Process exit/reap and \`process_release_resources()\` are part of the same lifecycle boundary. Resolve the preflight/partial-release hazards already recorded in \`docs/NATIVE-SPAWN-CONTRACT.md\`; do not claim exit serialization complete while teardown can partially release resources before a later check fails.
- POISONED is permanent for the process lifetime: scheduler admission, both process-thread attachment entry points, thread publication, and process exit/resource cleanup must not treat the process as runnable or as safely cleaned. Retain references/ownership for mappings that could not be unmapped.

### Deterministic validation gates

- N-16: after the process claims \`AUTHORIZED -> PUBLISHING\`, inject a failure at every later validation/initialization boundary; verify terminal SPENT, no runnable thread, and retry denied.
- N-18a: two CPUs compete for the same first-thread claim; exactly one claim/publication.
- N-18b: force both thread-init/unload winner orders with barriers; no thread can publish against unmapped image/stack pages.
- N-18c: force both thread-init/process-exit winner orders; exit cannot release resources during PUBLISHING and a reaping/dead process cannot publish.
- Include unmap-failure injection and verify POISONED plus retained ownership. Host tests are useful but do not replace real multi-vCPU QEMU verification.

The detailed frozen requirements, state machine, negative tests N-01..N-18, positive CPL3 acceptance, implementation phases, and completion checklist are maintained in \`docs/EXECUTION-TRUST-SPEC.md\`.
