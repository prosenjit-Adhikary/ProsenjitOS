# SMP Locking Dependency Audit

**Status:** Source audit plus incremental SMP-lock implementation. No AP startup or multicore runtime correctness is claimed.
**Audited branch:** `feat/smp-ticket-lock-foundation-20261214`
**Audited implementation source HEAD:** `fe1660b22bc2e0744d8058c3ffe7ccee2518e669` (the following commit is documentation-only; no kernel source changes)
**Related PR:** [#790](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/790)

## Verified current baseline

- CPU topology and CPU-local registries validate bounded topology invariants. These checks are integrity validation, not scheduler or memory synchronization.
- `kernel/include/irq_state.h` now centralizes local interrupt-state handling. `pros_irq_save_disable()` captures RFLAGS then executes local `cli`; `pros_irq_restore()` restores only the saved IF state. Memory clobbers constrain compiler motion, and nested disabled sections preserve the outer disabled state.
- This IRQ helper is **not** a lock: it provides no cross-CPU exclusion, ownership, fairness, or protection against another CPU mutating shared data.
- `kernel/ipc.c` and `kernel/pci.c` use atomic test-and-set locks with local IRQ masking. Their protected domains remain separate. The IRQ helper centralizes interrupt-state mechanics, not lock semantics.
- FatFs provider serialization remains a fail-fast atomic busy gate, not a general scheduler-aware mutex.
- `kernel/thread.c` now resolves `current_thread` through the executing CPU's validated `pros_cpu_local` record. The cooperative scheduler masks local interrupts across run-queue mutation, CR3 selection, and current-thread/current-process publication; the interrupt scheduler uses one validated CPU-local record through its transition (interrupt-gate entry already has IF cleared). Local IRQ-save wrappers now cover BSP thread initialization/stack allocation, manager reset, run-queue enqueue/dequeue/removal, state changes, block/wake, process-thread reaping, and kernel-thread stack reaping. The global `runq_head`, `runq_tail`, `thread_registry`, and stack-slot bitmap remain shared and have no cross-CPU SMP guard; these wrappers prevent only same-CPU maskable-interrupt reentrancy.
- `struct pros_cpu_local` now carries both `current_thread` and `current_process` ownership slots. `thread_current()`/scheduler transitions and `process_current()`/address-space transitions use the current CPU record resolved through the xAPIC ID register and validated online registry. The slots are CPU-local, but this does not make the shared run queue, registries, PMM, VMM, or thread lifecycle SMP-safe.
- `kernel/process.c` no longer has a file-static global `current_process`; current address-space ownership is stored in the CPU-local record. `process_set_current()` returns failure when CPU lookup or CR3 switching fails. It disables local maskable interrupts across CR3 plus owner-pointer publication, preventing the local timer from observing a mixed state. Process exit now keeps local scheduling excluded across thread termination and zombie-state publication; process unregister keeps it excluded across thread reaping and list unlink; manager reset leaves the active address space before clearing ownership. Both scheduler paths check the switch result, including NULL/kernel-thread targets. The process list and PID allocator remain global and unguarded. These are local-CPU protections, not cross-CPU synchronization; AP scheduling remains prohibited.
- Thread initialization inserts into a global registry and allocates from a global stack-slot bitmap. Reaping removes registry nodes and releases stack mappings/pages. These lifecycle paths must be included in any scheduler/registry synchronization design, not just timer scheduling.
- `kernel/memory.c` protects every public PMM allocation/free, contiguous-range, user-page classification, allocation-state, and statistics operation with a dedicated fair `pros_ticket_lock`. This serializes PMM bitmap/counter metadata across CPUs when all callers use the public API. The user-page allocate-and-classify operation remains one protected transaction. Host tests define `PROSENJIT_HOST_TEST` only to suppress privileged CLI/STI instructions; the atomic ticket lock remains active. `physical_memory_init*()` is boot-only and must finish before AP publication. The PMM lock order is one-way: `paging_lock -> pmm_lock`; PMM internals never call paging APIs.
- `kernel/paging.c` now serializes all public runtime kernel-page-table walks and mutations with `paging_lock`, a fair ticket lock that disables local maskable interrupts while waiting/holding. Map, unmap, region map/rollback, translation, and query paths use locked public wrappers and non-recursive internal helpers. `alloc_table()` may enter PMM while this lock is held, establishing the documented `paging_lock -> pmm_lock` nesting. This serializes the shared kernel page-table memory structures across CPUs, but it does not solve remote TLB coherence: `invlpg` and CR3 writes affect only the calling CPU, and no cross-CPU shootdown/acknowledgement protocol or address-space generation tracking exists. The region map/unmap helpers are atomic against other callers using the public API. `paging_unmap_page()` still does not reclaim empty PT/PD/PDPT pages, and rollback may leave empty intermediate tables allocated. Do not add table-page reclamation until exclusive ownership and remote TLB quiescence are guaranteed.
- `kernel/address_space.c` now has a per-address-space `pros_ticket_lock`. User map/unmap, owned-page list updates, translation, range validation, and local CR3 switch are serialized through public API wrappers. `address_space_destroy()` takes the same lock, rejects the locally active CR3, publishes `root=NULL` and detaches the owned-page list before releasing the lock, then reclaims detached tables/pages; callers waiting on the lock therefore see an empty space rather than reclaimed page-table memory. This closes concurrent API mutation/query and local switch-vs-destroy races when all callers use these APIs and the address-space object itself remains alive. The lock is not an active-CPU residency protocol: destroy still checks only the executing CPU's CR3, unmap uses local `invlpg`, and there is no active-CPU mask, generation counter, remote shootdown request/ack, or deferred-free queue. APs must remain offline and process migration/AP scheduling prohibited until those mechanisms exist. Direct writes to page-table entries outside the API (the current self-test has one deliberate corruption case) must remain test-only or be brought under the same lock.
- Interrupt entry stubs execute `cli`, which disables maskable interrupts only on the executing CPU. It does not serialize another CPU.
- `kernel/paging.c::alloc_table()` calls the physical allocator while `paging_lock` is held. The current lock order is `paging_lock -> pmm_lock`; PMM code must never call paging while holding `pmm_lock`, or a lock-order cycle/deadlock would result.
- Thread stack creation composes PMM allocation and kernel page mapping; stack release composes unmap and PMM free. These operations currently rely on the single-CPU execution model. The new PMM wrappers prevent local interrupt reentrancy but do not make the PMM SMP-safe.

## Scheduler and IPC transition audit

The scheduler has more shared state than the run-queue links alone:

1. `thread_current()` and `process_current()` now resolve per-CPU execution/address-space ownership. The timer/interrupt scheduler still manipulates a global run queue and global thread registry, so per-CPU current pointers alone do not enable SMP scheduling.
2. `thread_schedule_interrupt()` saves the interrupted frame, may retry an IPC wake, selects a successor, enqueues the predecessor, activates the successor's kernel stack, switches address spaces, then publishes the selected thread as current/running. These steps form one state-transition protocol and cannot be made safe by adding a lock only around enqueue/dequeue.
3. `thread_block()` changes the current thread to BLOCKED and records a wait channel. `ipc_channel_wait()` performs waiter registration around that operation under the channel lock and local interrupt masking.
4. `ipc_channel_send()` and `ipc_channel_wake_one()` call `thread_wake()` while holding the channel lock. `thread_wake()` changes thread state and inserts into the global run queue. A future scheduler guard must define a consistent channel-lock/scheduler-lock order and must not hold a spinlock across a context switch.
5. `thread_terminate_process()`, `thread_reap_process()`, `thread_reap_kernel()`, and process unregister/reap paths mutate or traverse the same thread/process registries and must participate in the lifetime protocol.
6. The kernel-thread bootstrap and interrupt-idle paths now clear the executing CPU's current-thread slot. The global run queue and thread registry remain shared, so AP scheduling is still prohibited.

The inspected single-CPU IPC path does **not** support the earlier hypothetical scenario in which a local timer preempts a blocked waiter while it owns the channel lock: local interrupts are disabled during the relevant registration sequence, and `thread_block()` itself does not context-switch. The SMP race is instead the cross-CPU interaction between channel-protected wakeup and the unguarded global scheduler structures.

## Required implementation order

1. Keep the IRQ-save/restore contract explicit and tested. Do not mistake local interrupt masking for an SMP lock; keep NMI handlers out of ordinary spinlock paths.
2. Per-CPU current-thread/current-process ownership is now in place as an initial boundary. It is not a scheduler design by itself: define run-queue ownership, migration rules, process lifetime/current-owner checks, and transition atomicity before AP scheduling.
3. Define atomic waiter registration, BLOCKED transition, wakeup, cancellation, and thread lifetime rules. Establish channel-lock/scheduler-lock ordering. No scheduler lock may be held across a context switch.
4. Include thread registry, process registry/current-process state, thread exit/reap, kernel bootstrap/idle, and stack-slot allocation in the synchronization and ownership model.
5. PMM public metadata operations now use a dedicated ticket lock. Preserve the one-way `paging_lock -> pmm_lock` order and keep initialization boot-only.
6. Kernel VMM and per-address-space API mutations now use ticket locks. The remaining memory-safety gate is active-CPU address-space residency tracking plus cross-CPU TLB invalidation/acknowledgement before remote address-space reuse or physical-page reclamation.
7. Audit all lock nesting across IPC, scheduler, registries, PMM, VMM, PCI configuration, and provider gates. Define failure/rollback behavior before converting existing locks.
8. Only after these gates pass may AP scheduler participation be enabled. AP online publication must follow installation of that CPU's private descriptor, stack, interrupt, and local state.

## Non-goals and safety gates

- Do not introduce one global lock around allocation, page-table operations, or context switching.
- Do not assume local `cli` is an SMP lock.
- Do not call blocking operations while holding a spinlock.
- Do not acquire a scheduler lock from NMI context.
- Do not free/unmap memory for remote CPUs until TLB invalidation and acknowledgement semantics exist.
- Do not mark APs online or start AP scheduling while PMM, VMM, process ownership, and scheduler invariants remain single-CPU.

## Validation boundary

At exact code HEAD `36b41db9705a92e8c4adb7172550b8d1badcc892`, Security Architecture passed (run [49276223012](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/49276223012)) and Build/Boot passed (run [49276223051](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/49276223051)). The PMM host fixture now defines `PROSENJIT_HOST_TEST` so its IRQ abstraction is a no-op in userspace tests; the kernel build retains the real local IRQ-save/restore implementation. The intermediate privileged-instruction host-test failure was corrected and both workflows pass at this exact HEAD. Repository CI is not proof of SMP correctness. This document records source-level dependencies; it does not enable AP startup or claim multicore runtime validation.


## PMM ticket-lock follow-up (2026-12-20)

- Exact source head: `b82136b8f475c8ffa64586f0d83ad0d21fa2180a`.
- Replaced the PMM's local-IRQ-only wrappers with a dedicated `pros_ticket_lock` protecting every public PMM allocation, free, contiguous-range, user-page classification, allocation-state, and statistics operation.
- The ticket lock disables local maskable interrupts while waiting/holding and serializes access across CPUs. The existing host-test IRQ abstraction remains in `irq_state.h`; host fixtures do not execute privileged CLI/STI instructions.
- Lock nesting is explicitly one-way: `paging_lock -> pmm_lock` is permitted because page-table allocation/rollback may allocate or free physical page-table pages. PMM internals never call paging APIs, so the reverse edge is absent in the inspected implementation. Callers must not acquire paging while holding `pmm_lock`.
- `physical_memory_init()` and `physical_memory_init_from_boot_v1()` remain boot-only initialization routines and must complete before any AP is published online. They are not runtime reinitialization APIs.
- This closes the PMM metadata race at the primitive/API boundary; it does **not** make the VMM, per-process address spaces, global scheduler queues, process/thread registries, or TLB lifetime SMP-safe. AP startup and AP scheduling remain disabled.
- Exact-head Build/Boot and Security workflows were queued when this note was written. Do not mark this follow-up validated until both workflows finish successfully on this exact SHA.


### PMM host concurrency regression

- `tests/boot_v1_pmm_test.c` now starts four pthread workers. Each performs 5,000 public PMM allocate/free pairs against the real PMM implementation, then verifies the free-page count returns to its pre-stress value.
- The host fixture links with `-pthread`; `PROSENJIT_HOST_TEST` disables only privileged local IRQ instructions, not the atomic ticket-lock operations.
- This is a host concurrency regression for PMM lock coverage, not a substitute for multi-vCPU QEMU AP execution or physical hardware testing.
- Current code head at this update: `cb0b1fd4dc4f579bda97180bec7f2ec9c391a1ca`. Exact-head CI is required before considering this checkpoint validated.


## Per-address-space lock follow-up (2026-12-20)

- Exact code head: `401ad197961abe922a7dc74746b7fb2faf6e27e1`.
- Added a per-address-space ticket lock to the address-space object.
- Locked user map/unmap, owned-page bookkeeping, translation, range validation, and local address-space switch APIs.
- Destruction now takes the same lock, checks the local CR3 while switch operations are excluded, publishes `root=NULL` and detaches owned-page metadata before releasing the lock, then reclaims the detached page tables and owned leaf pages. New API entrants fail closed after observing the empty root.
- The lock does not prove remote CPU non-residency. The current local CR3 check and local `invlpg` are insufficient for remote CPUs; AP startup and process migration remain disabled pending active-CPU masks, TLB shootdown/acknowledgement, and deferred reclamation.
- The address-space object itself must remain alive until all API callers have returned. Direct page-table writes bypass the lock and are not permitted in runtime paths.
- Exact-head Build/Boot and Security CI were queued after this change. Do not mark this checkpoint validated until both pass on this exact SHA.


## Exact-head audit and CI verification (2026-12-20)

- Audited source HEAD: `c6997b7f85147b738eac18936b78bb8595fabb61`. Earlier sections preserve historical source heads for incremental checkpoints.
- Exact-head Build/Boot workflow [50530037253](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50530037253) completed successfully. Its `build` job, including native BIOS QEMU boot testing, passed.
- Exact-head Security Architecture workflow [50530037241](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50530037241) completed successfully.
- The address-space lock serializes API entry points but does not provide object reference counting. Callers must keep the owning process/address-space object alive until each API call returns.
- No remote address-space residency tracking, TLB shootdown IPI handler/acknowledgement, or deferred page reclamation exists. `apic_hw.c` contains bounded LAPIC INIT/SIPI command primitives, but there is no AP trampoline/startup lifecycle or safe AP-online publication path in this PR. AP startup, migration, and AP scheduling remain disabled.
- These CI results validate the tested build/boot and security checks on this exact head; they do not establish multicore runtime correctness or physical-hardware SMP correctness.

## Thread stack-slot reservation follow-up (2026-12-20)

- Exact source head: `3165ff8ec1d299a5869c33e35429b4e26ef95b7d`.
- Added a dedicated ticket lock for the global kernel-stack slot bitmap. Slot selection/reservation and slot release are serialized across CPUs.
- The slot lock is held only while reading/updating the bitmap. It is released before physical-page allocation, page mapping/unmapping, and PMM calls; this avoids nesting the slot lock with paging/PMM locks.
- A reserved slot remains marked allocated while its pages are mapped or reclaimed, so another allocator cannot reuse its virtual range during those operations.
- This change protects only stack-slot reservation metadata. It does not protect thread registry membership, run-queue links/state, thread object lifetime, or remote CPU use of a stack. Reaping remains BSP-only until a scheduler/lifetime protocol proves no other CPU can execute or reference the thread.
- Exact-head Build/Boot and Security workflows must pass on this source head before this follow-up is considered validated. No AP startup or AP scheduling is enabled.

## Current PR head verification trigger (2026-12-20)

- Current branch head: `b719c567f5dd2f8adb547e4345caf51325ece897`; the stack-slot implementation is in its parent source commit `3165ff8ec1d299a5869c33e35429b4e26ef95b7d`.
- The first CI attempts for the source commit were cancelled when this audit follow-up was pushed. Re-run Build/Boot and Security on the updated branch head; do not treat the cancelled attempts as validation.
- The implementation remains deliberately narrow: only stack-slot bitmap reservation is cross-CPU serialized. Global run queue, thread/process registry, thread object lifetime, AP startup, active-CPU tracking, and remote TLB shootdown remain incomplete and AP scheduling stays disabled.


## Usercopy and page-lifetime audit (2026-12-20)

- Audited exact source head: `5f8e1d93c425bd8a304f760340401911cbf3417b`.
- `kernel/usercopy.c` still stores fault-recovery active/RIP state in two global variables. `kernel/cpu_local.c` deliberately does not install GS_BASE, and the current accessor resolves CPU identity through the LAPIC MMIO ID register. Therefore the current assembly usercopy path is not per-CPU and must not run concurrently on APs.
- `kernel/usercopy.asm` executes `cli` before publishing the recovery state and restores RFLAGS only after the entire byte-copy loop. This prevents local interrupt reentrancy while the global recovery record is active, but leaves maskable interrupts disabled for the full caller-supplied copy length. It is not an acceptable SMP/per-CPU recovery design and must be replaced before AP scheduling.
- `copy_from_user()` and `copy_to_user()` validate the page-table range through `address_space_validate_user_range()`, then release the address-space lock before the assembly dereference. A concurrent unmap/destroy can therefore invalidate the mapping between validation and access. The current usercopy fault fixup returns an error for a fault, but it does not pin pages or prevent the physical page from being reclaimed/reused during the copy.
- The current owned-page list tracks ownership only; unowned mappings are also supported, so adding a pin count only to `pros_owned_page` would not cover every mapped user page. A correct pin design must cover every leaf mapping and make unmap/destroy reject or wait for active pins, with balanced release on every success/fault/rollback path. Physical reclamation must occur only after pin count reaches zero and, once APs are enabled, after remote TLB quiescence.
- No partial pinning change is safe to publish until mapping metadata ownership, unmap semantics, process/address-space object lifetime, and fault recovery are designed together. Keep AP startup, process migration, and AP scheduling disabled.


## Per-CPU usercopy fault-state implementation (2026-12-20)

- Source change: CPU-local records now own separate `usercopy_fault_active` and `usercopy_fault_rip` fields. The fields are initialized for every registry slot before CPU publication.
- The usercopy C wrappers resolve the current online CPU through the existing validated xAPIC identity path and pass the two field addresses to assembly. The assembly no longer references global fault-recovery variables; it publishes the fixup RIP before setting the active flag and clears only the executing CPU's fields.
- The CPU-local host regression verifies the recovery fields start clear and that setting one CPU's active/RIP state does not change another CPU's record.
- This change removes cross-CPU sharing of the recovery record but does not complete user-page pinning, address-space lifetime protection, or TLB quiescence. The assembly still disables local maskable interrupts for the duration of the copy, so interrupt-latency/preemption semantics need a separate bounded-copy or nested-recovery design before AP user threads are enabled.
- Exact source head for this follow-up: `b100f0c938faefcef171659f11c8cb13b308059b`. CI has not yet been run on this exact head; do not mark the change validated until the complete build and security workflows pass.


## Scheduler run-queue lock follow-up (2026-12-20)

- Exact source head: `2fc3036f4aa9399be13534c52cfb2c503fbeac43`.
- Added a dedicated ticket lock around global run-queue link mutations and the queue-visible READY/BLOCKED transitions in enqueue, dequeue, remove, state-change, block, and wake paths. `thread_wake()` now publishes the repaired syscall continuation and queue insertion under the same queue lock, preventing two CPUs from concurrently enqueueing the same blocked thread through that path.
- `thread_terminate_process()` now holds the queue lock only while unlinking process-owned run-queue entries, and releases it before IPC waiter cancellation. This preserves the established lock order (IPC channel lock -> scheduler queue lock) and avoids taking a channel lock while holding the queue lock.
- The lock is deliberately not held across address-space switching, context switching, IPC cancellation, page reclamation, or provider callbacks.
- This is not a complete scheduler/registry/lifetime solution: the global thread registry remains unguarded; process termination still needs a two-phase waiter-detach protocol and object references; dequeue-to-run/current publication and thread stack reclamation still lack cross-CPU ownership guarantees. AP scheduling and thread migration remain disabled. Exact-head CI is required after the implementation phase is complete.


### Scheduler lock source review (2026-12-20)

- Current exact source head: `497696138cf38e2123679ecd8af507cfc4695501`.
- Rechecked all scheduler queue-lock acquire/release sites: eight acquisitions and eight matching releases are present. Public enqueue/dequeue/remove/state/block/wake paths use the lock; the process-termination queue unlink releases it before IPC waiter cancellation.
- The kernel-thread self-test exercises the queue/block/wake APIs, including enqueue rejection rollback. The existing host ticket-lock fixture tests contention and counter wraparound; neither test is a multi-CPU scheduler lifetime test.
- Direct thread-registry traversal and several scheduler state transitions remain outside this lock. A dequeued thread is not yet protected by an explicit CPU-ownership/reference protocol, and stack reclamation still lacks cross-CPU quiescence. These remain hard blockers for AP scheduling.


### Thread-registry source review (2026-12-20)

- Reviewed `kernel/thread.c` at source head `3edfceb29cb09d2b9121f90bd8511522972e0cda`. The registry is still a single global intrusive list; its links are embedded in caller-owned `pros_thread` objects.
- Registry access sites include initialization/insertion (`thread_initialize`), process-live/reapability queries, process termination, process reaping, kernel-thread reaping, and the runnable/blocked/dead observability counters. A lock added only to insertion/removal would leave readers racing with unlink and stack/object teardown.
- The current process-reap path performs a preflight traversal, then unlinks registry nodes and releases stack mappings/pages. A safe cross-CPU design must make the preflight and detach decision atomic with respect to registry membership and thread state, and must not expose a detached object to a concurrent wake, scheduler dequeue, or process teardown.
- `thread_terminate_process` currently unlinks queue entries under `scheduler_queue_lock`, releases that lock, and then cancels IPC waiters and marks thread records dead. This ordering correctly avoids taking an IPC channel lock under the scheduler lock, but it does not yet serialize the state change against a concurrent wake on another CPU. The wake/block/cancel protocol therefore needs a two-phase waiter detach/claim operation, not just a registry mutex.
- `thread_reap_kernel` checks queue membership and current stack use before unlinking and releasing the stack. Those checks are not an atomic cross-CPU proof that no CPU has dequeued or is executing the thread. A registry lock alone cannot establish that proof; explicit per-thread run ownership/reference state and a quiescence handoff are required.
- The registry lock design must document lock order across registry, IPC channel, scheduler queue, stack-slot, paging, and PMM locks. In particular, it must not hold the scheduler queue lock while acquiring an IPC channel lock, and it must not hold a registry lock across a context switch or reclaim a stack while a remote CPU may still use it.
- For these reasons, no superficial registry-lock-only patch is being presented as SMP-safe. The next implementation must introduce an explicit thread lifetime/reference protocol and scheduler ownership states together, then cover all registry readers/writers and add concurrent wake/terminate/reap regression tests. Until that is complete, AP startup, AP scheduling, and process migration remain disabled.

### Scheduler wake nested-lock regression (2026-12-20)

- The QEMU trace for commit `f63b4a9bce69ad19fceb4115a4a3a2e7e71a80cc` emitted scheduler self-test markers `A B C E D F G` and then stopped before `H`.
- The stopped test section was the blocked-kernel-thread wake regression. Source inspection found that `thread_wake()` acquired `scheduler_queue_lock`, then `thread_wake_impl()` called the public `thread_enqueue()`, which attempted to acquire the same non-recursive ticket lock again. This self-deadlocked the BSP.
- Fixed by making `thread_wake_impl()` call the lock-assuming `thread_enqueue_impl()` directly. Added a forward declaration so the internal helper is explicit. The public `thread_enqueue()` remains the lock-taking API for callers that do not already hold the queue lock.
- Corrected the temporary scheduler diagnostic strings to emit real line breaks, preserving readable QEMU serial output.
- This fix addresses the observed BSP boot-test deadlock only. It does not solve registry lifetime, dequeue-to-CPU ownership, concurrent terminate/wake arbitration, remote stack reclamation, page pinning, or TLB shootdown. Re-run QEMU on the new exact head before treating the regression as resolved.


### Exact-head CI validation after scheduler wake deadlock fix (2026-12-20)

- Exact source head: `e94bcbfe424e7f32227f9d8e275e6633b80e58c7`.
- Build and Boot workflow run `50594659790`: PASS. The kernel build, exFAT formatter verification, QEMU ISO boot, reserved LINT0 PM timer scheduler handoff, and native BIOS boot all completed successfully.
- Security Architecture workflow run `50594659361`: PASS for the same exact source head.
- The QEMU ISO boot and LINT0 handoff regressions therefore pass after changing the wake path to use the lock-assuming enqueue helper. This validates the exercised BSP boot paths only; it is not multi-vCPU/AP scheduler validation.
- Temporary per-stage COM1 markers in `thread_kernel_selftest` are being removed now that the failing stage has been isolated. The manager/self-test return-code diagnostics in `kernel/kernel.c` remain useful fail-closed diagnostics.
- PR #790 remains Draft and unmerged. Thread registry synchronization/reference lifetime, CPU run ownership, safe stack reclamation, user-page pinning, remote TLB shootdown, and AP startup remain incomplete.


### Exact-head thread registry and lifetime re-audit (2026-12-20)

- Re-audited `kernel/thread.c`, `kernel/include/thread.h`, `kernel/ipc.c`, and CPU-local ownership at exact source head `02660b47365cc6883b81c8c41ee767c17c8162ae`.
- **Registry synchronization is still absent.** `thread_initialize()` scans and inserts into `thread_registry`; process-live/reapability queries, termination, process/kernel reaping, and runnable/blocked/dead counters traverse or mutate the same intrusive list without a cross-CPU registry guard. Local IRQ masking in the public init/reap wrappers does not serialize AP access.
- **A registry lock alone would be unsafe/incomplete.** `thread_dequeue()` releases the queue lock before returning a raw thread pointer. A different CPU could then terminate/unlink/reap that object while the first CPU is preparing its stack, checking its process, or publishing it as current. The current thread structure has no reference count, lifecycle generation, or scheduler-owner field; it is embedded in caller-owned storage, so the kernel also has no universal ownership rule that permits freeing it after list unlink.
- **Stack reclamation has only local checks.** `thread_reap_process_impl()` and `thread_reap_kernel_impl()` check the executing CPU's current thread, RSP, and TSS RSP0, then release stack mappings/pages. They cannot prove another CPU has not dequeued the thread, is executing on its stack, or holds a saved interrupt/context pointer. A remote CPU may still have stale translations as well. Releasing the stack slot after local checks is therefore not an SMP-safe reclamation proof.
- **Termination/wakeup arbitration is incomplete.** `thread_terminate_process()` first unlinks run-queue entries under `scheduler_queue_lock`, then drops that lock before IPC waiter cancellation and thread-state clearing. This avoids the channel-lock/queue-lock inversion, but a concurrent sender can still race the detached waiter against wake/termination because the waiter has no atomic claimed/detached lifecycle state or retained thread reference.
- **The existing IPC-to-scheduler lock order is explicit:** channel lock -> scheduler queue lock. `ipc_channel_wait()` registers the waiter while holding the channel lock and calls `thread_block()`; send/wake paths call `thread_wake()` while holding that same channel lock. Any future two-phase cancellation protocol must preserve this order and must not acquire a channel lock while holding the scheduler queue lock.
- **The dequeue-to-CPU handoff is a critical gap.** Queue unlink and per-CPU `current_thread` publication are separate operations. Until a thread has a claimed CPU owner/reference that termination and reaping must respect, neither the cooperative nor interrupt scheduler can safely share the global queue across CPUs.
- **No lifetime patch was applied in this checkpoint.** Adding a registry spinlock without reference acquisition, CPU ownership claims, and a two-phase IPC waiter detach would create a false safety boundary and could preserve the same use-after-free/stack-reuse race. The next code change must introduce those mechanisms as one protocol and test it with concurrent dequeue/wake/terminate/reap stress before AP scheduling is considered.
- Exact-head Build/Boot workflow [50596279304](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50596279304) and Security Architecture workflow [50596279424](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50596279424) both passed for `02660b47365cc6883b81c8c41ee767c17c8162ae`. These workflows validate the current BSP build/boot and security checks; they do not exercise multiple active CPUs or prove the lifetime protocol.
- PR #790 remains Draft/open/unmerged. AP startup, AP scheduling, process migration, user-page pinning, active-CPU tracking, and remote TLB shootdown remain disabled/incomplete.


### Registry membership lock implementation checkpoint (2026-12-20)

- Added `thread_registry_lock` in `kernel/thread.c` and serialized registry insertion, process-owned thread termination traversal, process/kernel reap membership mutation, and registry query/counter traversals.
- Reap preflight now uses a lock-assuming helper to avoid recursively acquiring the non-recursive registry ticket lock. Registry lock is released on every early duplicate/stack-allocation failure in thread initialization.
- Lock-order rule recorded in source: registry -> scheduler queue. IPC paths retain channel -> scheduler queue and do not acquire registry lock. The registry lock is not acquired from scheduler queue critical sections.
- `thread_has_runnable()` now takes the scheduler queue lock while traversing run-queue links.
- **This is only registry-list serialization, not thread lifetime safety.** It does not increment references for registry lookups, claim a dequeued thread for a CPU, protect remote current-thread pointers, arbitrate IPC waiter cancellation against concurrent wake with a retained reference, or prove remote stack/TLB quiescence. State fields also have transitions outside the registry lock. AP startup and AP scheduling must remain disabled.
- The reap wrappers currently hold the registry lock through stack validation/release; this is a conservative BSP-only serialization step and must be redesigned into a reference/retire/deferred-reclaim protocol before SMP. Do not infer SMP safety from this lock.
- New source commit: `9e861a8318d242050437a8d5c5cad83e1a415823`; lock-order/style follow-up: `b2a1e33923f94cd49674d0e5ef9e557365add019`.
- No Build/Boot or Security Architecture workflow run is currently associated with `b2a1e33923f94cd49674d0e5ef9e557365add019`. The GitHub connector available in this session exposes workflow reads and reruns of failed jobs, but no workflow-dispatch operation; rerunning a prior successful run would not test this source head. Exact-head CI is therefore pending, not passed.


## Thread lifetime reference checkpoint

The thread object now carries one atomic 64-bit lifetime word. The low 32 bits
count references and bit 63 seals the object against new references. A newly
initialized thread starts with one creator/process-owned reference. External
users must call `thread_reference_get()` only while they already hold a valid
protected path to the object, and must balance it with
`thread_reference_put()`.

IPC waiter slots now acquire a thread reference before publishing the
blocked waiter. Successful wake and explicit waiter cancellation release that
slot's reference after removing it under the channel lock. A failed wake leaves
the waiter and its reference in place for a later retry.

Run-queue admission acquires a queue reference. Dequeue transfers that same
reference to the scheduler candidate rather than dropping it. A successful
selection converts the transferred reference into the per-CPU execution-owner
reference. The outgoing CPU reference is placed in a per-CPU deferred-release
slot and is dropped by cooperative context-switch or interrupt-return assembly
only after RSP has moved to the incoming stack. A thread that exits or is
parked with no successor keeps its CPU reference until the CPU has moved to
its per-CPU bootstrap/incoming stack. Interrupt-return paths retire the prior
owner at the next interrupt entry on the incoming thread's stack; an exiting
kernel thread explicitly switches to its per-CPU bootstrap stack before
dropping its own and any older deferred references. The CPL3 process-exit
trampoline also switches to the per-CPU bootstrap stack before releasing the
terminated syscall thread's deferred CPU reference. Final process/kernel reaping
requires the sole creator reference, atomically seals the object, and then
proceeds with reclamation. The kernel-thread self-test checks queue-reference
transfer and that an outstanding external reference prevents final reap.
A separate pthread host test stresses concurrent reference get/put against
retirement sealing and verifies that sealed objects reject new references;
the native build script runs this test before kernel compilation.

Process reaping retains all registry links until every matching stack release
has been attempted. If a later stack validation fails, already released stacks
remain represented by dead nodes; all still-linked nodes are unsealed so a
retry can finish unlinking without losing registry traversal.

Each CPU has a dedicated bootstrap stack top separate from its currently
selected TSS RSP0. BSP and discovered AP stack metadata are prepared
independently; the thread-exit path switches to the executing CPU's own
bootstrap stack rather than a shared BSP stack.

Address spaces now carry a lock-protected 64-bit active-CPU mask. A CPU sets
its bit before loading the address-space CR3 and clears its old-space bit only
after switching away. Destruction rejects a nonzero active mask. Until remote
TLB shootdown/acknowledgement exists, map/unmap mutations fail closed whenever
another CPU is active in that address space; local mutations invalidate the
calling CPU's translation. This prevents remote stale translations from being
silently accepted, but does not provide concurrent multi-CPU page-table updates.

Usercopy now pins each mapped user page independently under the
address-space ticket lock. A mapping record is maintained for every user
mapping, owned or borrowed, and records its physical page, ownership, and
active pin count. Pin acquisition validates the complete range and every
mapping record before incrementing any count, so a failed range pin cannot
leave partial references. A one-shot range token identifies the exact pages
to release; unpin validates the whole token range before decrementing. Unmap
rejects only a page whose own pin count is nonzero, while unrelated mappings
can still be changed. Destroy rejects while any mapping remains pinned.
Both copy directions release their token on success, fault recovery, and
CPU-lookup failure.

**This is not yet complete SMP lifetime safety.** Queue, CPU execution,
and IPC waiter references, atomic thread state, active-address-space CPU
tracking, and per-page usercopy mapping pins are now present. The usercopy
wrapper still keeps the executing CPU's process/CR3 stable with local IRQs
disabled; AP usercopy execution and full multi-vCPU stress/teardown validation
are not yet enabled. Process state publication is atomic, but the process
registry list and process-object retained-lookup protocol still need
SMP-safe serialization. Remote CPU reschedule/IPI acknowledgement, remote
TLB shootdown, AP startup/online handshake, and multi-vCPU stress validation
remain incomplete. Page-table mutations fail closed when another CPU is
active rather than attempting an unacknowledged remote invalidation. AP
scheduling must remain disabled until the remaining gates are implemented
and validated.


### Exact-head and dependency revalidation (2026-12-21)

- Revalidated PR #790 implementation source at `fe1660b22bc2e0744d8058c3ffe7ccee2518e669`.
- Exact-head Build/Boot workflow [50722989117](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50722989117): PASS. The workflow's build job completed successfully, including its configured ISO QEMU, reserved-LINT0 PM-timer handoff, and native BIOS boot checks.
- Exact-head Security Architecture workflow [50722989137](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50722989137): PASS.
- Dependency PR #789 head `a897883ba1d572de669b8fae650d0d746a621187`: Build/Boot [49245140299](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/49245140299) and Security [49245140295](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/49245140295) both PASS.
- PR #789's base prerequisite PR #787 head `bf6ff07bde1add32e193408e7305a47dfeddb323`: Build/Boot [49244200235](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/49244200235) and Security [49244200208](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/49244200208) both PASS.
- Function-level overlap preflight against open wait-coordinator PRs #785 and #788 found shared paths, but their hunks target different responsibilities: #785's wait-coordinator lifecycle/stress work and #788's wait-registration publication/claim paths; #790's overlapping thread/object changes concern scheduler ownership, thread lifetime, and handle-table lifetime. Treat these as coordinated dependencies, not duplicate patches; re-run the hunk/function audit before rebasing or merging.
- The exact-head checks above are BSP/QEMU and security architecture checks only. They do not validate physical hardware, active AP scheduling, concurrent cross-CPU teardown, remote TLB invalidation, or multi-vCPU stress.
- PR #790 remains Draft and unmerged. Preserve the explicit AP-startup, scheduler ownership, teardown lifetime, multi-vCPU usercopy/teardown validation, remote TLB shootdown/acknowledgement, and AP-startup acceptance gates. Do not enable AP scheduling or merge based solely on these passing workflows.


## Latest source audit and exact-head validation (2026-12-21)

- Audited implementation source HEAD: `a58c91d689e890691b1ef0b8eb65e8ee1b88342f`.
- Hardened address-space residency entry: public `address_space_cpu_enter()` now resolves the executing CPU through `kernel_cpu_current_local()` and rejects a requested logical CPU ID that does not match that caller. The self-test verifies a remote-ID attempt returns `-4` without changing `active_cpu_mask`, then exercises the internal identity-checked helper with simulated CPU records. The matching leave path already enforces the same caller-ID rule.
- The current source now has a process-registry ticket lock covering process-list lookup/register/unregister and retained current/target-process lookup; a thread-registry ticket lock covering registry membership and reap traversal; and a scheduler-queue ticket lock covering queue links and state publication. Queue membership, CPU execution ownership, and IPC waiter registration each carry explicit thread references. These are real synchronization/lifetime boundaries, but they do not make all teardown operations SMP-safe.
- Lock-order rules observed in source: process registry -> thread registry for final unregister checks; thread registry -> scheduler queue for registry/reap/quarantine transitions; IPC channel -> scheduler queue for waiter wake/cancel; paging -> PMM for page-table allocation/reclamation. Do not add reverse acquisition edges. Address-space locking remains a separate lock domain; no remote TLB protocol exists.
- Final process/thread teardown remains BSP-only. The implementation still lacks AP startup/online publication, remote reschedule/IPI acknowledgement, remote TLB shootdown and deferred page reclamation, multi-vCPU usercopy/teardown stress, and physical-hardware validation. Local IRQ masking is not a cross-CPU lock. AP scheduling and migration must remain disabled.
- Exact-head Build/Boot workflow [50728822750](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50728822750): **PASS** on this source head. The build job passed kernel/artifact build, ProsenjitFS block-init diagnosis, exFAT formatter verification, ISO QEMU boot, reserved-LINT0 PM-timer scheduler-handoff QEMU, and Native BIOS QEMU boot. QEMU logs include the address-space deep-isolation self-test, scheduler address-space rollback test, process/thread lifecycle/reap regressions, and CPL3 blocked IPC receive/wake test.
- Exact-head Security Architecture workflow [50728822730](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50728822730): **PASS** on this source head.
- Duplicate-work preflight: PR #790 shares 9 changed paths with #785 and 5 with #788; their wait-coordinator lifecycle/stress and wait-registration publication work remains distinct from #790's scheduler ownership/lifetime changes. PR #794 shares 23 changed paths with #790, including address-space, process, thread, syscall, IPC, and object code. Its independent branch contains overlapping older process/thread teardown and address-space destruction implementations; these must be reconciled against #790's registry locks, reference protocol, active-CPU residency, and locked address-space APIs before either branch is integrated. Do not cherry-pick whole files or merge overlapping lifecycle code without a fresh hunk/function audit.
- These CI results validate the configured host tests and BSP/QEMU boot paths only. They do not validate active AP scheduling, concurrent cross-CPU teardown, remote TLB invalidation, or physical hardware. PR #790 remains Draft and unmerged; its dependency #789 remains Draft and unmerged.


## Per-page usercopy pinning and exact-head validation (2026-12-21)

- Source head: `d2401ea8c438de91a94b7c358f6bd3933a27e210`.
- Replaced the address-space-wide `usercopy_pins` counter with per-user-mapping metadata. Metadata is created for owned and borrowed mappings and records virtual address, physical address, ownership, and a bounded pin count.
- `address_space_usercopy_pin()` now validates the entire user range, confirms every page has matching mapping metadata/PTE translation, checks pin-count overflow, then increments all page counts in a second pass. Failed range acquisition cannot partially pin earlier pages.
- Each copy uses a one-shot `pros_usercopy_pin` token carrying the exact range. Unpin validates the token, all PTE translations, and every page reference before decrementing; successful unpin invalidates the token, so a repeated unpin fails.
- Unmap rejects only the target mapping while its pin count is nonzero. Unrelated pages may be mapped/unmapped during another page's usercopy. Destroy and teardown preflight reject while any mapping remains pinned. Owned physical pages are still freed only when an owned mapping remains attached at destroy; explicit unmap transfers the physical page back to the caller as before.
- Kernel address-space self-test now covers two overlapping tokens on one page, a two-page range, rejection of unmap on pinned pages, successful unmap of unrelated pages, failed multi-page range acquisition without partial pinning, owned mapping unmap/ownership transfer, and repeated-token unpin rejection.
- Usercopy wrappers pass the exact token through both normal and CPU-lookup failure paths. Per-CPU fault-recovery state remains unchanged.
- Exact-head Build/Boot workflow [50730148365](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50730148365): **PASS**. Kernel/artifact build, ProsenjitFS block-init diagnosis, exFAT formatter, ISO QEMU boot, reserved-LINT0 PM-timer scheduler-handoff QEMU, and Native BIOS QEMU all passed. The QEMU serial logs include `address-space deep isolation self-test passed` on the booted kernel.
- Exact-head Security Architecture workflow [50730148335](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50730148335): **PASS**.
- These tests validate the exercised BSP/QEMU paths. They do not enable AP execution or prove multi-vCPU usercopy/teardown stress, remote TLB shootdown, AP startup, or physical-hardware behavior. Keep AP scheduling disabled and PR #790 Draft/unmerged.


## AP online publication guard and exact-head validation (2026-12-21)

- Source head: `a5d60a17e3587c6dc8c97487d56cb7ce66b08630`.
- `pros_cpu_local_validate()` now rejects any non-BSP CPU record marked online unless private GDT/TSS architecture metadata and the page-aligned 4 KiB IDT metadata are present. BSP's existing early-boot exception is preserved because its current descriptor setup predates this registry validation path.
- The regression test temporarily marks an unprepared AP online and verifies both full-registry validation and xAPIC current-CPU lookup fail closed without publishing an output pointer; it then restores the AP to offline and verifies the registry validates again.
- Host test log confirms `cpu_topology_test: PASS`, `cpu_runtime_test: PASS`, and `cpu_local_test: PASS`.
- Exact-head Build/Boot workflow [50730721030](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50730721030): **PASS** — kernel build, ISO QEMU, reserved-LINT0 PM-timer scheduler handoff, and Native BIOS QEMU boot all passed.
- Exact-head Security Architecture workflow [50730721039](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50730721039): **PASS**.
- This guard validates prepared metadata only; it does not prove LGDT/LIDT/LTR/GS-base hardware activation or a completed AP startup handshake. No AP startup, online publication, AP scheduling, or migration is enabled by this change. Keep AP scheduling disabled until the real AP entry/architecture activation path and multi-vCPU acceptance tests exist.


## AP startup implementation preflight (2026-12-21)

This section records a source-level audit before introducing any AP trampoline or startup code. It is deliberately an implementation boundary, not a claim that AP startup is implemented.

### Existing reusable implementation — do not duplicate

- `kernel/apic_hw.c` already implements bounded physical-destination xAPIC ICR delivery in `lapic_send_physical_icr()`, plus `pros_apic_lapic_send_init()` and `pros_apic_lapic_send_startup()`. It waits for ICR delivery-status to clear, checks ICR readback, rejects destination APIC IDs at or above 255, and requires IF=0. The public contract explicitly leaves architectural INIT delay and the second SIPI timing to the caller.
- `kernel/cpu_runtime.c` already owns the lifecycle transitions `DISCOVERED -> STARTING -> ONLINE/FAILED` and `ONLINE -> STOPPING -> OFFLINE`. Reuse these APIs; do not add a second AP lifecycle state machine.
- `kernel/cpu_arch.c` already prepares and validates private per-CPU GDT/TSS images and stack metadata. `kernel/kernel.c` prepares separate AP kernel/IST/bootstrap stack sets and immutable IDT metadata while APs remain offline.
- `boot/entry.asm` already exports `cpu_load_private_gdt_tss()`, which loads a caller-provided GDTR, reloads CS/data selectors, executes LTR, and verifies TR. `kernel/idt.asm` already exports `idt_load()`. These are activation primitives, not an AP startup entry.
- The current BSP identity accessor uses the mapped xAPIC ID register plus the validated CPU-local registry. There is no current GS_BASE/SWAPGS per-CPU identity path, and no AP code may assume one exists.

### Boot and low-memory facts

- Native stage 2 is assembled with `ORG 0x8000` and padded to exactly 12 KiB, occupying `0x8000..0xAFFF`. It uses a real-mode stack at `0x7C00` and later sets its protected-mode stack to `0x9C00` after disk loading is complete.
- The boot handoff occupies `0x6000` for 944 bytes; the E820 collection buffer begins at `0x5000`; the disk bounce buffer is `0x10000..0x17FFF`; the kernel is loaded at 1 MiB. These ranges must remain disjoint from any SIPI page and startup mailbox.
- Native stage 2 currently emits the firmware E820 map and reserves the boot handoff range in that map. The kernel PMM separately reserves all physical memory below 1 MiB, but that allocator reservation is **not** a proof that an arbitrary low page is safe for a trampoline: firmware/boot ownership and the boot-protocol map still need an explicit, validated reservation.
- The native kernel linker starts at 1 MiB. The BSP entry creates an identity map for the first 1 GiB using 2 MiB pages and loads CR3 before entering long mode. Any AP long-mode transition must use a validated shared CR3 and must not assume that an arbitrary higher-half address is mapped.
- No AP trampoline section, low-memory copy/relocation contract, AP mailbox, AP assembly entry, or INIT/SIPI caller currently exists in the audited boot/assembly files.

### Required implementation order and fail-closed rules

1. Define a single page-aligned SIPI trampoline physical page and mailbox ABI. Validate the full page against the E820 map and every boot-owned range; explicitly reserve it in the handoff map before PMM initialization. Do not hardcode a candidate address merely because it lies below 1 MiB.
2. Build the trampoline as position-independent real-mode code with explicit 16-bit, 32-bit and 64-bit transition stages. The 64-bit transition must validate CPU long-mode/PAE/NX feature requirements and consume a BSP-published CR3/entry/mailbox snapshot with bounded, aligned, nonzero values.
3. Start one AP at a time initially. Use the existing bounded ICR helpers, a documented architectural INIT/deassert/SIPI timing implementation, a second SIPI only when required by the selected startup protocol, and a bounded AP acknowledgement timeout. A timeout must leave the CPU offline/failed and must not reuse its stack or mailbox until the AP is known not to be executing it.
4. The AP must read its hardware APIC ID and match exactly one discovered offline registry entry before using that CPU's private stack or descriptor state. It must then switch to its private bootstrap stack, activate the already prepared GDT/TSS and IDT, initialize and verify its local APIC state, and validate all local metadata while still unpublished.
5. Publish `PROS_CPU_ONLINE` and the CPU-local `online` flag only after the AP has completed architecture activation and the BSP has observed an explicit ready acknowledgement. Keep AP scheduling, migration, process/thread teardown, and shared address-space mutation disabled until remote reschedule/IPI acknowledgement, remote TLB shootdown/deferred reclamation, cross-CPU object lifetime, and multi-vCPU stress gates are complete.
6. Add host tests for trampoline/mailbox encoding and malformed inputs, plus QEMU tests with 2+ vCPUs that assert per-AP identity, distinct stack/TSS/IDT state, successful and timed-out startup, duplicate/unknown APIC-ID rejection, and no online publication on any partial failure. Run both ISO and Native BIOS paths on the exact final head.

### Audit outcome

The existing code provides reusable ICR send routines, CPU lifecycle state, per-CPU stack/GDT/TSS metadata preparation, a private GDT/TSS activation primitive, and an IDT load primitive. It does **not** provide the low-memory reservation contract, AP trampoline, protected/long-mode AP entry, AP mailbox/handshake, AP-local activation sequence, or multi-vCPU acceptance tests. The next code change must begin with the boot-protocol/E820 reservation contract and a tested trampoline ABI; it must not duplicate the existing lifecycle or architecture-preparation modules. AP startup remains disabled.


### Additional activation and identity detail

- `kernel/kernel.c::idt_init()` already allocates a separate 4 KiB, page-aligned IDT image for every logical CPU slot, copies the validated BSP gate template into each image, and verifies the images are identical. `pros_cpu_idt_get_pointer()` returns a bounded per-slot LIDT operand. This is an existing private-IDT image implementation and must be reused rather than replaced.
- `kernel_cpu_install_current_arch()` deliberately accepts only the online BSP and currently performs the GDT/TSS activation for that CPU only. Its BSP-only check must not be weakened to enable APs; a separate AP entry/activation routine must validate the AP's own registry slot and private state.
- `pros_cpu_local_current_xapic()` requires the matched registry record to have `online == 1`. Therefore an AP still in STARTING cannot use the normal current-CPU accessor to discover itself. The trampoline/early AP path must use a separate bounded offline lookup by observed APIC ID, then switch to its assigned private stack before any path that requires an online CPU record. Only after all local setup and BSP acknowledgement may online publication make the normal accessor succeed.
- The existing AP private IDT images contain the same handler addresses and selector layout as the BSP image; their IST stack selection becomes CPU-private only after the AP has loaded its own TSS and IDT. Loading the IDT before the matching private TSS/IST setup is not an acceptable publication sequence.


## SIPI low-memory allocation follow-up (2026-12-21)

Source audit at branch head `5726a44a13826ef3c55a7578df173cb2985eb162`:

- Native stage 1 loads stage 2 at physical `0x8000`; stage 2 declares `ORG 0x8000` and is bounded by `STAGE2_MAX_SECTORS=24`. Its live footprint therefore occupies the low-memory region beginning at 0x8000; do not place a trampoline there.
- Stage 2 uses the E820 scratch buffer at `0x5000`, the 944-byte Boot Protocol v1 handoff at `0x6000`, and the bootstrap stack below `0x7C00`. The BIOS disk bounce buffer is `[0x10000,0x18000)`. These are live boot allocations and must not be reused by an AP trampoline/mailbox.
- The native stage-2 loader validates the bounce buffer and kernel destination against enabled E820 type-1 ranges. Its handoff builder normalizes disabled/non-usable records to reserved and preserves/splits the record covering the handoff allocation.
- `physical_memory_init_from_boot_v1()` admits only explicitly usable E820 records, then unconditionally reserves `[0,0x100000)`, the kernel image, handoff, modules, and ACPI/framebuffer allocations. Therefore a low-memory trampoline page is not currently allocated by PMM, but that broad PMM reservation is **not** proof that a chosen page is safe to overwrite: firmware/EBDA/VGA/ROM ownership and active boot allocations still need to be respected.
- The boot-v1 header has 24 reserved bytes, but the current ABI/parser contract and native handoff builder do not define a trampoline allocation field. Do not silently repurpose reserved bytes or introduce a second ad-hoc mailbox format.
- The Multiboot2 path is a separate boot contract. A native-BIOS-only low-memory placement must not be assumed to exist in the Multiboot2 path; AP startup needs an explicit shared reservation/handoff contract or a separately validated allocator for each boot path.
- `kernel_cpu_install_current_arch()` is explicitly BSP-only, while `idt_init()` already prepares the per-CPU IDT images. AP setup must use the existing prepared objects and add an AP-specific activation path only after the assembly ABI, CPU identity discovery, and failure rollback are specified.

**Decision:** no trampoline bytes or mailbox have been added in this checkpoint. Before implementation, define a boot-protocol-compatible low-memory reservation contract that is validated against E820 and excludes all live boot/firmware ranges for both native BIOS and Multiboot2. Then add a host-testable range-selection/overlap validator and a QEMU test that proves the chosen page is reserved and not aliased by stage 1, stage 2, boot info, stack, EBDA, VGA/ROM, or the BIOS bounce buffer. Only after those pass should the real-mode trampoline be introduced. AP startup and AP online publication remain disabled.


## Common SIPI-page selection design preflight (2026-12-21)

The second boot-path audit confirms two distinct memory-map inputs but one useful invariant:

- Native BIOS passes a validated Boot Protocol v1 map; the parser rejects nonzero reserved header bytes and the PMM marks only type-1 entries available.
- Multiboot2 passes its mmap tag; the PMM likewise marks only type-1 entries available.
- Both PMM initializers reserve the complete physical range below 1 MiB before exposing pages to allocation. Therefore, a selected low-memory page can remain allocator-reserved without introducing a new PMM reservation ABI field.
- That allocator invariant does **not** authorize writing to arbitrary low memory. The selected page must independently be wholly covered by usable firmware memory and outside EBDA, VGA/ROM, and all live boot storage.

Proposed fail-closed common selection contract (not implemented yet):

1. Obtain the firmware memory map from the active boot protocol (native Boot v1 or Multiboot2 mmap tag) and validate the complete map before selection.
2. Read the conventional-memory/EBDA boundary from the BIOS Data Area; reject malformed or implausible boundaries rather than guessing.
3. Search page-aligned candidates only in the conventional-RAM window above the known stage-2/stack/handoff buffers and below both EBDA and the VGA aperture. Require a full 4 KiB page to be covered by a type-1 E820/Multiboot memory-map entry.
4. Explicitly reject overlap with known boot ranges, the kernel image, handoff allocation, and any ACPI/firmware copy. Never treat a generic PMM low-memory reservation as proof of writability.
5. Reserve the selected page in a boot-only result before any allocator user can acquire it; if no candidate passes every check, disable AP startup and continue BSP-only.
6. Add host tests for malformed/overflowing maps, gaps, adjacent-but-not-covering entries, EBDA boundary edge cases, reserved overlays, and no-candidate behavior. Add QEMU tests for both native BIOS and Multiboot2 paths that verify the selected page is reserved and the AP trampoline bytes do not overlap boot/firmware data.

This design deliberately avoids changing Boot Protocol v1 reserved bytes or creating a second handoff format. The first implementation step should be a pure host-testable candidate selector shared by both boot-map adapters; do not add trampoline assembly until that selector and both boot-path tests pass.


## SIPI page selector implementation slice (2026-12-21)

- Added a pure, host-testable selector in `kernel/ap_trampoline_page.c` with its contract in `kernel/include/ap_trampoline_page.h`.
- It validates sorted/non-overlapping firmware map entries, rejects zero-length and overflowing ranges, requires a complete 4-KiB candidate to fit inside one usable entry, skips caller-supplied boot/firmware reservations, enforces an exclusive conventional-memory upper bound, and leaves output unchanged on failure.
- Added adversarial host tests for adjacent-but-not-covering entries, gaps, reserved overlays, EBDA-boundary clipping, malformed maps, integer overflow, and invalid bounds. The test is wired into `scripts/build.sh`; the kernel translation unit is also compiled and linked into the kernel build.
- This is only the pure selector primitive. It does **not** read/validate the BDA EBDA pointer, construct either boot protocol's reservation list, reserve the chosen page in PMM, install a mailbox, or write trampoline bytes. AP startup remains disabled. Next step is to implement and test both boot-map adapters and their explicit exclusion lists before any trampoline assembly.


### BDA/EBDA boundary decoder follow-up

- Added `pros_ap_conventional_end_from_bda()` to validate the BDA conventional-memory size and EBDA segment, then select the lower exclusive boundary. Invalid/zero/out-of-range firmware values fail closed and preserve the output.
- Host tests cover a normal 639-KiB/EBDA pair, a smaller conventional-memory limit, and malformed EBDA/conventional-memory values.
- The kernel still does not read BDA memory or invoke this helper during boot. Boot adapters, reservation-list construction, and PMM reservation remain the next implementation gates; AP startup is not enabled.


### Boot-protocol SIPI page adapters and early selection (2026-12-21)

- Added separate fail-closed adapters for validated Boot Protocol v1 views and raw Multiboot2 information blocks. Both translate only firmware-usable memory records and reject malformed ordering, overlaps, truncated tags, unsupported mmap entry versions, malformed modules, and malformed framebuffer ranges.
- Both adapters exclude the shared low-memory boot scratch regions, kernel image, handoff/info block, modules, copied ACPI data (Boot v1), and framebuffer allocations. The selector begins after the native BIOS bounce buffer and stops at the lower of the validated BDA conventional-memory limit and EBDA segment.
- Kernel early boot now attempts selection on the active boot path after PMM initialization. The existing PMM policy already reserves the complete first MiB on both Boot v1 and Multiboot2 paths; the kernel verifies the selected address remains below 1 MiB and reports the candidate. If firmware metadata is absent or malformed, AP startup remains disabled without failing BSP boot.
- Added host fixtures covering Boot v1 module exclusion, Multiboot2 mmap/module/framebuffer parsing, malformed/truncated Multiboot2 input, and output preservation on failure.
- **Still not implemented:** copying/writing trampoline bytes, a mailbox/parameter ABI, AP INIT/SIPI startup, AP architectural-state activation, or online publication. A selected page is only a validated reserved candidate; it is not evidence that AP startup works. Multi-vCPU scheduling, migration, shootdown/acknowledgement, and concurrent teardown gates remain closed.


### Exact-head validation checkpoint — 2026-12-21

- Exact PR #790 head validated: `b1334e0db3a456f89d3c40de7879fc948b9efbbb`.
- Build/Boot workflow [50735614553](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50735614553): **PASS**. Kernel build, host regression suite (including the SIPI-page adapter fixtures), ISO QEMU boot, reserved-LINT0 PM-timer scheduler-handoff QEMU, and Native BIOS QEMU all completed successfully.
- Security Architecture workflow [50735614494](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50735614494): **PASS**.
- Native BIOS QEMU log confirms the selector found candidate `0x18000`; both boot paths keep all memory below 1 MiB reserved by the existing PMM policy. This validates candidate selection and boot compatibility only, not trampoline execution.
- Dependency PR #789 exact head `a897883ba1d572de669b8fae650d0d746a621187` has Build/Boot [49245140299](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/49245140299) and Security Architecture [49245140295](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/49245140295) **PASS**; PR #789 remains Draft/Open/Unmerged.
- Overlapping PR #794 exact head `4e8b862077462f4f5b2c1988858c6e7580ce6b60` has Build/Boot [50517197582](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50517197582) and Security Architecture [50517197587](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50517197587) **PASS**. This does not authorize merging its overlapping lifecycle/address-space changes; a fresh function/hunk reconciliation is still required.
- **Remaining AP-startup gates:** no trampoline bytes are copied/executed; no mailbox ABI exists; no INIT/SIPI is sent; AP GDT/TSS/IDT/GS state is not activated; APs remain offline. Remote TLB shootdown/acknowledgement, cross-CPU lifetime and scheduler ownership, multi-vCPU stress, and physical-hardware validation are still outstanding. Keep AP scheduling and migration disabled, and keep PR #790 Draft/unmerged.


## AP startup mailbox ABI and handshake validator (2026-12-21)

- Added `kernel/include/ap_startup.h` and `kernel/ap_startup.c` as the single versioned C contract for the future SIPI trampoline. The fixed 128-byte, 64-byte-aligned mailbox is at offset `0xC00` in the selected 4-KiB SIPI page; therefore a future trampoline image is limited to `0xC00` bytes unless a later ABI version changes the layout.
- Compile-time assertions pin the mailbox size and assembly-facing offsets (`state=16`, `cr3=40`, `gdt_base=64`, `idt_base=80`). The ABI carries target APIC/logical IDs, generation, CR3, entry, stack, private GDT/TSS and IDT operands.
- The validator reuses the existing `pros_cpu_runtime` state machine and accepts only a non-BSP, discovered xAPIC topology entry already in `PROS_CPU_STARTING`, with an exact APIC-ID/logical-ID match. It rejects x2APIC targets while the active backend is xAPIC-only.
- All non-CR3 addresses are constrained to the currently validated kernel identity map `[1 MiB, 1 GiB)`; CR3 must be a nonzero, page-aligned architectural physical address. GDT/TSS and IDT limits/selectors are checked against the existing per-CPU architecture layout.
- Added atomic compare-exchange handshake edges only: `PREPARED -> ENTERED -> READY`, with `PREPARED/ENTERED -> FAILED` allowed. Invalid edges and stale expected states fail closed.
- Host tests cover layout, mailbox placement, malformed/reserved fields, alignment, address boundaries, topology mismatch, BSP/x2APIC rejection, lifecycle-state gating, and valid/invalid atomic state transitions.
- Exact PR source head: `ae4124276dbeb47204d205da55e09ac843206b26`. Build/Boot workflow [50737743351](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50737743351) **PASS**; its PR merge-checkout verification passed, kernel build/host tests passed, and ISO QEMU boot passed. Security Architecture workflow [50737743379](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50737743379) **PASS**. Native BIOS and reserved-LINT0 QEMU steps were not selected on this latest path-filtered run; do not describe them as rerun on this exact source head.
- **Still not implemented:** trampoline assembly/image, copying bytes into the selected low page, BSP mailbox publication in the live boot path, INIT/deassert/SIPI timing, AP real/protected/long-mode entry, AP identity/stack/descriptor activation, timeout-safe AP quiescence, or online publication. This validator is not called by the live boot path yet. APs remain offline; AP scheduling, migration, and cross-CPU teardown remain gated.


### ATA PIO preemption hardening discovered during native-BIOS regression (2026-12-21)

- The native-BIOS QEMU run exposed an intermittent ProsenjitFS persistence-write `EIO` at the first journal transaction. The failure occurred with the ATA task-file lock observed clear after error; the fail-fast lock path could return `EIO` if the single-CPU scheduler switched threads while one thread owned the synchronous PIO task file.
- Added save/disable/restore of the caller's interrupt state around ATA read, write, flush, and trace-lock critical sections. This prevents same-CPU scheduler preemption while the shared ATA task file is owned and preserves the caller's original IF state on both lock success and failure.
- The atomic lock still rejects concurrent access from another CPU. **This is not an SMP device lock**; before AP scheduling, replace it with an SMP-safe waitable/serialized lock. Local IRQ exclusion must not be treated as SMP mutual exclusion.
- After the change, exact source head `092843f23fd322c6d6f802b6f9bbaef3e50b74fe` Build/Boot [50739293791](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50739293791) **PASS**, including kernel build, host tests, ISO QEMU, reserved-LINT0 scheduler-handoff QEMU, and Native BIOS QEMU. The Native BIOS log again reached the ATA PIO -> MBR -> ProsenjitFS persistent-mount milestone. Security Architecture [50739293761](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50739293761) **PASS**.


## Standalone xAPIC SIPI trampoline artifact (2026-12-21)

- Added `boot/ap_trampoline.asm`, a position-independent flat-binary trampoline source. It starts from the SIPI-provided CS vector, derives the selected page base, validates the assembly-consumed mailbox header/target identity, checks APIC/long-mode/NX support, rejects x2APIC mode, and contains the real-mode -> protected-mode -> long-mode transition path.
- The trampoline consumes the same v1 mailbox at page offset `0xC00`; the build now assembles it as a flat binary and rejects an empty image or any image larger than `0xC00` bytes. The mailbox remains 128 bytes and the trampoline's 32-bit transition bridge requires CR3 below 4 GiB; the C validator and host tests enforce the same limit.
- The long-mode handoff ABI is RDI=mailbox pointer, RSI=observed xAPIC ID, RDX=logical CPU ID. The trampoline leaves IF disabled and halts if its initial checks fail.
- Exact source head `6fd7832457af98cf6f688fe82f9f66ab5ef43eb4`: Build/Boot [50740384853](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50740384853) **PASS**; Security Architecture [50740384893](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50740384893) **PASS**. The build assembled the binary and enforced its size budget; kernel build, host tests, ISO QEMU, reserved-LINT0 scheduler handoff, and Native BIOS QEMU all passed.
- **Not yet integrated or executed:** the binary is not linked into the kernel, copied to the selected SIPI page, or invoked by BSP boot code. No mailbox is populated in live boot; no INIT/deassert/SIPI is sent; no AP enters this code; no AP GDT/TSS/IDT activation or online publication exists. The C long-mode entry target is still to be implemented and validated. Keep AP startup and AP scheduling disabled.


## First-stage AP descriptor activation entry (2026-12-21)

- Added `kernel_ap_entry()` as the C target consumed by the standalone trampoline ABI (RDI=mailbox, RSI=observed xAPIC ID, RDX=logical ID).
- Entry validates the complete prepared mailbox against the immutable topology, offline CPU-local record, private per-CPU GDT/TSS/IDT metadata, expected entry address, STARTING lifecycle state, and the current AP's xAPIC ID register.
- It performs the atomic `PREPARED -> ENTERED` handshake, loads only that AP's private GDT/TSS and IDT, verifies GDTR/IDTR/TR readback plus the software GDT/TSS image, then initializes that AP's local APIC with all LVT sources masked and the spurious/error vectors installed.
- Only after those checks does it publish mailbox `ENTERED -> READY`. It does **not** publish the CPU online, mark runtime ONLINE, enable IF, start a scheduler, or return to normal work. The trampoline's post-call path halts the AP. Any failure attempts a fail-closed mailbox FAILED transition and STARTING->FAILED lifecycle transition.
- The C entry is currently an uninvoked target: no BSP mailbox preparation/publication or INIT/SIPI send path calls it. It has not yet been executed on a secondary vCPU. Its privileged GDT/TSS/IDT and local-APIC operations therefore remain unvalidated on real AP hardware/QEMU.
- This stage does not address cross-CPU scheduler/lifetime ownership, remote TLB shootdown, interrupt routing/affinity, AP stop/quiescence, or multi-vCPU stress. AP online publication, interrupts, scheduling and migration remain disabled.

- The AP entry reads and decodes the executing AP's own LAPIC ID and version registers; it does not reuse the BSP's maximum-LVT value when configuring the AP-local controller.


## Per-thread FS/GS state and privilege-entry safety gate (2026-12-21)

A fresh audit of PR #790 head `e8a4fb1654d0ebbbfa93805e24be953c6be4e405` confirms that the first per-thread user segment-state storage layer is now present. It is deliberately not connected to architectural MSRs.

### Current implementation facts

- `struct pros_thread.user_segments` stores independent FS_BASE and user GS_BASE values immediately after `context`. Static assertions preserve the assembly-consumed saved-RSP offset (88) and pin the new field offset (112).
- Thread initialization zeroes both bases. Process-thread and kernel-thread reap paths clear them before the object is released.
- `pros_user_segment_state_set()` validates both values before mutation and rejects addresses above the lower-half canonical user maximum. Host regression tests cover boundaries, null input, and unchanged-on-failure behavior.
- The assembly cooperative context switch still saves/restores only the callee-saved register set and RSP. The primary interrupt scheduler saves a separate `pros_interrupt_frame` and selects the next thread by returning a different IRETQ frame. Neither path currently saves or restores FS_BASE or GS_BASE.
- `kernel/idt.asm` has distinct INT 0x80, legacy timer, LAPIC timer, NMI, exception, and generic LAPIC paths. The syscall and timer paths can return to CPL3; the generic exception path also returns with IRETQ. The dedicated NMI path uses IST1 and currently does not depend on GS.
- The BSP boot path initializes GDT/TSS and enters CPL3 through `enter_user_mode`; neither BSP nor AP architecture setup writes IA32_GS_BASE or IA32_KERNEL_GS_BASE. Existing safe WRMSR helpers are scoped to IA32_APIC_BASE only.
- CPU-local access currently uses the validated LAPIC identity path. `pros_cpu_arch_prepare()` explicitly does not load GS_BASE.
- The user-segment validator is storage validation, not a complete architectural canonical-address check for arbitrary future LA57 systems; its current maximum is intentionally the lower 48-bit user range used by this kernel's present address-space contract.

### Additional runtime constraints confirmed by source

- The current first CPL3 handoff in `boot/entry.asm:enter_user_mode` deliberately clears RFLAGS.IF. This is a single controlled user-mode test path, not a general preemptible userspace scheduler.
- Both legacy timer and LAPIC timer assembly paths explicitly refuse to schedule when the interrupted CS has CPL3. The LAPIC timer comment still marks CPL3 preemption as gated; the legacy path has the same guard. Therefore a two-user-thread FS/GS context-switch test cannot honestly be claimed against the current runtime.
- The current syscall path has an explicit RSP0/five-word IRET-tail validator, but `isr128` only saves GPRs and passes the hardware frame to C; it has no segment-base capture/restore contract.
- The NMI vector is a dedicated IST1 entry and intentionally does not share the generic exception dispatcher. Any future GS-aware entry refactor must preserve this special NMI behavior and cannot assume ordinary interrupt nesting semantics.
- Per-thread `user_segments` is initialized and cleared on reap, but no current scheduler publication point installs it. The storage API must remain inert until both cooperative and interrupt-frame switch paths have a single audited ownership protocol.

### PR #794 overlap reconciliation

Fresh comparison against PR #794 head `4e8b862077462f4f5b2c1988858c6e7580ce6b60` confirms same-file overlap in `kernel/thread.c`, `kernel/include/thread.h`, `kernel/context_switch.asm`, and `kernel/idt.asm`. The inspected PR #794 hunks change the saved-RSP operand from 80 to 88, expand the IRETQ frame contract, add CPL3 thread launch and quarantine/IPC ownership logic, and adjust PIC EOI handling. They do not add FS_BASE/GS_BASE state, WRMSR, SWAPGS, or a GS entry convention. Therefore no whole-file cherry-pick or merge is safe; future integration must reconcile the exact current function/hunk versions, especially the changed IRETQ tail and thread layout.

### Required coherent ABI before privileged segment switching

1. Specify the kernel/user GS convention: kernel execution uses GS_BASE for the current CPU-local pointer; CPL3 execution uses the thread's user GS_BASE, while KERNEL_GS_BASE retains the kernel pointer. No user return may expose the kernel pointer.
2. Define FS_BASE and user GS_BASE ownership across both cooperative stack switches and interrupt-frame scheduler switches. The selected thread's segment state must be installed before its first user instruction/IRETQ; outgoing user state must be captured before it is lost or modified.
3. Define a common, frame-layout-aware privilege-entry/exit contract for INT 0x80, legacy IRQ, LAPIC IRQ, exceptions, and alternate exit/trampoline paths. Kernel-origin entries must not SWAPGS; user-origin entries must do so exactly once, with the inverse transition before IRETQ.
4. Design paranoid NMI/MCE handling around the SWAPGS transition window. NMI cannot assume GS ownership solely from CPL or from an ordinary entry stub's state.
5. Preserve LAPIC-based CPU identity until the entire GS contract and every entry/return path are active and tested. Do not add an isolated BSP/AP GS write or a standalone SWAPGS instruction.
6. Add tests for two user threads with distinct FS/GS values, first CPL3 entry, syscall return, user-origin and kernel-origin timer/exception paths, nested interrupts, NMI immediately before/after each SWAPGS boundary, and proof that user mode never reads the kernel CPU-local pointer. Keep all APs offline on any failure.

### Decision

The storage layer is validated, but no architectural FS/GS switching is implemented. Do not add WRMSR/SWAPGS or enable AP interrupts, online publication, scheduling, or migration until the complete scheduler and privilege-entry ABI is implemented as one coherent, regression-tested change.


## CPL3 interrupt-frame scheduler gate refresh (2026-12-21)

- Audited source branch head `7fb3533f6b276e52314c3e4aa0ef9dcc91d1c335`; Build/Boot workflow [50777583355](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50777583355) **PASS** and Security Architecture [50777583019](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50777583019) **PASS**.
- The current interrupt scheduler already captures an outgoing interrupt frame into thread-owned storage through `thread_capture_interrupt_frame()`, validates candidate frames, and selects a saved frame for IRETQ. Existing QEMU checks cover CPL3 blocked-IPC receive/wake/IRET, syscall RSP0/five-word frame validation, synthetic scheduler-frame retirement, and kernel interrupt-frame save/restore.
- This is not equivalent to enabling CPL3 timer preemption: both timer stubs still explicitly reject a CPL3-origin frame before calling `thread_schedule_interrupt()`. The controlled user-mode entry also clears IF. The runtime test suite therefore does not demonstrate timer-driven switching between two live CPL3 threads.
- The saved-frame model currently distinguishes kernel and user frame kinds. The assembly timer stubs build a normalized register/vector/error prefix and branch based on the hardware CS slot. Before removing the CPL3 guard, add an exact ABI test for the saved frame's complete IRETQ tail (including same-CPL and CPL3 cases), stack bounds/ownership, and the selected frame's lifetime while another thread runs.
- The current PR #794 patch changes the shared IRETQ tail contract and timer restore sequence in `kernel/idt.asm` / `kernel/include/thread.h`; it also changes the context RSP offset. PR #790 has a later per-thread segment-state field while preserving the assembly RSP offset at 88. Reconcile these exact hunks before integration; do not copy whole files or infer compatibility from overlapping filenames alone.
- Next implementation gate: add isolated tests for user-frame capture, validation, preservation, and selection without enabling CPL3 timer preemption; then prove user-origin timer preemption end-to-end under QEMU with at least two user threads and independent stacks/address spaces. Only after those tests pass may the CPL3 timer guard be reconsidered. FS/GS MSR switching and SWAPGS remain a separate later gate.
- The successful Build/Boot run includes the CPL3 IPC runtime test, scheduler frame tests, reserved-LINT0 PM-timer handoff, AP startup test step, and Native BIOS boot. These results validate only the assertions emitted by those tests; they do not override the explicit CPL3 timer-preemption guard or establish SMP scheduler safety. AP online publication, AP scheduling, and migration remain disabled.


## Saved USER IRET continuation selection verification — 2026-12-21

- Exact implementation head `7d84753c1f0f7d3d486bb24d81b26da7f40708e1` passed Build/Boot [50814349442](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50814349442) and Security Architecture [50814349161](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50814349161). The Build/Boot job completed the host regression suite, ISO QEMU, reserved-LINT0 PM-timer scheduler handoff, four-vCPU AP C-entry READY test, and Native BIOS QEMU.
- The integrated early-IPC-wake QEMU regression now verifies the full saved USER continuation lifecycle: the user frame is copied into the owning thread's stable storage; a cooperative scheduler call does not consume it or its queue ownership; a later interrupt-scheduler call selects that exact saved USER frame for IRETQ and marks the receiver RUNNING. The worker's synthetic KERNEL frame is retired separately.
- This proves saved USER-frame preservation and selection under the controlled kernel test harness. It does **not** prove preemption between two concurrently executing CPL3 threads: the live user entry still clears IF, and both legacy PIC and LAPIC timer assembly paths explicitly skip scheduling for CPL3-origin frames.
- Keep both CPL3 timer guards. The next runtime gate is a real two-user-thread launch/return path with independent stacks and a QEMU timer-preemption test. Before enabling it, reconcile FS/GS ownership and the complete privilege-entry/exit ABI, including syscall, both timer paths, exceptions and NMI transition safety. PR #794 still overlaps the same thread/IRET/assembly files and requires fresh hunk-level reconciliation.
- APs remain offline for normal production boot; the four-vCPU AP C-entry test is isolated test-only coverage. No AP scheduling, migration, remote TLB shootdown or cross-CPU reclamation is established by this run.


## PR #794 first-user-thread launch-path reconciliation — 2026-12-21

- Freshly inspected PR #794 head `4e8b862077462f4f5b2c1988858c6e7580ce6b60` at source level, not just by changed-file overlap. It contains `thread_init_user()`, which consumes one-shot executable authorization, validates the executable entry and user stack mappings, allocates an owned kernel stack, and seeds a thread-owned CPL3 IRETQ frame. It also contains `thread_prepare_user_handoff()`, which transfers the initial boot worker to the first user thread and publishes its TSS.RSP0/current-thread/process state with interrupts disabled.
- This is a real first-user-thread launch/handoff foundation, so PR #790 should not independently recreate that feature. However, the inspected PR #794 path still exercises one initial user thread and a blocked-IPC wake/return test; it does not establish two independently running CPL3 threads with timer-driven preemption.
- The inspected PR #794 `kernel/idt.asm` and `boot/entry.asm` contain no `SWAPGS`, `IA32_GS_BASE`, or `IA32_KERNEL_GS_BASE` setup. Its first-user-thread handoff therefore does not close the per-CPU GS ownership or NMI transition-safety gate.
- PR #790's per-thread `user_segments` remains inert storage/validation only. The branch's CPU-local structure still explicitly states that no GS-base MSR is touched. Do not add an isolated WRMSR/SWAPGS instruction or remove either CPL3 timer guard.
- Integration remains blocked on a fresh function/hunk-level reconciliation of PR #794's `thread_init_user()`, `thread_prepare_user_handoff()`, scheduler/queue ownership, thread structure, and all shared interrupt/context-switch assembly against the exact current PR #790 head. No files were cherry-picked or merged.
- Next safe implementation target is the missing architectural ABI design and tests around CPU-local GS ownership, not a duplicate first-thread launcher. A coherent implementation must cover cooperative and interrupt switches, syscall/exception/legacy timer/LAPIC timer entry and return, and paranoid NMI/MCE handling before a two-user-thread timer-preemption QEMU test can be enabled.
- PR #790 exact current head at audit time: `fba160bc4b395ea0bf3d4f62eadb26ced45b0103`. Build/Boot [50816304354](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50816304354) **PASS**; Security Architecture [50816304363](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50816304363) **PASS**. These validate the exact PR head before this documentation-only follow-up.
- PR #790 remains Draft/Open/unmerged; its base dependency chain and broader SMP acceptance gates remain outstanding.

## PR #794 live CPL3 scheduler-test scope recheck — 2026-12-21

- Rechecked exact PR #794 head `4e8b862077462f4f5b2c1988858c6e7580ce6b60` against its current source and workflow assertions. The QEMU marker `TSS RSP0 follows live CPL3 interrupt scheduler switches passed` is emitted by `user_mode_test_complete()` after the blocked CPL3 IPC receive is resumed. The sender is the kernel worker; the scheduler switch is driven by the CPL3 `INT 0x80` blocking/wakeup path.
- The same PR #794 `kernel/idt.asm` still contains the explicit CPL3-origin timer guard (`test qword [rbx + 144], 3` followed by the no-switch branch) in the legacy PIC timer handler. Therefore that marker must not be interpreted as proof of timer-IRQ preemption between user threads. The source-level gate remains closed.
- PR #794 `thread_schedule_interrupt()` and the five-qword IRETQ frame path do provide useful first-user-thread plus blocked-IPC continuation coverage. They do not establish two independently executing CPL3 threads, LAPIC timer preemption, or FS/GS architectural state switching. No `SWAPGS`, `IA32_GS_BASE`, or `IA32_KERNEL_GS_BASE` setup was found in its inspected entry/interrupt paths.
- PR #790 exact head `3ea4195d8b637d06cf569b3d64552fe2bb7ed49f`: Build/Boot [50817781254](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50817781254) **PASS** (including Native BIOS QEMU and the test-only AP startup step); Security Architecture [50817781305](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50817781305) **PASS**. This validates PR #790's own exact head, not PR #794's timer-preemption claim.
- Keep the CPL3 timer guards. Before any guard is removed, add a test whose evidence specifically demonstrates a timer IRQ interrupting a running CPL3 thread and selecting a different runnable CPL3 thread, then returning correctly. The test must cover both PIC/LAPIC backends actually enabled by the build, frame ownership/lifetime, TSS.RSP0, address-space state, and the agreed FS/GS entry/exit ABI. Do not rename or reuse the current INT 0x80 IPC marker as timer-preemption evidence.


## PR #790 / PR #794 changed-path intersection recheck — 2026-12-21

Exact heads checked:
- PR #790: `5fbd923ba6d4861900086a461e0f8a24100aea18` (base PR #789 head `a897883ba1d572de669b8fae650d0d746a621187`).
- PR #794: `4e8b862077462f4f5b2c1988858c6e7580ce6b60`.

A fresh changed-filename comparison finds **24 shared paths**. This is a path-level intersection, not a claim that every line/function conflicts. The shared paths are:

```text
.github/workflows/build.yml
boot/entry.asm
kernel/address_space.c
kernel/context_switch.asm
kernel/idt.asm
kernel/include/address_space.h
kernel/include/ipc.h
kernel/include/object.h
kernel/include/process.h
kernel/include/thread.h
kernel/intent.c
kernel/ipc.c
kernel/kernel.c
kernel/object.c
kernel/paging.c
kernel/process.c
kernel/security_hardening.c
kernel/syscall.c
kernel/thread.c
kernel/vfs.c
scripts/build.sh
scripts/classify_ci_changes.sh
scripts/test_timer_irq_assembly.sh
tests/acpi_root_test.c
```

The four scheduler/privilege-boundary files requiring function/hunk-level reconciliation before any integration remain `kernel/thread.c`, `kernel/include/thread.h`, `kernel/context_switch.asm`, and `kernel/idt.asm`. PR #794 contains `thread_init_user()` and `thread_prepare_user_handoff()`; PR #790 contains the newer ownership-aware `thread_saved_interrupt_frame_valid(thread, frame, frame_kind)` contract and stable kernel-frame storage. The helper signatures and surrounding frame ownership logic are not interchangeable. PR #794's legacy PIC timer path still has the CPL3-origin scheduling guard; its existing IPC/TSS marker is not proof of real timer-driven preemption. Neither inspected branch installs IA32_GS_BASE / IA32_KERNEL_GS_BASE or executes SWAPGS in the relevant context-switch/entry files.

No whole-file cherry-pick, blind merge, or guard removal is authorized by this audit. Reconcile the 24 shared paths by subsystem ownership and exact hunks; preserve both PRs' independent tests and re-run the combined host, ISO QEMU, native BIOS QEMU, and security workflows on the integrated head. Keep APs offline until the complete GS/FS entry ABI, two-live-CPL3-thread timer-preemption proof, NMI transition handling, and SMP reclamation/TLB safety gates pass.

At this recheck, PR #790 Build/Boot run [50818993561](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50818993561) remained in progress at the secondary-QEMU-vCPU AP hardware-startup test with no failed step; Security Architecture run [50818993538](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50818993538) passed. These are exact-head workflow observations, not completion of the CPL3/SMP release gates.


## Exact-head verification refresh — 2026-12-21 19:51 IST

- Re-fetched PR #790 metadata: head `b81faad6e4bebce62a9d8b07037a327fd5456195`, base PR #789 head `a897883ba1d572de669b8fae650d0d746a621187`; PR remains Draft/Open and unmerged.
- Exact-head Build/Boot workflow [50819794810](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50819794810) completed **PASS**. Both runner-selection and build jobs completed successfully.
- Exact-head Security Architecture workflow [50819795078](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50819795078) completed **PASS**. Both runner-selection and security-design jobs completed successfully.
- Re-fetched PR #794 at head `4e8b862077462f4f5b2c1988858c6e7580ce6b60`; it remains Draft/Open and unmerged. PR #790 and #794 still share 24 changed paths, including `thread.c`, `thread.h`, `context_switch.asm`, and `idt.asm`. Both PRs currently have zero inline review threads.
- Source recheck confirms `user_segment_state.h` explicitly does not execute RDMSR, WRMSR, or SWAPGS. PR #790's IDT retains the CPL3-origin timer no-switch guards in both legacy and LAPIC timer paths. NMI remains a dedicated IST1 path.
- The successful workflow includes the AP hardware-startup QEMU stage, but this is test-only C-entry/READY coverage: APs remain offline in normal production boot; no AP scheduler participation, migration, or remote TLB-quiescence proof is established.
- Dependency PRs #690, #691, #787, and #789 were re-fetched and remain Draft/Open/unmerged. Mergeability metadata alone is not acceptance evidence; do not merge this chain until the documented dependency and runtime gates are satisfied.

**Decision:** no production GS/SWAPGS, FS/GS restore, CPL3 timer-preemption, or AP-online enablement is safe to add as an isolated patch. Keep all guards. Next code integration requires a single reviewed entry/exit and per-CPU ownership design spanning every interrupt and return path, plus QEMU evidence for two independently executing CPL3 threads before enabling timer scheduling.


## Exact-head revalidation and FS/GS boundary (2026-12-21)

- PR #790 exact source/test HEAD: `d47a9f8c93b9f3545bbc9065358b15da2bd24416`.
- Exact-head Build/Boot workflow [50821331807](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50821331807): **PASS**. The build job completed kernel/artifact build, ProsenjitFS block-init diagnosis, exFAT formatter verification, ISO QEMU boot, reserved-LINT0 PM-timer scheduler-handoff QEMU, test-only AP hardware startup on a secondary QEMU vCPU, and Native BIOS QEMU boot.
- Exact-head Security Architecture workflow [50821331816](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50821331816): **PASS**.
- The new `tests/user_segment_state_test.c` case creates two independent per-thread FS/GS storage records, changes one, and verifies the other remains unchanged. This proves storage isolation and validation only. It does **not** prove architectural FS_BASE/GS_BASE capture/restore, SWAPGS, syscall/interrupt entry-exit integration, or user-mode isolation from the kernel CPU-local pointer.
- Source inspection confirms `kernel/context_switch.asm` saves/restores only the System V callee-saved GPR context and RSP; it does not switch FS_BASE/GS_BASE. `kernel/include/cpu_local.h` explicitly documents that no GS-base MSR is touched. `kernel/include/user_segment_state.h` explicitly performs no RDMSR, WRMSR, or SWAPGS. Both PIC and LAPIC timer stubs retain the CPL3-origin no-preemption guard; NMI remains on its dedicated IST1 entry and does not use the ordinary scheduler path.
- PR #790 and PR #794 currently share **24 changed paths**, including `boot/entry.asm`, `kernel/context_switch.asm`, `kernel/idt.asm`, `kernel/thread.c`, `kernel/process.c`, `kernel/address_space.c`, `kernel/ipc.c`, `kernel/syscall.c`, and `kernel/kernel.c`. Both currently have zero inline review threads. Their overlapping implementations still require a fresh hunk/function reconciliation before integration; a mergeable metadata flag is not proof that their lifecycle semantics compose safely.
- PR #790 remains Draft/Open and unmerged; PR #794 and dependency PRs #690, #691, #787, and #789 remain Draft/Open and unmerged at this revalidation. Keep the dependency chain and overlap review intact.
- Required blocking gates remain: a coherent per-CPU GS_BASE/KERNEL_GS_BASE ownership model; FS/GS save/restore on cooperative and interrupt switches; one frame-aware entry/exit contract for syscall, PIC, LAPIC, exceptions, and NMI/paranoid transition windows; two live CPL3 threads with distinct FS/GS values; real QEMU timer-driven CPL3 preemption; PR #794 overlap reconciliation; AP online/SMP scheduler safety and remote TLB/lifetime acceptance; and dependency-ordered integration with exact-head CI/runtime verification.
- Do not remove the CPL3 timer guards, add isolated SWAPGS/MSR writes, publish APs online for production, or merge PR #790 based only on the passing BSP/QEMU and test-only AP startup workflows above. No full architectural FS/GS or active-SMP runtime correctness is claimed.

## Exact-head PR #790 validation and CPL3 log interpretation — 2026-12-21

- Exact source head: `ac4dbcddb94197504a9ca9b3e24dcebfde697b19`. Build/Boot workflow [50824970501](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50824970501): **PASS**. Security Architecture workflow [50824970493](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50824970493): **PASS**.
- The Build/Boot job completed kernel/artifact build, ProsenjitFS block-init diagnosis, exFAT formatter verification, ISO QEMU boot, reserved-LINT0 PM-timer scheduler handoff, test-only AP hardware startup on a secondary QEMU vCPU, and Native BIOS QEMU boot.
- The CPL3 serial trace contains `CLOSE failed: invalid/stale handle=0x0000000000000101`, followed by the IPC duplicate-wake suppression, CPL3 blocked IPC receive/wake/IRET, and CPL3 user-mode/IPC completion markers. The same trace shows duplicate-handle rejection for an invalid source and a stale/invalid handle. This is consistent with negative invalid-handle coverage, not by itself proof of a live-handle close failure. Do not suppress the diagnostic or change handle semantics based on this line alone; verify the exact userspace assertion/expected errno before classifying it as an expected test case. The passing completion markers do not independently prove every handle-lifecycle invariant.
- Fresh dependency refresh: PRs #690, #691, #787, and #789 remain Draft/Open/Unmerged; #790 remains Draft/Open/Unmerged. PR #790 and #794 still share 24 changed paths, including thread, interrupt-entry, syscall, process, IPC, object, address-space, kernel-main, and build/CI files. PR #790 has zero inline review threads at this check. No merge or overlapping-file integration is authorized by these results.
- The passing AP QEMU step remains test-only AP startup/READY evidence. It does not establish AP online publication, AP scheduling, migration, remote TLB shootdown/reclamation, or SMP-safe concurrent teardown. Per-thread FS/GS values remain storage-only; no GS_BASE/KERNEL_GS_BASE ownership, SWAPGS entry/exit, two-live-CPL3-thread timer preemption, or NMI transition proof exists. Preserve all CPL3 timer guards and AP-offline production gates.

### Follow-up: CPL3 stale-handle CLOSE is an intentional negative test — 2026-12-21

- Inspected the exact user-mode sequence in `boot/entry.asm` at this PR head. The CPL3 test first closes the duplicated READ-only handle and the original READ|DUP handle and checks both return success. It then deliberately reuses the now-closed original handle for DUP and expects `EPERM`, followed by CLOSE and explicitly expects `EBADF` (`0xFFFFFFFFFFFFFFF6`).
- Therefore the serial diagnostic `CLOSE failed: invalid/stale handle=0x0000000000000101` is the expected rejection of that deliberately stale handle, not a live-handle close failure. The subsequent CPL3 completion markers show the user test continued past the expected EBADF assertion. Do not “fix” this by accepting stale handles or suppressing the rejection. The wording “failed” is a diagnostic label for the rejected syscall, not a failed test.
- This confirms the intended CPL3 ABI negative path. It does not replace a separate kernel object-table double-close/refcount regression test, nor does it prove general concurrent close-vs-use or SMP teardown safety.

### Follow-up: repository-wide FS/GS fail-closed source guard — 2026-12-21

- PR #790 head `945085bb66ed30bb7756b210bab58d9e6bc32dc5` expands the assembly guard from three known entry files to every `*.asm`, `*.s`, and `*.S` source under `boot/` and `kernel/`. It also rejects direct FS/GS/KERNEL_GS base MSR names and selectors in C, headers, and assembly under those trees, while leaving unrelated APIC-base MSR use permitted.
- Exact-head Build/Boot run [50826509022](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50826509022) completed SUCCESS, including source/architecture checks, kernel/artifact build, ISO QEMU, PM-timer scheduler handoff, secondary-vCPU AP startup test, and native BIOS QEMU. Exact-head Security Architecture run [50826509027](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50826509027) completed SUCCESS.
- PR #790 and #794 currently share 24 changed paths (61 vs 101 changed paths). The overlap includes entry/interrupt assembly, thread/process/object/syscall/IPC/address-space code, build workflow, and the timer-IRQ contract script. Their patches have materially different changes in these files; do not merge whole branches or cherry-pick whole files. Reconcile function/hunk ownership before any dependency merge.
- These passes validate the new fail-closed guard and the existing tested paths only. They do not implement FS/GS MSR save/restore, SWAPGS entry/exit, NMI paranoid handling, two simultaneously running CPL3 threads, timer preemption between them, AP online publication, or SMP scheduler safety. PR #790 remains Draft/Open/Unmerged.


## Coordinated FS/GS entry-path and PR overlap audit refresh — 2026-12-21 20:29 IST

- Re-fetched PR #790 at exact branch head `562fd7b7dc8848da32c8f29f86c813e6c261e7ee` and PR #794 at `4e8b862077462f4f5b2c1988858c6e7580ce6b60`. Both remain Draft/Open/Unmerged; both currently have zero inline review threads.
- Exact PR #790 head workflow runs: Build/Boot [50827525194](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50827525194) **PASS**; Security Architecture [50827525178](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50827525178) **PASS**. This is the first confirmed pair on the documentation head itself; the previous code-head pair remains [50826509022](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50826509022) and [50826509027](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50826509027).
- Re-listed changed files on both exact PRs: 61 paths in #790, 101 in #794, 24 shared. Re-read #794 patches for `boot/entry.asm`, `kernel/context_switch.asm`, `kernel/idt.asm`, `kernel/include/thread.h`, and `kernel/kernel.c`. The #794 boot-entry hunk adds CPL3 IPC/file-syscall integration tests; it does not implement architectural segment-base transitions. Its context-switch hunk updates the saved RSP offset to 88. Its IDT hunk adjusts PIC EOI dispatch and frame comments/stack cleanup; it does not add GS entry/exit. Its thread header adds the first-user-thread launch API and additional IPC/quarantine state, which still requires exact semantic reconciliation with #790's ownership-aware frame storage and lifetime protocol.
- Re-audited all relevant #790 entry paths: `isr128` syscall, `isr32` legacy PIC timer, `isr_apic_timer` LAPIC timer, `isr_common` exceptions, `isr2` dedicated IST1 NMI, `apic_isr_common` other APIC vectors, `thread_context_switch` cooperative switching, `enter_user_mode`, and `user_mode_exit_trampoline`. None installs or restores FS_BASE/GS_BASE or performs SWAPGS. The cooperative switch still saves only callee-saved GPRs/RSP; the interrupt scheduler selects saved IRET frames. Both timer paths retain the CPL3 no-switch guard. First-user entry currently clears RFLAGS.IF.
- The CPU-local record already has a validated self pointer and per-CPU current-thread/current-process slots; private GDT/TSS state is prepared separately. That is useful groundwork but is not an installed GS_BASE convention. Adding a standalone GS pointer field, MSR write, or SWAPGS instruction would not solve entry-origin detection, the user GS value, FS capture/restore, switched-frame return, or NMI transition windows.
- **Implementation decision:** no isolated architectural FS/GS patch is safe at this point. The next implementation must be one coordinated ABI spanning user-origin and kernel-origin syscall/exception/PIC/LAPIC entries, NMI/MCE paranoid entry during SWAPGS transition windows, cooperative and interrupt switches, first-user entry, and every IRET/exit path. It must include a test-only two-CPL3-thread fixture with distinct FS/GS values before any timer guard is relaxed. Preserve the current guards.
- No AP online publication, production INIT/SIPI, AP scheduling/migration, remote TLB shootdown, or cross-CPU reclamation is enabled by these workflow passes. Dependency PRs #690, #691, #787, and #789 remain prerequisites; no merge is authorized by this audit.


## Host-tested paranoid GS ownership decision policy — 2026-12-21

- Added `kernel/include/gs_transition_policy.h` as a pure, privileged-instruction-free policy helper for a future paranoid NMI entry path. It classifies the exact expected high-half, 64-byte-aligned per-CPU kernel GS pointer as already kernel-owned; lower-half canonical values (including zero) require a temporary swap; any unexpected high-half pointer, noncanonical value, or invalid expected pointer fails closed.
- Added `tests/gs_transition_policy_test.c` and wired it into `scripts/build.sh`. Cases cover kernel pointer alignment, zero and lower-half boundary, expected kernel GS, both user-side SWAPGS windows, unexpected high-half pointer, noncanonical value, and invalid expected kernel pointer.
- This is a host-side policy oracle only. It does not read IA32_GS_BASE, execute SWAPGS, save/restore FS_BASE, establish how the NMI stub obtains the trusted expected per-CPU pointer without relying on GS, or implement NMI exit reversal. It must not be represented as architectural NMI coverage.
- Existing repository-wide FS/GS MSR/SWAPGS source guard remains in force. No privileged segment instruction or CPL3 timer-guard removal was introduced. APs remain offline in production.
- Exact implementation head at note time: `e7bd28f58b2dd58d1249c2ab36ff357485a457ba`. Exact-head Build/Boot and Security Architecture workflows must both pass before this increment is considered validated.

## Low-half linker layout blocks architectural GS ownership — 2026-12-21

- Re-fetched the exact PR #790 branch head: `0237bd12f21c1b30896c19bf433e4422859d80b2`. Exact-head Build/Boot workflow [50831051137](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50831051137) **PASS** (build job completed successfully); exact-head Security Architecture workflow [50831051186](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50831051186) **PASS**.
- Inspected `kernel/linker.ld` at that exact branch. The script sets the location counter to `. = 1M` and lays out the kernel text/data/BSS there. No higher-half virtual link address is established by this linker script. The new `gs_transition_policy.h` host oracle's requirement that the trusted per-CPU kernel GS pointer be high-half canonical and 64-byte aligned is therefore a future contract, not a property established by the current kernel image or cpu-local registry.
- **Do not wire this policy into NMI/interrupt entry and do not add SWAPGS or GS_BASE/KERNEL_GS_BASE writes.** The expected high-half pointer cannot be supplied safely by the current low-half layout. A user-controlled GS value can numerically equal a kernel pointer even when the corresponding page is supervisor-only; canonical-half classification alone is not a sufficient ownership proof unless the kernel pointer is guaranteed to reside in the high canonical half.
- Before architectural FS/GS integration, design and verify the actual boot/page-table transition for a higher-half kernel alias (including supervisor-only permissions, identity-map dependencies, all address-space roots, AP trampoline/entry assumptions, and a trusted per-CPU pointer source available to paranoid NMI entry), or provide a different ownership protocol with an explicit proof against user-controlled FS/GS values. Re-audit boot assembly, linker symbols, page-table construction, user mappings, syscall/interrupt/NMI entry, and all return paths together.
- This documentation-only audit does not change runtime code. The host policy oracle remains useful only as a proposed future contract. Per-thread FS/GS fields remain storage-only; no segment-base MSR access, SWAPGS, two-live-CPL3-thread timer preemption, or NMI transition proof exists. Preserve both CPL3 timer no-switch guards and keep APs offline/unscheduled in production.
- PR #790 remains Draft/Open/Unmerged. PR #794 still requires function/hunk-level reconciliation; dependencies #690, #691, #787, and #789 remain unmerged prerequisites. Exact-head CI passes do not satisfy these architecture and integration gates.

## GS policy enforcement audit — 2026-12-21

- Follow-up inspection of `boot/entry.asm` shows the bootstrap reads CR4, ORs in PAE (bit 5), and writes CR4 back without explicitly clearing CR4.FSGSBASE (bit 16) in that sequence. The complete later `cpu_security_init()` implementation and all bootloader-inherited CR4 state must be audited before concluding whether FSGSBASE is disabled elsewhere; this check does not claim it is enabled, only that this entry sequence does not itself establish the required invariant.
- `pros_user_segment_state_set()` validates and stores lower-half canonical FS/GS values, but it does not program the live architectural registers. There is currently no FS/GS MSR save/restore or user GS setter in the inspected syscall/interrupt paths. Therefore the policy helper's lower-half user-GS assumption is not yet an enforced hardware ABI.
- Corrected the comment in `kernel/include/gs_transition_policy.h` to mark the rule explicitly as a future contract and require control of user FSGSBASE writes. The host test remains a policy oracle only; it is not evidence that active GS ownership can currently be distinguished during NMI.
- The paging audit found a supervisor high-half hierarchy at PML4[256], PDPT[32] for per-thread stack slots, and address spaces share PML4[256..511]. A high-half kernel alias may be technically buildable within this shared supervisor region, but no alias of the linked kernel text/data/BSS or cpu-local registry is currently established by the inspected `paging_init()`; only the dedicated stack hierarchy and test/MMIO mappings are created. Any alias design must reserve non-overlapping virtual ranges, preserve W^X/permissions, and be available in every address space before GS use.
- No architectural GS/SWAPGS patch is made. Keep the existing timer guards and AP-offline policy. The next implementation boundary remains a verified high-half alias plus explicit CR4.FSGSBASE policy and a unified entry/exit/NMI protocol, followed by real two-CPL3-thread FS/GS and timer-preemption QEMU tests.

## BSP/AP FSGSBASE boot invariant — 2026-12-21

- Extended the fail-closed boot invariant to both processor entry paths. BSP `boot/entry.asm` and AP `boot/ap_trampoline.asm` now explicitly clear CR4.FSGSBASE (bit 16) before enabling the kernel's long-mode execution environment, while preserving their required CR4 feature bits.
- The timer/assembly contract test now checks both assembly entry files for the explicit bit clear. This prevents a later AP trampoline edit from silently weakening the BSP-only invariant.
- This is only a prerequisite control: it does not yet provide FS/GS MSR save/restore, SWAPGS, syscall/interrupt/NMI ownership handling, or a two-live-CPL3-thread runtime proof. The architectural GS policy helper remains a host-side oracle and must not be wired into entry assembly until the high-half alias and complete transition protocol are proven.


## CPU-local high-half alias and address-space root propagation audit — 2026-12-21

- Exact PR #790 source head reviewed: `f062fbe173d47df41eb468e5043ca075d94b30e7`. Exact-head Build/Boot workflow [50834308703](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50834308703) **PASS**, including kernel/artifact build, ISO QEMU boot, reserved-LINT0 PM-timer scheduler handoff, test-only AP hardware startup on a secondary QEMU vCPU, and Native BIOS QEMU boot. Exact-head Security Architecture workflow [50834308723](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50834308723) **PASS**.
- Re-read `kernel/linker.ld`: the kernel image is still linked at `. = 1M`; its text/data/BSS symbols are low-half identity addresses. `kernel/kernel.c` owns `boot_cpu_local_registry` as static BSS storage. The registry is initialized only after LAPIC identity and MADT topology discovery. Its per-CPU records are 64-byte aligned; `self` deliberately stores each record's ordinary low-half address. No high-half alias is installed today.
- Re-read `kernel/paging.c::paging_init()`: the initialized high-half regions are the PML4[256] thread-stack hierarchy, the MMIO window beginning at PML4[384], and the firmware window beginning at PML4[416]. No explicit mapping is installed in PML4[448..511] by this initialization path. This makes PML4[448] (candidate base `0xFFFFE00000000000`) a possible alias reservation to investigate, **not a proven free range**: every generic `paging_map_page()` caller and all runtime allocations must still be checked for collisions.
- Important propagation detail: `address_space_create()` copies the current top-level kernel PML4 entries `[256..511]` into each new process root. The lower-level page-table pages referenced by those entries are shared, so later leaf edits beneath an already-copied PML4 entry are visible through both roots. However, if a previously absent top-level PML4 entry is created in the kernel root after a process root was created, that new root entry is **not automatically propagated** to the existing process root. A CPU-local alias therefore must be installed before any address spaces are created, or the kernel must implement a separately synchronized propagation protocol. Do not assume that merely mapping the kernel root makes the alias available to every existing process.
- A viable alias experiment would map the physical pages backing the bounded static CPU-local registry into a reserved supervisor-only, writable, NX high-half range, while preserving the existing low-half `self` pointers and using the alias only as the architectural GS-base address. Before implementation, prove the registry's page-rounded extent and physical contiguity, exact alias range ownership, PML4 entry presence before the first process root is copied, leaf and ancestor USER=0 permissions, NX/W^X policy, mapping lifetime, CR3 visibility, and no writable/executable alias conflict. The BSP and every AP must resolve the same shared alias with the correct per-logical-CPU offset; APs must not be marked online merely because the alias exists.
- The generic paging mapper can create page-table levels on demand and does not itself reserve PML4[448]. Therefore the candidate range needs an explicit owner/reservation and a collision guard before any mapping is added. The alias must also be present in the kernel root and all process roots before any GS transition code can depend on it.

- Boot-order cross-check: in the current `kernel_main` sequence, `paging_init()` runs first, then `acpi_discover_boot_topology()` initializes the CPU-local registry, while the explicit `address_space_selftest()` and `process_manager_init()/process_create()` calls occur later. This identifies a plausible one-time alias-installation window after registry initialization and before the first explicit address-space creation. It is not yet a proof that no indirect/early path creates an address space in that interval; audit all call paths and add an ordering assertion before relying on it.

- **Decision:** this audit found a plausible alternative to relocating the entire low-linked kernel, but it did not prove the alias design safe and did not change runtime code. Keep the GS/SWAPGS source guard, CPL3 timer no-switch guards, and production AP-offline policy. No FS/GS architectural switching, two-live-CPL3-thread timer preemption, NMI paranoid entry, AP-online scheduling, or SMP reclamation proof is claimed by these CI passes.


## Exact PR-stack reconciliation audit — 2026-12-23

This entry supersedes earlier pre-SWAPGS statements in this file for PR #790's current head. It records source overlap only; the PR stacks below have **not** been merged together.

### Exact branch and CI state

- PR #787: `bf6ff07bde1add32e193408e7305a47dfeddb323`, Draft, based on `feat/x86-cpu-apic-capability-discovery-20261201`; its exact-head Build/Boot and Security runs are PASS.
- PR #789: `a897883ba1d572de669b8fae650d0d746a621187`, Draft, based on PR #787 head; its exact-head Build/Boot and Security runs are PASS.
- PR #790: `c6a420f5cb9ab68e31bea5776e9aa1a57db7eb34`, Draft, based on PR #789 head. Exact-head Build/Boot #16890 [run 51343160179](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51343160179) and Security #16376 [run 51343160227](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51343160227) both PASS.
- PR #830: `d96fbe03875c3177109cad9e62fb0191e9b02cfa`, Ready for review, based directly on main `6ed9d1c09525933c4b558e04045ebda9caf3d60d); exact-head Build/Boot and Security runs PASS.
- PR #831: `2f802cffc8ec41e541310570c79090f60c75d435`, Ready for review, based on PR #830 head; exact-head Build/Boot #16877 [run 51331937147](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51331937147) and Security #16375 [run 51331936695](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51331936695) both PASS.
- PR #794: `4e8b862077462f4f5b2c1988858c6e7580ce6b60`, Draft, separately based on PR #830 head; its own exact-head Build/Boot and Security runs PASS.
- The #787 → #789 → #790 dependency chain is not yet rebased or reconciled onto #830/#831. Separate green workflows do not establish a combined integration pass. PR #790 currently has no approving reviews; zero unresolved inline review threads were returned. No PR was merged.

### #790 ↔ #831 ACPI/boot overlap

The direct changed-file intersection is exactly:

- `kernel/kernel.c`
- `scripts/build.sh`
- `scripts/classify_ci_changes.sh`
- `tests/acpi_root_test.c`

The ancestry matters too: PR #789, already contained in #790's base, overlaps PR #831 in `kernel/acpi_madt.c`, `kernel/acpi_root.c`, `kernel/include/acpi_madt.h`, `kernel/include/acpi_root.h`, `kernel/kernel.c`, both build/CI selector scripts, `tests/acpi_madt_test.c`, and `tests/acpi_root_test.c). PR #787 and #831 also overlap in the ACPI root/kernel/build/test files.

Function-level reconciliation required before stacking #790 on #831:

1. PR #831 adds Multiboot2 and native Boot Protocol v1 RSDP capture/validation (`acpi_capture_boot_rsdp`) and an early identity-map reader capped below 1 GiB (`acpi_identity_reader`). The #790/#789 path already has a bounded firmware-table reader which creates read-only/NX firmware aliases with `paging_map_ram_region()`, a mapping cache sized from `PROS_ACPI_ROOT_MAX_ENTRIES + 4`, and explicit mapping release before repeated discovery. Preserve #831's boot-handoff RSDP extraction, but route root/MADT/FADT table reads through the validated #790 firmware mapper; do not retain two competing `acpi_discover_boot_topology()` implementations or bypass the high-physical mapping policy.
2. #831 adds the `acpi_boot.c` RSDP extraction helper and its host test/build objects. #790 adds AP trampoline/long-mode, mailbox, CPU-local, GS/FS and concurrency tests/build objects. Reconcile the final object manifest so every ACPI/AP object is linked exactly once and every selected test's changed-path rule remains covered.
3. #831's initial `acpi_root_test.c` uses a three-region fixture. #790 expands the same test to 130 regions and a 129-entry XSDT whose only MADT is the last candidate, specifically guarding against the former 128-entry reader budget. Keep this larger adversarial fixture when combining the ACPI test changes.
4. `scripts/classify_ci_changes.sh` has separate ACPI boot/parser paths in #831 and AP/SMP paths in #790. Combine the cases additively and keep the fail-safe full-matrix behavior; do not replace one selector with the other.

### #790 ↔ #794 process/scheduler overlap

The direct changed-file intersection contains 25 paths:

`.github/workflows/build.yml`, `boot/entry.asm`, `docs/DEBUG_LOG.md`, `kernel/address_space.c`, `kernel/context_switch.asm`, `kernel/idt.asm`, `kernel/include/address_space.h`, `kernel/include/ipc.h`, `kernel/include/object.h`, `kernel/include/process.h`, `kernel/include/thread.h`, `kernel/intent.c`, `kernel/ipc.c`, `kernel/kernel.c`, `kernel/object.c`, `kernel/paging.c`, `kernel/process.c`, `kernel/security_hardening.c`, `kernel/syscall.c`, `kernel/thread.c`, `kernel/vfs.c`, `scripts/build.sh`, `scripts/classify_ci_changes.sh`, `scripts/test_timer_irq_assembly.sh`, and `tests/acpi_root_test.c`.

High-risk function/ABI overlaps confirmed by patch inspection:

- `thread.c`: #794 adds distinct-physical-stack-page validation and a two-phase stack-release preflight/commit. #790 adds thread lifetime reference/seal rules, scheduler owner transitions, FS/GS detach/restore ordering and ticket-lock primitives. Both cleanup protocols must remain atomic with respect to current-thread, TSS RSP0, stack and registry ownership.
- `process.c` / `object.c`: #794 adds a process-list/reap lifetime lock, retained process lookup, `reaping` state, atomic object references/destructors and handle-table serialization. #790 adds thread-lifetime sealing/refcounts and SMP ownership rules. Reconcile to one documented lock order and one final-reference/reap protocol; do not layer two independent process/object lifetime locks without a deadlock and failure-boundary proof.
- `ipc.c` / `syscall.c`: #794 adds locked waiter/ring integrity validation and a retained IPC continuation pin while a receiver blocks/wakes. #790 changes waiter reservation/wake suppression and the scheduler continuation lifecycle. Preserve the pin across every retry, wake, quarantine and exit path; validate no double enqueue/release and a single channel-lock/IRQ-state contract.
- `address_space.c` / `paging.c`: #794 adds `address_space_can_destroy()` preflight and root/stack teardown ordering. #790 changes address-space residency, current-CPU ownership and mapping/GS lifetime. A local CR3-not-current check is not remote TLB invalidation: no user page, stack or root can be reclaimed until active-CPU tracking and remote shootdown acknowledgements are implemented and tested.
- `context_switch.asm` / `thread.h` / `idt.asm` / `boot/entry.asm`: #794 changes the saved RSP offset and complete IRETQ tail, and changes timer restore/EOI logic. #790 adds GS ownership and paranoid SWAPGS entry/exit across syscall, timer, exception and vector-2 NMI paths. Reconcile exact offsets, all saved-frame shapes and every return edge together; never cherry-pick one assembly file or update a struct without its static offset assertions and real boot tests.
- `syscall.c`: #794 adds retained IPC resume and process-rooted VFS syscall paths; #790 adds current process/capability authorization and the FS/GS syscall entry contract. Combine rights/policy checks with the continuation-reference and process-root lifetime rules; preserve fail-closed behavior on every error edge.

### Integration decision and remaining gates

- Do not change PR #790's base directly from #789 to #831 yet. The boot/ACPI duplicate discovery path and #794's process/thread/IPC/IRET changes need a single source-of-truth design and ordered migration plan first.
- Do not copy whole files or rebase/cherry-pick the 25 shared #790/#794 paths as a unit. Reconcile by function and ABI, then construct a combined branch from the canonical #830→#831 boot base and replay only proven incremental changes in dependency order.
- Keep PR #790 Draft/unmerged. Its exact-head PASS validates that branch only; it does not prove #790+#831 or #790+#794 integration.
- v1.0 remains gated on asynchronous hardware NMI injection during SWAPGS transition windows; two independently live CPL3 threads with genuine timer-driven preemption; AP online publication and multi-CPU run-queue scheduling; cross-CPU IPC wake/block; active-CPU-safe thread/process/stack/page lifetime; remote TLB shootdown acknowledgements/reclamation; and integrated multi-vCPU scheduler stress. Current AP test leaves APs offline, and current FS/GS self-test uses synthetic thread records rather than live CPL3 scheduling.


## AP QEMU test mechanism and scope — 2026-12-23

- `scripts/test_ap_startup_qemu.sh` boots a separate test kernel under QEMU `q35`, TCG multi-thread acceleration, and `-smp 4`. The test-only INIT callback calls the real `pros_apic_lapic_send_init()`; the SIPI callback calls the real `pros_apic_lapic_send_startup()`. They are not software-only mailbox callbacks.
- QEMU's virtual AP executes `boot/ap_trampoline.asm` from the SIPI-selected 4 KiB page: it validates the mailbox/target APIC identity, enters protected mode, enables PAE/long mode/NX, loads the validated CR3, and jumps through the kernel RX transition stub into `kernel_ap_entry()`.
- The BSP starts non-BSP logical CPUs sequentially. It reuses the single mailbox only after the previous AP's READY transition, when that AP is parked and no longer reads the mailbox. In C-entry, each AP loads its private GDT/TSS/IDT, runs `pros_segment_state_init_cpu()`, verifies GS_BASE/FS_BASE/KERNEL_GS_BASE, initializes local APIC state, publishes READY and then executes `cli; hlt`. It never sets `cpu->online`, enables its scheduler, or takes work.
- For TCG, the first two protocol delays use the validated ACPI PM timer. The test-only post-SIPI delay uses a bounded NOP loop because the virtual PM timer can stop advancing while vCPUs execute. The test proves actual virtual INIT/SIPI and C-entry/READY behavior, not physical-hardware timing, electrical signal timing, or AP-online/SMP scheduling.
- The script's authoritative AP assertions are exactly three BSP-observed `AP-C-stage=9` transaction records and exactly three AP READY logical-ID records. Stage 7 is stored only after AP-local segment-state initialization/readback succeeds; stage 9 follows the mailbox ENTERED → READY transition. AP-originated UART banner count is deliberately not an acceptance predicate because serial output from a secondary vCPU can be dropped.


### Process reap-admission gate and lookup API closure (2026-12-24)

- `process_wait_impl()` now acquires a temporary retained child reference, then claims exclusive reap admission under `process_registry_lock`. The claim verifies exact registry membership, parent identity, ZOMBIE state, and the expected registry-plus-waiter reference count before publishing `reaping`.
- `process_lookup_impl()` rejects a process after the reap claim. Retained lookup and reap-claim publication therefore serialize on the same registry lock: an earlier lookup reference makes the claim fail; a successful claim prevents later retained lookups from acquiring a reference.
- Retryable thread/resource cleanup failures release the claim while the process remains registered. Successful teardown retains the claim through DEAD publication and final unregister. Public unregister cannot bypass an active reap claim.
- Removed the unretained raw `process_lookup()` pointer API. Registry comparisons in boot and lifecycle self-tests now use a retained lookup and release that reference before returning. `process_create()` relies on the authoritative duplicate-PID check inside locked `process_register()` rather than a racy check-then-register lookup.
- The lifecycle self-test checks competing references preventing a claim, duplicate-claim rejection, retained-lookup denial while claimed, and lookup admission after an explicit unclaim. This is a deterministic admission-order test, not yet a barrier-controlled multi-CPU stress test.
- Exact-head CI for the preceding source checkpoint `b96155337b5643e73d9e6e281dcabb3e64445410` passed Build/Boot and Security Architecture. Subsequent raw-lookup API removal and call-site conversion are a newer source change and require their own exact-head Build/Boot and Security Architecture runs.
- This gate does not solve outstanding raw-pointer borrows outside the removed lookup API, parent-object lifetime, thread registry/run-queue ownership, IPC wake/block arbitration, user-page pinning, remote TLB shootdown, or AP process scheduling. AP scheduling remains disabled until those protocols and concurrent race tests are complete.


## Process initialization guard and exact-head QEMU validation — 2026-12-24

- Exact audited source HEAD: `c2d56302ba7e62a0139f19cedb7012593de53d9c`.
- The lifecycle self-test originally reused the already-registered child storage for a duplicate-PID attempt. `process_create()` called `process_init()` before registration rejected the duplicate; this overwrote the live child's address-space root, and the later reap failure was a test-fixture-induced corruption rather than an address-space teardown defect.
- Fixed the self-test to verify that reuse of the registered process object is rejected and its address-space root remains unchanged. Added a registry-locked pointer-membership guard to `process_init()`, so direct callers also fail before allocating/reinitializing registered storage. The duplicate-PID check in `process_register()` remains authoritative for distinct storage.
- Reviewed the current process/thread teardown lock nesting: process unregister holds `process_registry_lock`, then enters thread-registry operations; thread reaping/quarantine nests `thread_registry_lock → scheduler_queue_lock`. Inspected scheduler paths release `scheduler_queue_lock` before calling process ownership transitions. This is a source-level order review, not a barrier-controlled cross-CPU lock stress test; AP scheduling remains disabled.
- Exact-head Security Architecture workflow [51576394261](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51576394261) **PASS**.
- Exact-head Build/Boot workflow [51576394269](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51576394269) **PASS**, including kernel build, ProsenjitFS diagnosis, exFAT formatter, ISO QEMU boot, reserved-LINT0 PM timer scheduler handoff, four-vCPU QEMU AP INIT/SIPI and C-entry READY test, and native BIOS QEMU boot.
- The AP test verifies three APs reach C-entry READY and initialize/read back local GS state, but deliberately leaves all APs offline except the BSP. It does not validate AP scheduling, shared run-queue concurrency, process migration, cross-CPU IPC wake/block, remote TLB shootdown, or physical-hardware timing.
- This exact-head CI result validates only PR #790 in isolation. It does not reconcile the 25 changed-file overlaps with PR #794 or the 15 overlaps with PR #796, and does not satisfy the v1.0 live two-CPL3-thread timer-preemption, asynchronous NMI/SWAPGS-window, active-CPU tracking, remote TLB acknowledgement, or integrated SMP scheduler stress gates. Keep PR #790 Draft/unmerged.

## Exact-head validation refresh — 2026-12-24

- PR #790 branch head: `6dd17d1c481a80ba5f4399635ba4546544452d82`; base is PR #789 head `a897883ba1d572de669b8fae650d0d746a621187`. The source implementation is unchanged from the audited code checkpoint `fe1660b22bc2e0744d8058c3ffe7ccee2518e669`; this head adds the corresponding audit/validation record.
- Exact-head Security Architecture workflow [51577288591](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51577288591): **PASS**.
- Exact-head Build/Boot workflow [51577288713](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51577288713): **PASS**. The job completed exact PR merge-checkout verification, architecture/documentation checks, timer IRQ/EOI checks, kernel build, ProsenjitFS/exFAT checks, ISO QEMU acceptance, reserved-LINT0 PM-timer scheduler handoff, four-vCPU AP INIT/SIPI and C-entry READY, and Native BIOS QEMU acceptance. The bounded ISO/native QEMU timeout exit 124 is accepted only after required serial milestones are found; it is not a clean guest shutdown assertion.
- ISO QEMU serial output includes the corrected process lifecycle, process/thread/IPC teardown regressions, blocked IPC wake/IRET, duplicate-wake suppression, and CPL3 user-mode syscall acceptance markers. The stale-handle CLOSE diagnostic is the intentionally tested EBADF negative case documented above, not a live-handle failure.
- AP test acceptance confirms all three APs reach C-entry READY after private descriptor-table and local segment-state initialization. Production APs remain offline; no AP scheduling, migration, shared-runqueue concurrency, cross-CPU IPC arbitration, remote TLB shootdown, or remote stack/address-space reclamation is established.
- Fresh changed-path reconciliation: PR #790 has 67 changed paths; PR #794 has 101 with 25 shared paths; PR #796 has 45 with 15 shared paths. The existing function/ABI overlap warnings remain active. In particular, #794 process/object/IPC/IRET lifetime changes and #796 DML process/handle/IPC changes must be reconciled against #790's retained process lookup, exclusive reap claim, thread sealing/refcounts, scheduler ownership, and address-space teardown before integration. Do not merge or cherry-pick overlapping whole files.
- Source lock-order recheck confirms the current nested teardown order `process_registry_lock → thread_registry_lock → scheduler_queue_lock`. Inspected scheduler paths release the scheduler queue lock before process ownership transitions; IPC paths preserve `channel_lock → scheduler_queue_lock` and thread termination releases the scheduler queue lock before IPC waiter cancellation. This is a source-level order review only, not barrier-controlled multi-CPU stress evidence. BSP-only process/thread teardown guards remain.
- PR #790 remains Draft/Open/Unmerged. Dependency PR #787 → #789 remains a separate stack; independent green workflows do not prove integrated branch correctness. Keep AP scheduling disabled and retain the v1.0 gates for two live CPL3 threads with real timer preemption, complete architectural FS/GS/SWAPGS/NMI entry-exit proof, cross-CPU IPC wake/block, active-CPU tracking, remote TLB shootdown acknowledgement, and safe remote thread/process/stack reclamation.


## Authoritative dependency graph and 2026-12-25 engineering checkpoint

**This section supersedes older PR-head, AP-online, vector-map, and process-attach statements earlier in this audit.** Older notes remain historical evidence, not the current acceptance snapshot.

### Canonical dependency graph

```text
main (440b397868a524ab7045306f3b620a06cbe5e548)
  └─ ACPI memory-range / MADT discovery foundations
      └─ #787 (bf6ff07bde1add32e193408e7305a47dfeddb323)
          └─ #789 current head (87175cad5bdbedf0c8f5fa37bf4c5b3d93ac0333)
              └─ #790 current head (5b5d26001672b05b926ba250b62102b52a7864d0)
                  ├─ #849 stale reap-claim proposal (6d169b9ee95de3cca465596f34a907fa3ecdec17)
                  ├─ #850 stale FADT GAS delta (7d3ae493c02e884c456e45de62195484b5a0798e)
                  └─ #851 canonical APIC-vector proposal (c3d666288c0baad215a991d828e9b81441d7d14c)
                      └─ #866 ports canonical APIC reservations onto #864
                          └─ #864 two-live-CPL3 timer-preemption foundation
  separate native VFS/initramfs stack:
      native/v1-grub-module-handoff → #794
  separate DML stack:
      phase2 IPC receive-copyout base → #796
```

The graph is a dependency/ownership map, not a merge instruction. All incomplete PRs remain Draft and unmerged. No branch was force-pushed or rebased and no PR base was changed during this checkpoint.

| PR | Current head | Base | State | Exact-head evidence / disposition |
|---|---|---|---|---|
| #790 | 5b5d26001672b05b926ba250b62102b52a7864d0 | #789's older a897883ba1d572de669b8fae650d0d746a621187 | Draft/Open | Source changes after the last passing run are awaiting fresh exact-head CI. |
| #789 | 87175cad5bdbedf0c8f5fa37bf4c5b3d93ac0333 | #787 head bf6ff07bde1add32e193408e7305a47dfeddb323 | Draft/Open | Its one-commit delta from #790's recorded base touches FADT parser/test. |
| #794 | a0c964004191df1a9ebe77d9d310d0d7cc17ee35 | d96fbe03875c3177109cad9e62fb0191e9b02cfa | Draft/Open | Exact branch CI passed, but 25 shared paths with #790 still require function/ABI reconciliation. |
| #796 | 7220e4de4ec901acf73b53e71f900c6bb95147d5 | #783 head 86836dc0c10d776863ae5a84ff02e088506f0b24 | Draft/Open | Exact branch Build/Boot and Security passed; several process/queue/resource paths are UP-only and are not portable unchanged. |
| #864 | 32cba11699ccf6d2be7bc7afbfb83aef027475a5 | 07110c98125262e51f2921e3c4b3544bfb71d138 | Draft/Open | Exact branch Build/Boot + Security passed; two independently live CPL3 threads make progress under timer preemption in ISO and Native BIOS QEMU. |
| #866 | 0d6b3f2b075ec61a0ffec980c42381cddd0bd1b3 | #864 head 32cba11699ccf6d2be7bc7afbfb83aef027475a5 | Draft/Open | Exact branch Build/Boot + Security passed; canonical fixed-vector namespace is present, but no AP-online scheduling claim follows. |
| #849 | 6d169b9ee95de3cca465596f34a907fa3ecdec17 | stale #790 head 803c4d4c4516c52b14f474dbb829bbe8c47f0ced | Draft/Open | Its separate reap_claimed byte duplicates the existing #790 reaping + registry-locked claim protocol; do not port it. |
| #850 | 7d3ae493c02e884c456e45de62195484b5a0798e | stale #790 head 803c4d4c4516c52b14f474dbb829bbe8c47f0ced | Draft/Open | Its Extended GAS width/offset/access-size guard and malformed-descriptor tests have been ported selectively into #790 while retaining #790 PM timer conversion helpers. |
| #851 | c3d666288c0baad215a991d828e9b81441d7d14c | 479c274d85e65f50f971623991a6d5dee97a1de0 | Draft/Open | Canonical APIC vector allocation policy is ported into #790 with a fixed SMP IPI at 0x7F. |

### Process attach / exit / unregister race — implemented and host-tested

- The previous process-object reservation was released after thread initialization acquired the thread-registry lock but before the process/thread publication transition was fully serialized. That was insufficient against process exit/state transition even if final unregister observed the reference count.
- #790 now exposes process_thread_attach_lock() / process_thread_attach_unlock(). The successful attach call verifies exact process registry membership plus active, non-quarantined, non-reaping state while retaining process_registry_lock for the full publication transaction.
- thread_initialize() follows the order process_registry_lock → thread_registry_lock → scheduler_queue_lock. It publishes the new thread registry node before releasing the process gate, in reverse lock order. Kernel-only threads do not acquire a process gate.
- process_exit() acquires the same process registry gate before checking and terminating process threads and retains it through ZOMBIE publication. Final unregister/reap already use this process registry gate and check thread registry ownership, so exit/attach/unregister cannot pass each other's admission window.
- tests/process_attach_race_test.c starts two host threads. The attach worker acquires the production process attach gate and waits; a competing worker calls the production process state transition and blocks behind a real outstanding process-registry ticket. The test-only ticket-waiter probe confirms the second ticket is actually queued before publication is released. It then verifies the attach-wins order, the registered thread preventing final unregister, successful unregister after thread removal, and the unregister-wins/stale-address rejection order.
- The current fixture links production kernel/process.c, kernel/object.c and kernel/thread.c. The race hook in thread.c and production thread_initialize() share the same thread_registry_publish_locked() insertion helper and take the actual static thread_registry_lock; the test holds the production process_registry_lock across that publish operation. Only privileged CPU/current-context services and final stack reaping are stubbed/wrapped. It is a barrier-controlled host race using both production registry locks and the production publish primitive; it does not run privileged stack allocation or prove AP-side process execution in QEMU.
- Exact #790 head c4e3dba021725534abc0af3803e12af146012c39 Build/Boot run 51765633602 and Security Architecture run 51765633545 both passed. The Build/Boot log explicitly emitted: process attach/unregister barrier race passed (production registry lock, both orderings).
- That run also passed kernel build, ProsenjitFS diagnostic, exFAT, ISO QEMU, reserved-LINT0 PM-timer scheduler handoff, four-vCPU AP hardware-startup test, and Native BIOS QEMU. Both QEMU observations returned 124 after their required markers because the workflow uses the bounded 30-second observation window; 124 is not a clean guest shutdown.
- The test closes the recorded attach-vs-unregister admission gap at source level. It does not prove AP-side process/thread creation or destruction; those entry points remain BSP-only and AP scheduling remains disabled.

### Canonical APIC vector reconciliation — implemented on this branch; fresh CI pending

The exact #790 branch now has kernel/include/apic_vectors.h and consumes it from kernel/include/apic.h. The canonical assignments are:

| Vector | Contract |
|---|---|
| 0x40 | Fixed LAPIC scheduler timer |
| 0x41 | Reserved future APIC keyboard slot; no APIC keyboard route enabled |
| 0x42–0x7E, excluding 0x4F | 60 dynamically allocatable device vectors |
| 0x4F | LAPIC error |
| 0x7F | Fixed system IPI; never a device/IOAPIC vector |
| 0x80 | Syscall |
| 0xFF | LAPIC spurious |

- apic_vector_is_allocatable() now governs allocation, IOAPIC redirection building, and device-handler admission. Timer, keyboard, error and system IPI vectors stay outside device ownership. Invalid redirection output is cleared.
- Handler-registered device vectors now fail closed on release even after software deactivation; safe reuse still requires source masking, all-CPU ISR/IRR drainage, and a handler-quiescence token.
- The timer LVT encoder now accepts only the fixed timer vector 0x40. The IDT installs canonical 0x40–0x7E stubs (including the architectural 0x4F error stub) and a separate 0x7F system-IPI gate. The retired 0xFE error gate is no longer installed.
- tests/apic_base_test.c covers the canonical device range, fixed-vector rejection, timer ownership, 0x7F exclusion, redirection clearing, handler-retirement refusal, timer-only LVT programming, and ICR encoding.
- scripts/classify_ci_changes.sh and scripts/test_ci_change_mapping.sh classify the new canonical-vector header as a kernel/boot-sensitive change.
- The system IPI callback is bounded, lock-free and local to the receiving CPU; it performs exactly one local LAPIC EOI. The four-vCPU QEMU startup test holds all APs concurrently inside the test-only NMI/IST rendezvous, then inside the fixed system-IPI callback, and checks one local IPI entry plus one EOI per AP. The APs remain in STARTING/offline state with null current-thread/process ownership before and after the test.
- The code changes above have not yet been validated by Build/Boot + Security on the current #790 head 5b5d26001672b05b926ba250b62102b52a7864d0; treat those exact-head gates as PENDING until the new workflows finish and their QEMU/test logs are inspected.

### FADT / PM timer dependency reconciliation

- #789 added a FADT Extended GAS guard for the actual 32-bit PM-timer read: width must be 32, bit offset must be zero, and AccessSize must be undefined/default (0) or DWORD (3). Invalid nonzero Extended GAS descriptors fail closed rather than silently falling back to the legacy block.
- That guard and malformed GAS tests were ported from #850 onto #790's existing PM-timer code. The #790 version intentionally retains its additional microsecond-to-tick conversion and wrap-safe elapsed-time helpers and their tests; #789's current FADT blobs are therefore not byte-identical to #790's.
- The stale #850 PR remains separate and Draft. The #790 source has both the GAS validation and its previous PM-timer scheduling helpers; final exact-head CI is still pending as noted above.

### Function-level #794 / #796 reconciliation status

- #794 directly overlaps #790 in 25 paths. Its legacy IRQ-exclusion/run-queue, thread stack teardown, object/destructor/handle, process lifetime lock, IPC/syscall continuation pin, address-space destroy and IRET/context-switch changes are not whole-file compatible with #790's ticket locks, thread lifetime seals, per-CPU ownership and address-space locking. Reconcile by function and frame ABI, not by bulk cherry-pick.
- #794's address_space_can_destroy() checks only the executing CPU's CR3. It does not supersede #790's need for an active-CPU address-space mask, generations and remote TLB shootdown/acknowledgement before reclamation.
- #796's DML branch includes valuable CPL3 session lifecycle, fault/timeout/restart and IPC reservation/page-pin fixes. Its queued-thread removal still uses local IRQ exclusion instead of #790's scheduler queue ticket lock; its process/handle resource snapshot is explicitly UP-only. Port only after conversion to the #790 ownership/lock protocol and a multi-vCPU regression.
- #864's two-live-CPL3 timer-preemption test is a validated separate increment. #866's canonical vector map is a separate validated port. Their green CI is not integrated #790 SMP-scheduler evidence and does not establish AP-online scheduling.

### v1.0 SMP acceptance gates still open

- APs are genuinely started by INIT/SIPI and execute private GDT/TSS/IDT, GS and APIC initialization. The current NMI/IST and maskable fixed-IPI concurrency test confirms their interrupt stacks/handlers execute concurrently under QEMU. Nevertheless AP online publication remains withheld: APs do not join scheduler queues, do not own running threads/processes, and remain unschedulable.
- The fixed 0x7F IPI currently has per-CPU entry/EOI accounting and a test-only rendezvous, not production reschedule/TLB/call-function work queues. No remote TLB shootdown generation/ack protocol or deferred page reclamation exists.
- The global run queue, process/thread registries, address-space CR3 residency and process/thread destruction are not validated for AP execution. Thread/process teardown remains BSP-gated. No process migration or cross-CPU wake/block acceptance is claimed.
- Two-live-CPL3 timer preemption is verified on #864's branch, not yet integrated into #790's scheduler/lifetime branch.
- #790/#794/#796/#864/#866 remain separate Draft PRs. Integrated exact-head Build/Boot + Security, multi-vCPU CPL3 scheduling, remote TLB shootdown, concurrent thread/process lifetime and complete v1.0 release acceptance remain pending.



## 2026-12-25 — production thread-registry race and first remote TLB shootdown path

**Latest #790 source head at this checkpoint:** `ee6949811f45a65c94561caa2fe8858d8f7c5099`. PR remains Draft/Open, unmerged, and based on the older #789 commit. No branch rebase, PR retarget, or merge occurred.

### Attach / unregister barrier test strengthened

- `kernel/thread.c` now has `thread_registry_publish_locked()`, used by normal `thread_initialize()` and by test-only `thread_test_publish_process_attachment()`.
- `tests/process_attach_race_test.c` links production `kernel/process.c`, `kernel/object.c`, and `kernel/thread.c`. It uses the actual `thread_registry_lock` and the same insertion helper as `thread_initialize()` while holding the production `process_registry_lock`. The production `thread_process_has_live()` check proves a published thread blocks final unregister.
- `scripts/build.sh` compiles the fixture with section GC and the explicit `PROS_PROCESS_TEST_HOOKS` / `PROS_THREAD_TEST_HOOKS` macros. Only privileged CPU/current-context services and the final `thread_reap_process()` stack teardown are stubbed/wrapped. The process attach, state transition, unregister, thread-registry lock, and publication primitive are production code.
- The barrier waits until the competing state-transition worker has obtained a ticket on the real process registry lock before releasing publication. It checks attach-wins and unregister-wins orderings, proves the published thread prevents unregister, removes it through the production thread registry, then verifies successful unregister and stale-address rejection.
- **Latest host fixture execution: NOT VERIFIED.** The previous exact #790 Build/Boot run at `c4e3dba021725534abc0af3803e12af146012c39` passed the older fixture, but the current version links `thread.c` and uses the real thread registry. It must be rebuilt and executed on this latest head before the review thread can be considered fully satisfied.

### Remote TLB invalidation / acknowledgement

- `kernel/include/tlb_shootdown.h` defines the fixed-IPI shootdown API. The caller holds the owning address-space lock and performs its own local `invlpg`; the API invalidates remote CPUs only.
- Per-CPU mailbox fields include `ipi_ready`, a single-flight busy flag, request/ack generations, target VA, and an invalidation counter. CPU-local validation rejects invalid readiness, malformed request state, unaligned request addresses, and idle mailboxes whose request and ack generations differ.
- The fixed `0x7F` IPI receiver loads the target CPU's request, performs `invlpg`, increments the local invalidation counter, and release-publishes the matching ACK. The dispatcher then issues exactly one local LAPIC EOI.
- `kernel_tlb_shootdown_mask()` checks canonical/page-aligned VA, current CPU IPI readiness/online status, target topology and IPI readiness, and the previous generation/ACK state. A bounded timeout or send failure leaves the mailbox busy so no later sender overwrites an unacknowledged request.
- `address_space_unmap_user_page()` clears the leaf PTE, invalidates locally, waits for generation-matched remote ACKs for every other CPU in `active_cpu_mask`, and only then unlinks the mapping and reclaims empty PT/PD/PDPT pages. On remote failure it restores the PTE, invalidates locally and retains mapping/page-table ownership for retry.
- New mapping publication remains restricted for remotely active spaces. Whole-space destruction still requires `active_cpu_mask == 0`; it is not enabled merely because unmap has a shootdown path.
- The four-vCPU AP fixture sends a real fixed IPI to each parked AP using an unmapped, page-aligned user VA in the kernel CR3. It verifies a new request generation, matching ACK, mailbox idle, one per-CPU `invlpg`, one IPI entry, and exactly one local EOI per AP. It explicitly checks APs remain offline and own no thread/process.
- **Limitations:** this validates the remote IPI→INV L PG→generation ACK path on actual AP interrupt contexts. It does not yet prove invalidation of a stale mapped user translation in a shared active address space, reclamation under multiple online CPL3 CPUs, PCID/generation handling, deferred TLB-free queues, or AP scheduler participation. Do not claim complete remote memory reclamation or AP-online SMP safety from the current test.

### Exact-head CI and release status

- The last Build/Boot failure is the pre-fix APIC host-test assertion on `9748666c98e23b6874efdf3e9ee21170c5d6394f`; the fixed-timer release return was corrected afterward. The later workflows shown in Actions are cancelled intermediate runs or no run attached to newer commits.
- GitHub currently exposes no Build/Boot or Security workflow run for `ee6949811f45a65c94561caa2fe8858d8f7c5099`. Therefore latest exact-head Build/Boot and Security are **NOT VERIFIED**. No result from the old failed head or earlier green parent is being reused.
- PR #790 remains Draft/unmerged. APs remain offline and unschedulable. Remaining v1.0 blockers include current-head host/build/QEMU validation, a mapped stale-TLB runtime test, production AP online publication only after scheduler/lifetime gates, remote TLB safe reclamation under live CPL3 address spaces, cross-CPU run-queue and process/thread teardown stress, and function/ABI-level integration of #794/#796.



### 2026-12-25 — unregister-first process attach race and current exact-head validation

- **Current source head:** `2a64aa8b57764ceb027ab568b0a9b7753a1dda19`. PR #790 remains Open/Draft/unmerged. Its base ref is still the CPU-topology-validation branch; no branch retarget or history rewrite was performed.
- `kernel/process.c` exposes test-only lock/unlock wrappers around the actual `process_registry_lock`; production lock implementation and production process admission/unregister paths remain under test.
- `tests/process_attach_race_test.c` now covers both serialized orderings:
  - **Attach wins:** attach owns ticket 0; process state transition queues behind it; the fixture waits until the real ticket lock shows contention, allows the production `thread_registry_publish_locked()` helper to publish, then confirms a live registry thread prevents final unregister until removed.
  - **Unregister wins:** the test holds the same production process-registry ticket lock, queues final unregister first, queues stale attach second, verifies ticket order from the production lock counters, and only then releases the lock. Unregister unlinks/releases the process before attach admission rechecks exact registry membership; attach must fail and no thread is published.
- The unregister-first fixture now releases its held lock and joins already-created workers on setup/timeout failures, avoiding a test-runner deadlock if a barrier cannot be reached.
- **Exact-head CI status:** no Build/Boot or Security Architecture run is currently associated with `2a64aa8b57764ceb027ab568b0a9b7753a1dda19`. The older run at `9748666c98e23b6874efdf3e9ee21170c5d6394f` failed its then-current APIC host assertion; a green Security result or a test run from an older head is not reused as evidence for this fixture. Keep the attach/unregister review thread unresolved until exact-head Build/Boot executes the strengthened host fixture.
- **Scope boundary:** even after this host race passes, APs remain offline. This test proves registry admission ordering, not live AP-side process creation, AP scheduler participation, remote stack reclamation, or two-live-CPL3 execution.

