# Native Spawn Implementation Log

## 2026-10-29 — Part 2 lifecycle gate

- Branch: `part2/native-thread-stack-lifecycle-20261029` (PR #307)
- Starting commit: `dd7dcd5592e98678554f9a2a747b1339ffacb77a` (`main`, Part 1 documentation merged as PR #306)
- Working tree: local source snapshot of the repository; Git metadata is unavailable in this workspace. The source snapshot was fetched from the repository default branch at the starting SHA. Branch publication and PR status are tracked separately in the final report.

### Baseline before code changes

- `make desktop-unit-test security-service-test && make` — **PASS**. Both host suites reported passed; complete ISO and native BIOS build completed.
- QEMU ISO boot, 20-second timeout — **PASS**. Expected timeout (124); all 37 workflow-required serial milestones were present.
- QEMU native BIOS boot, 20-second timeout — **PASS**. Expected timeout (124); all 41 workflow-required serial milestones were present.
- Baseline serial evidence is retained in `build/baseline-native-qemu.log`; the build and workflow scripts define the commands and required markers.

### Inspected interfaces and verified findings

Reviewed Part 1's `docs/FOUNDATION-AUDIT.md` and `docs/FOUNDATION-AUDIT-LOG.md`, `docs/NATIVE-SPAWN-CONTRACT.md`, `docs/PROCESS-LIFECYCLE.md`, process/thread/address-space/ELF/init sources, syscall ABI/dispatcher, paging/user-copy and heap code, tests, Makefile, and `.github/workflows/build.yml`.

- No public general spawn/exec syscall exists. Existing ELF boot test loads and enters a self-authored image through a dedicated CPL3 handoff; this is not a scheduler-created user thread.
- Before this change, `thread_init()` accepted an unchecked caller stack top and wrote a bootstrap frame there. Existing callers used static arrays; thread records were retained in a global registry after process wait, including records whose C storage was block-scoped.
- `process_wait()` already rejects a child with live/current threads and destroys its address space; the retained thread registry records and caller-owned stacks were outside that cleanup path.
- The shared IST1 interrupt path and incomplete per-thread CPL3 return/TSS stack ownership prevent safely implementing a general runnable user-thread spawn path here. No syscall number or competing process subsystem was added.
- The heap allocator is the existing kernel allocation interface. This change relies on its supervisor kernel-heap mapping; it does not assert hardware stack guards or per-thread memory protection.

### Code changes

- `thread_init()` now allocates a 16 KiB kernel stack from `kmalloc`, builds the existing kernel bootstrap frame on it, and records the owned base and size in `struct pros_thread`. Allocation failure returns before registry publication.
- Added `thread_reap_process()`. It preflights that all matching threads are dead, unqueued, and not using the current RSP, then unlinks records and releases their kernel stacks. Thread objects remain caller-owned and must remain alive until reaping.
- Added read-only reaping preflight for live/current/dead/queued/IPC-wait-channel state, and wired final `process_unregister()` to detach the registry records before process storage can disappear, after confirming the process is present in the registry. `process_wait()` preflights the owning reference count and thread records before irreversible cleanup, then copies the saved exit code only after successful unregister. This incorporates the stronger lifecycle constraints identified in open PR #156 without importing unrelated DML changes.
- Removed boot-test static stack arrays and updated the boot regression/workflow markers to require that process wait cleared the owned stack fields.
- Updated the native spawn and process lifecycle contracts to reflect what is implemented and the remaining CPL3 spawn gate.

### Verification

- Baseline results above are from before implementation and are not post-change evidence.
- Post-change host suites and full build: **PASS** (both host suites passed; ISO and native BIOS images produced). Post-change QEMU ISO boot: **PASS**, expected timeout exit 124 after milestones. Post-change native BIOS boot: **PASS**, expected timeout exit 124 after milestones. Workflow marker check: **PASS**, 37/37 ISO and 41/41 native BIOS markers, including the stack-reap regression and existing CPL3/IPC smoke test. Exact-head GitHub Actions for commit `5c1fd34974ddd8a822272e9aafdd0a53d5da2bb6`: Build/boot run #9009 (ID `40927529056`) **PASS**, including ISO and native BIOS QEMU steps; Security architecture run #8504 (ID `40927528759`) **PASS**. The final unregister ordering correction was included in that tested head.

### Limitations and next step

- No general native spawn/exec ABI; no proof of general CPL3 scheduled entry; no PE/Windows `.exe` support.
- Scheduler/registry synchronization is not SMP-safe. Kernel heap stacks have no guard pages, and thread object storage remains caller-owned.
- Next: resolve dedicated per-thread user interrupt/return-frame and TSS RSP0 ownership, establish scheduler synchronization, then design and test a minimal spawn ABI using the existing ELF loader before PE integration.

## Hosted CI refresh (2026-10-29)

- Pull request: [#307](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/307), ready for review, not merged.
- Exact PR head before this log refresh: `168d6d76600a03fe5837e1ac81ff7af33eb63a25`.
- Build/boot run #9011 (ID `40928122470`): **PASS**. Runner/toolchain, host-test, ISO build, ProsenjitFS diagnostic, ISO QEMU, and native BIOS QEMU steps all succeeded.
- Security architecture run #8506 (ID `40928122325`): **PASS**.
- The repository source work and local verification are complete for this stack-ownership slice. Full Part 2 general spawn/exec remains incomplete because the current architecture does not safely schedule a general CPL3 entry; this blocker and the next prerequisite are documented above.
- Next session: review the final PR diff/status, continue resolving per-thread CPL3 interrupt/return-frame and TSS RSP0 ownership, then implement/test spawn only after that foundation is safe. Do not claim PE/Windows `.exe` execution.


## 2026-11-08 — Per-thread TSS RSP0 ownership foundation (PR #491)

- Starting main commit: `05fdcd8561327ca1122626378297edae4be56565`.
- Added `cpu_set_kernel_stack()` and `cpu_get_kernel_stack()` assembly accessors for the long-mode TSS RSP0 field. The setter rejects null and non-16-byte-aligned values.
- Added scheduler-side validation that a selected thread owns a sufficiently sized, overflow-safe, 16-byte-aligned kernel stack in the canonical high-half kernel-heap range before publishing its top as RSP0.
- Both cooperative and interrupt-frame scheduling paths update RSP0. Address-space-switch failure restores the previous thread's RSP0; idle/detach and current-thread termination restore the bootstrap RSP0.
- `thread_reap_process()` now refuses to release a thread stack while its top remains published in TSS RSP0. Added QEMU regressions for setter validation, cooperative and interrupt-frame scheduler switches, failed-CR3 rollback, and active-TSS-stack reap refusal. Required markers are checked for ISO and native BIOS boots.
- Exact PR head `52d63882899c26698b73f99dcf892b5a306ff243`: Build and boot-test run #9936 (ID `42463797357`) **PASS**, including host tests, timer IRQ assembly invariants, ISO build, ProsenjitFS/exFAT diagnostics, ISO QEMU boot, and native BIOS QEMU boot. The log contains the TSS setter, cooperative switch, interrupt-frame switch, CR3 rollback, and active-stack reap markers for both ISO and native BIOS boots. Security architecture run #9433 (ID `42463797363`) **PASS**.

### Limitations and next step

- This is only TSS RSP0 ownership plumbing. The `INT 0x80` IDT gate still uses shared IST1; syscall frames can still reside on that shared stack.
- `pros_interrupt_frame` still represents the CPL0 three-word IRET tail; user RSP/SS are not yet part of the scheduler frame contract.
- No scheduler-created CPL3 thread, general spawn/exec syscall, CPL3 timer preemption, SMP scheduler locking, or Windows/Linux application compatibility is implemented by this change.
- Next: design and test a stable per-thread syscall/exception entry frame, move user syscall entry from shared IST1 to a per-thread entry stack only after bootstrap handoff is safe, then add CPL3 RSP/SS save/restore and a scheduler-owned first-user-entry frame. Keep CPL3 timer preemption disabled until those invariants pass.


## 2026-11-14 — Transactional process wait/reap hardening (PR #642)

- Branch: `phase1/transactional-wait-reap-20261114`.
- The source audit found that the previous wait path could close handles and destroy the address space before final thread-stack/TSS validation. A late failure could leave a ZOMBIE with partially released resources.
- Added full read-only preflight for the user page-table subtree, active CR3, table ownership, leaf-page uniqueness, owned-page list integrity and duplicate ownership records. Temporary physical-page bitmaps detect aliased page-table nodes across different branches and duplicate user-page mappings; local interrupts are disabled while the scratch bitmaps are in use.
- Added complete handle-table preflight for slot metadata, object type/lifetime, rights and per-table reference counts. `handle_table_close_all()` validates before its first close.
- Strengthened thread reaping checks for dead/unqueued/non-waiting state, every guarded kernel stack mapping, TSS RSP0 and current RSP. Stack release occurs before registry unlinking.
- Serialized process exit, wait, unregister and resource release with interrupt-state preservation under the existing single-CPU model. Child self-handles are allowed; external process-object references prevent reaping.
- Added QEMU regressions for external/self process references, active TSS stack, malformed second thread stack, active target CR3, corrupt handle refcount, retry safety, duplicate owned-page metadata and cross-branch page-table aliasing.
- Exact tested head: `081f57b8368c53b3c1abc8341376fcdac305dad4`. Build and boot workflow run ID `43630379873` **PASS**; security architecture workflow run ID `43630379868` **PASS**. ISO build, ISO QEMU boot and native BIOS QEMU boot passed. QEMU watchdog exit status 124 was expected after the required boot/self-test markers were observed. The selected runner was GitHub-hosted fallback, not the local runner.
- This is one Phase 1 hardening slice only. General spawn/exec, scheduler-created CPL3 launch, complete user-frame handoff, CPL3 timer preemption and SMP synchronization remain incomplete.

## 2026-11-15 — SYS_EXIT trampoline ABI alignment hardening (PR #642)

- Source audit found that the `isr128` internal-exit branch called
  `paging_switch_kernel()` directly after restoring the saved user GPRs.
  That point does not provide the SysV x86-64 C-call stack alignment.
- `process_exit()` has already switched the exiting process to the kernel
  address space before it publishes the internal exit sentinel. Removed the
  redundant direct call from the interrupt stub.
- The stub now switches to the 16-byte-aligned bootstrap stack and CALLs the
  assembly `user_mode_exit_trampoline`. That trampoline retains its own
  stack reset and aligned C calls, which are also needed by the exception
  exit path.
- Extended `scripts/test_timer_irq_assembly.sh` to require bootstrap-stack
  activation before the trampoline call and reject a direct unaligned
  `paging_switch_kernel` call in the ISR exit block.
- Source and test-script contents were cross-checked at the latest commit.
  Exact-head assembly/build/QEMU and Security CI are still required; this
  source review does not claim a runtime PASS.

- Follow-up test audit found that the mismatched owned-page unmap regression
  restored its corrupted physical-address field before calling unmap, so it
  did not actually exercise the rejection path. Corrected the test to keep
  the mismatch through the unmap attempt, verify failure/list preservation
  before dereferencing the record again, then restore metadata and verify the
  original mapping and allocation remain intact. Runtime execution remains
  pending exact-head CI.

- The first exact-head QEMU run exposed a remaining regression-fixture mistake:
  the test restored the ownership record after the destroy-preflight probe but
  did not re-corrupt it before the subsequent unmap probe. The runtime therefore
  exercised a matching unmap and correctly failed the expected-rejection check.
  The fixture now reintroduces the mismatched physical address immediately
  before unmap, seeds the output parameter with a sentinel, and verifies both
  the output and ownership list remain unchanged on rejection. Re-run Build/QEMU
  and Security checks on the corrected head before accepting this test.


## 2026-11-16 — Thread-stack release and registry integrity audit (PR #642)

**Scope:** source-only audit of thread-stack allocation/release, page-table walkers, physical-page release, and every thread-registry traversal. No source code was changed in this checkpoint.

### Confirmed source findings

- `thread_kernel_stack_allocate()` reserves a stack-slot bit before allocating/mapping four independently allocated pages. Its rollback calls the void `paging_unmap_page()` and `physical_page_free()` helpers, then clears the slot bit without proving that every mapping/page was actually released.
- `thread_kernel_stack_release()` has the same observability gap: after a one-record validation it calls void unmap/free helpers, clears page metadata as it goes, and returns success without a checked all-pages commit.
- `paging_unmap_page()` silently returns for invalid/missing mappings and does not require the leaf PTE to match the expected physical page. `physical_page_free()` silently ignores invalid, unmanaged, or already-free pages. The existing contiguous-free helper has all-or-nothing validation, but stack pages are independently allocated and need not be contiguous.
- `paging_translate()` and `paging_unmap_page()` dereference intermediate page-table addresses after checking PRESENT, without first proving those pages are allocator-owned, aligned page-table pages. Therefore the current stack validator cannot claim safety against arbitrary corrupted page-table pointers.
- Thread-registry traversals in initialization, live-thread checks, reapability, unpublished abort, process reap, and kernel-thread reap are not consistently bounded or cycle-checked. A corrupted cycle can hang a preflight before it has a chance to reject the registry.
- `thread_manager_init()` currently clears run-queue/current/registry state and the stack-slot bitmap without first proving that no live ownership state exists.
- `thread_init_user()` calls the common initializer, which publishes the NEW thread in the registry, before it fills the CPL3 interrupt frame. The spawn wrapper currently excludes local interrupts, but the public constructor does not itself enforce or document that publication boundary.

These are source-confirmed integrity/observability gaps. They do not establish that the normal boot path currently leaks a page or fails.

### Required next implementation slice

1. Define checked, expected-PA page-unmap preflight/commit operations that authenticate every intermediate page-table page before dereferencing it.
2. Define all-or-nothing non-contiguous physical-page batch-free preflight/commit operations; reject duplicate, unaligned, unmanaged, or already-free entries before changing allocator state.
3. Build one complete stack release plan covering all target stacks, mappings, physical pages, TSS RSP0/current RSP, and slot ownership. Do not clear page/slot/thread ownership metadata until the complete release commit is proven complete.
4. Use the same release contract for allocation rollback, unpublished-thread abort, process-thread reap, and kernel-thread reap. Keep a slot reserved or quarantine it if cleanup cannot be proven complete.
5. Introduce a bounded, read-only registry snapshot/validator (maximum 64 stack-owning slots), reject repeated nodes/cycles/over-limit chains, and compare stack slot, virtual range, and all four physical pages across the entire registry, including kernel threads and other processes.
6. Enforce a quiescent single-CPU lifecycle boundary across stack-slot reservation, mapping, thread-field initialization, frame construction, registry publication, validation, and release. Keep SMP explicitly unsupported.
7. Make `thread_manager_init()` reject non-empty queue/registry/current/slot state instead of silently clearing ownership.
8. Add rejection tests for cycles, cross-owner aliases, bitmap/registry disagreement, missing or mismatched PTEs, already-free pages, and failure on a later target with zero earlier mutation. Add success controls for multiple distinct stacks and exact allocator/registry restoration after allocation rollback.

### Verification and status

- Inspected PR branch `phase1/transactional-wait-reap-20261114` at `1fa1687ad870a406faa0c3de208699d9c5d9e41d`, including `kernel/thread.c`, `kernel/paging.c`, `kernel/memory.c`, `kernel/process.c`, relevant headers, and the current process-spawn contract.
- Existing exact-head Build/boot workflow run `43742860484` and Security architecture workflow run `43742860533` are reported **success** for that head. The combined-status endpoint returned no status contexts; the Actions run records report both completed successfully.
- No new build, QEMU, host test, source commit, or merge was performed for this audit entry.
- PR #642 remains open and unreviewed. Phase 1 remains incomplete; do not merge or begin Phase 2 until the thread-stack transaction dependencies, argv/envp content assertions, and all required exact-head checks are closed.


## 2026-11-16 — Checked non-contiguous stack-page release implementation

- Added `physical_page_free_batch()`: a bounded (1–64 page), non-contiguous release API. It validates alignment, managed/allocated state, and duplicate physical addresses across the entire batch before changing allocator bitmaps or free-page accounting.
- Added allocator self-test coverage for successful multi-page release, duplicate-address rejection, and misaligned-member rejection. Rejection cases assert that neither page nor free-page accounting changes.
- Added `paging_unmap_pages_expected()`: a bounded expected-PA unmap operation. It validates all VA/PA pairs, rejects duplicate VAs/physical pages, authenticates the kernel PML4 and every intermediate page-table page as allocator-owned before dereferencing, and validates all leaf PTEs before clearing any of them.
- Added `paging_query_physical_checked()` and moved kernel stack guard/data mapping validation to checked page-table walks rather than the unchecked legacy translation helper.
- Updated stack allocation rollback and stack release to use the checked batch operations. Interrupts are excluded across stack release and allocator batch-free on the current single-CPU model. If rollback cannot prove cleanup, its slot remains reserved rather than being recycled.
- Source changes are on PR #642 branch `phase1/transactional-wait-reap-20261114`. Exact latest commit at this log update: pending final verification.
- These are source changes and self-test additions only. No compiler, host-test, QEMU, BIOS boot, or Security PASS is claimed until the exact-head required workflows complete.
- Remaining Phase 1 work: bounded whole-registry snapshot/cycle and cross-owner alias validation; fail-closed thread-manager initialization; publication boundary for complete CPL3 frames; argv/envp byte-content assertions; full transactional spawn/wait/reap regression matrix.


## 2026-11-16 — Checked stack release and bounded registry hardening (PR #642)

- Added bounded `physical_page_free_batch()` for up to 64 distinct non-contiguous pages. It validates alignment, managed/allocated state, and duplicate addresses before any allocator bitmap/free-count mutation. Physical-memory self-tests cover successful batch release, duplicate rejection, and misaligned-member rejection with unchanged state on rejection.
- Added `paging_unmap_pages_expected()` for up to 64 unique kernel VA->expected-PA pairs. It validates every pair before clearing any PTE, rejects duplicate VAs/physical pages, and checks that the kernel PML4 and each intermediate table page are allocator-owned before dereferencing them.
- Added `paging_query_physical_checked()`; thread stack guard/data mapping validation no longer relies on the legacy unchecked `paging_translate()` walk.
- Thread stack allocation rollback and release now use checked batch unmap/free. Interrupts are excluded over stack release on the supported single-CPU model. If cleanup cannot be proven, the slot is retained and marked quarantined rather than recycled.
- Added a bounded global registry validator: at most 64 stack-owning nodes; repeated nodes/cycles, duplicate slots, cross-thread physical-page aliases, invalid stack ownership, and slot-bitmap/registry disagreement are rejected. Lifecycle traversals and statistics validate before walking the registry.
- `thread_manager_init()` now fails closed if run queue, current thread, registry, live slot, or quarantined slot state is present; it no longer clears ownership.
- Added thread self-tests for a registry cycle, a physical-page alias, and manager reinitialization preserving live ownership.
- Updated `scripts/test_kernel_stack_guard.sh` to assert the checked translation and batch release contract rather than obsolete unchecked/one-page operations.
- First Build run exposed the stale source-invariant script; after updating it, the next Build run exposed a missing closing brace in the allocation rollback block. Both were corrected.
- Exact tested source head: `1f4d2c9ed249855878234a436741dfee926af171`. Build/boot workflow run `43865301602`: **PASS**, including warnings-as-errors kernel build, physical-memory/paging/thread self-tests, ISO QEMU boot and native BIOS QEMU boot. Security architecture workflow run `43865301636`: **PASS**. Both runs used the GitHub-hosted fallback; local runner was not selected.
- Still incomplete: enforce the interrupt-exclusion/publication contract inside the public thread constructors so the CPL3 initial frame is complete before registry visibility; finish argv/envp byte-content assertions and full wait/reap failure-injection coverage. SMP remains unsupported. Do not mark Phase 1 complete or merge PR #642 until these remaining gates are closed and exact-head checks pass.


## 2026-11-17 — Phase 1 gate reconciliation and remaining wait/reap matrix

**Scope:** read-only cross-check of the current PR head `93df13538bd0c60c181a506cb25b763b5af6a156` against the Phase 1 exit gate. This entry reconciles older pending notes with the implementation now present in the source; it does not claim that Phase 1 is complete.

### Gates confirmed present in source

- Public `thread_init()`, `thread_init_kernel()`, and `thread_init_user()` each save the incoming interrupt flags, execute the common constructor with interrupts excluded, and restore the original flags on return.
- `thread_init_user()` validates the user entry mapping and writable stack endpoint, zero-initializes the complete saved interrupt frame, sets the CPL3 selectors and IRET tail, and passes that frame into `thread_initialize()`.
- `thread_initialize()` allocates and initializes the kernel stack and all thread fields, copies the optional user frame into thread-owned storage, and writes the registry link only as its final publication operation. The constructor therefore does not expose an incomplete CPL3 frame through the registry.
- `process_spawn_internal()` independently holds the process lifecycle interrupt exclusion across ELF loading, user-thread construction, process registration, and final enqueue/publication. Rollback remains staged across loader, thread, process-registry, and run-queue failures.
- `pros_elf_selftest()` now performs byte-content checks for both argv strings and the environment string, in addition to argc, argv terminator, envp terminator, pointer bounds, and stack alignment. The check reads the actual mapped user stack rather than trusting only the loader's return values.
- The process wait path has read-only preflight for process-registry integrity, handle-table teardown, address-space destruction, and thread reapability before releasing resources. Existing tests cover invalid parent/child relationships, process-list cycle rejection and retry, child exit status, external/self object references, active CR3/TSS stack, malformed thread stack, corrupt handle reference counts, duplicate ownership metadata, and selected teardown retry cases.

### Remaining Phase 1 work — do not close this gate yet

The full wait/reap failure-injection matrix is not yet demonstrated. Extend it to inject a failure at each independently fallible preflight/commit boundary and assert, for every rejected attempt:

1. the zombie remains registered and retryable;
2. the caller's exit-code output remains unchanged;
3. handle slots, object reference counts, and rights metadata remain unchanged;
4. address-space root, page-table ownership, leaf mappings, and owned-page records remain unchanged;
5. thread registry, run-queue links, TSS RSP0, current RSP, stack-slot bitmap, quarantine bitmap, and all stack pages remain unchanged;
6. a subsequent retry after removing the injected fault reaps exactly once and restores allocator/object/registry accounting.

The tests must include a late-target failure after earlier targets have passed read-only validation, proving zero earlier mutation. Do not introduce production-only unsafe mutation hooks; use narrowly scoped test-only fault injection or corruption fixtures with guaranteed restoration. Also continue auditing whether the commit phase can fail after the aggregate read-only preflight; if so, make the teardown staged/retryable or strengthen the commit contract rather than assuming the preflight guarantees success.

### Verification snapshot

- Current PR: `#642`, branch `phase1/transactional-wait-reap-20261114`, base `main`.
- Source head reviewed: `93df13538bd0c60c181a506cb25b763b5af6a156`.
- Build and boot-test workflow run `43890281647`: **success** for this exact head.
- Security architecture workflow run `43890281631`: **success** for this exact head.
- These workflow results are the current exact-head evidence; no additional runtime run was performed as part of this source/documentation reconciliation.
- PR #642 remains open and unreviewed. Phase 1 remains incomplete; do not merge it or start Phase 2 until the complete wait/reap failure-injection matrix and all exact-head checks pass.


## 2026-11-17 — local-runner CI recovery and wait/reap matrix checkpoint

**Branch head:** `fe684621a527994fe2c7b4966afa7d8462a672f9` (`phase1/transactional-wait-reap-20261114`).  
**PR:** #642, open and unmerged.

### CI runner correction and verification

- The previous runner selector silently chose GitHub-hosted fallback when `RUNNER_STATUS_TOKEN` was absent. The Build and Security workflows now select the self-hosted `[self-hosted, linux, x64]` runner directly; a missing local runner will queue rather than silently fall back.
- Build and boot-test run [`44062761710`](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44062761710): **success**. Actual runner name: `office`, machine: `debian`.
- Security architecture run [`44062761646`](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44062761646): **success**. Actual runner name: `Office1`, machine: `debian`.
- Both PR workflows checked out the generated PR merge ref `39772fad5cfcb4d275bed79a5ba0ad1161b3c31b`, which includes branch head `fe684621a527994fe2c7b4966afa7d8462a672f9` against base `aad3c14c0814a542a27c2a86096c768e7b9bda99`. The run metadata is associated with the branch-head commit; the build log records the merge-ref checkout.
- Build log contains successful markers for process wait/reap full-preflight retry, thread-stack reap and TSS guard, scheduler rollback, native user-process launch/exit/wait/reap, ProsenjitFS format/mount/allocation/journal/recovery, storage, USB Mass Storage, and xHCI tests.
- The native BIOS QEMU invocation ended with timeout exit status 124 after the serial log emitted the required regression markers. The workflow itself concluded **success**. Preserve this distinction: required workflow checks passed, but the QEMU timeout is visible in the raw log and must not be described as a clean zero exit.
- The workflow's previous missing-`mkfs.exfat` dependency gate was removed from the generic prerequisite loop; formatter-specific coverage still needs to be reviewed against the actual later exFAT test/setup steps.

### Source cross-check at this branch head

- `process_wait()` aggregates process-list membership/cycle validation, self-handle reference accounting, handle-table close preflight, address-space destroy preflight, current-process exclusion, and thread reapability before its first destructive operation.
- The added wait/reap regression independently corrupts the reserved handle slot and address-space root, verifies rejection with unchanged exit-code sentinel, zombie state, object refcount and process-list membership, restores each fixture, then verifies successful retry and final resource/object release.
- The global thread registry validator is bounded by the 64-slot allocator and rejects repeated nodes/cycles, duplicate stack slots, cross-thread physical-page aliases, and slot/registry bitmap disagreement. Existing thread self-tests exercise a registry cycle and physical-page alias.
- Aggregate spawn rollback preflight and bounded run-queue validation remain present in source.

### Remaining gates — Phase 1 is not complete

- Expand wait/reap corruption coverage beyond the two new independent wait fixtures: prove zero mutation for run-queue endpoint/link corruption, thread registry corruption, TSS/current-RSP/stack ownership failures, handle metadata/refcount/rights faults, address-space page-table/owned-page faults, and late-target failure after earlier targets pass preflight.
- Snapshot and compare all relevant handles, rights, reference counts, process/thread registry links, run queue, PTEs, physical allocation ownership, stack-slot/quarantine bitmaps, and exit-code output for every rejected attempt; then verify exactly-once retry.
- Reconcile the raw QEMU timeout with the boot harness contract and ensure the expected completion marker is emitted before timeout. Do not silently relabel exit 124 as a clean emulator exit.
- Complete the remaining PMM/VMM transactional heap-growth and panic/fault-detection audits.
- PR #642 remains open and unmerged. These two successful workflows do not close the remaining Phase 1 gates and do not authorize merge or Phase 2.

## 2026-11-17 — transactional wait/reap exact-head verification

**Tested source head:** `e33b1f80f02796ee4c7c2d88b8fc5d602e8d2e50` on PR #642.

### Exact-head CI evidence

- Build and boot-test workflow run [`44067056952`](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44067056952): **success**.
- Security architecture workflow run [`44067057110`](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44067057110): **success**.
- The Build job ran on the self-hosted runner `office` (Linux/Debian) and verified that the PR merge checkout's second parent was exactly the tested branch head `e33b1f80...`.
- The warnings-as-errors kernel build, ProsenjitFS block-init diagnostic, exFAT formatter check, ISO QEMU boot and native BIOS QEMU boot steps all completed successfully.
- Both QEMU invocations ended with timeout status 124 after the required serial milestones were emitted. The harness explicitly accepts 124 as its bounded observation timeout; this is **not** described as a clean QEMU exit status 0.
- The logs contain the corrected kernel heap deep-invariant marker, cooperative-scheduler TSS RSP0 marker, ProsenjitFS format/mount/allocation/journal/recovery marker, native spawn exit/wait/reap transaction marker, and CPL3 user-mode/IPC marker for both ISO and native BIOS boot paths.
- The native BIOS debugcon phase trace file **was created** in run `44067831089`; the job log prints the complete port-`0xE9` trace, beginning `123ABCD` and ending `FG`. This verifies stage-1 entry, stage-1 disk-read/jump markers, stage-2 E820/load milestones, repeated protected/real-mode kernel-copy transitions, and the final protected-mode handoff marker. Native BIOS serial milestones also passed; QEMU ended with accepted timeout status 124.

### Source cross-check

- Re-read `process_wait()`, `process_unregister()`, `process_release_resources()`, thread-registry/run-queue validation, `thread_process_reapable()`, `thread_reap_process()`, `thread_kernel_stack_release()`, `physical_page_free_batch()`, `paging_unmap_pages_expected()`, and address-space destruction preflight/commit.
- The aggregate wait preflight is present before the first destructive operation. It checks process-registry integrity and exact membership, self-handle reference accounting, current-process exclusion, complete handle-table close preflight, address-space destruction preflight, and thread reapability.
- Thread reapability validates the bounded global registry and run queue, excludes current/live threads, and validates dead-thread state, queue membership, guarded stack mappings, physical-page allocation, TSS RSP0 and current RSP before release. Stack unmapping validates the full expected-PA batch before clearing PTEs; physical batch-free validates all pages before changing allocator bitmaps.
- No new confirmed source defect was established by this read-only cross-check. The commit path still needs the broader late-target fault-injection proof described below; do not infer arbitrary-corruption or SMP safety from the current single-CPU preflight design.

### Remaining Phase 1 gates

- Complete the wait/reap failure-injection matrix at every independently fallible preflight/commit boundary, including a late-target failure after earlier targets have passed validation.
- For each rejected attempt, snapshot and prove unchanged caller exit-code output, zombie/process registry membership, handles/rights/object references, address-space root/page-table ownership/leaf mappings, thread registry/run queue, TSS RSP0/current RSP, stack-slot/quarantine bitmaps and all owned stack pages; then prove exactly-once successful retry after restoring the fixture.
- Finish the remaining PMM/VMM transactional heap-growth and panic/fault-detection audits.
- PR #642 remains open and unmerged. Phase 1 remains incomplete; do not merge or begin Phase 2 until these gates and exact-head required checks are closed.


## 2026-11-17 — correction and PMM/VMM heap-growth audit

- Corrected the preceding exact-head verification entry after re-reading the complete Build job log: run `44067831089` **did create** `build/native-qemu-debugcon.log` and printed the complete port-`0xE9` trace (`123ABCD...FG`). The earlier missing-file interpretation was incorrect. Debugcon phase coverage is verified for this run; serial milestone validation passed on both ISO and native BIOS paths, and native BIOS QEMU ended with the accepted timeout status 124.
- Re-read `kernel/heap.c` growth/rollback, `kernel/paging.c` map/unmap, and `kernel/memory.c` allocator batch-free contracts at source head `0320a313f95f788e9ff0c99ead76d9aacea23cc2`.
- Heap growth keeps `heap_end` uncommitted until a new block is linked. On a partial mapping failure it resolves and validates each mapped VA->PA pair, unmaps the complete bounded batch, then frees the corresponding physical pages. If either rollback proof/commit fails, it sets `heap_growth_poisoned` and fails closed rather than allowing later allocations to reuse uncertain state.
- The exact-head Build run `44067831089` passed the kernel warnings-as-errors build and the heap deep-invariant self-test in both ISO and native BIOS QEMU serial logs, including the forced partial-growth rollback and fresh-extension retry.
- No new confirmed PMM/VMM heap-growth defect was established by this source cross-check. Remaining coverage should include page-allocation failure before the first map, mapping failure with a partially created page-table hierarchy, rollback rejection caused by a corrupted late VA->PA pair, and proof that poisoned heap state rejects all subsequent allocations without modifying allocator or heap metadata.
- This is an audit checkpoint, not a claim that every possible allocator/page-table corruption or hardware failure is covered. PR #642 remains open and unmerged; Phase 1 remains incomplete.


## 2026-11-17 — wait/reap regression and exception-path source audit

- Re-read `kernel/process.c`, `kernel/thread.c`, `kernel/kernel.c`, `kernel/idt.asm`, and `kernel/crash_record.c` at source head `2a560125a8b2667de7a4d28b0ca30b85da4e70c1`.
- Correction to the earlier remaining-gates wording: a late-target multi-thread rejection test already exists in `kernel/kernel.c`. It corrupts the second process-owned thread's first stack-page record, calls both `process_wait()` and `thread_reap_process()`, checks that the first and second stack descriptors/registry links, process state/registry membership, address-space root, handle, object reference count, TSS RSP0 and caller exit-code sentinel remain intact, restores the second page record, and later exercises successful process reap. This is useful existing coverage; do not duplicate it blindly.
- `thread_kernel_selftest()` already injects a registry self-cycle, an intra-thread duplicate physical stack page, invalid run-queue endpoints/links, and a queue cycle, restoring each fixture. `process_selftest()` already injects a process-list cycle and retries after restoring it. The run-queue wait helper also routes malformed endpoints through the real `process_wait()` preflight.
- The existing tests do not yet constitute the complete requested snapshot matrix: they do not explicitly snapshot every stack-slot and quarantine bitmap word, every owned physical page's allocator bit, all page-table ownership metadata, or all unrelated queue links for every late-target failure. Cross-thread physical-page alias and duplicate-slot validator conditions are present in source, but a dedicated end-to-end wait/reap rejection-and-retry fixture for each is not established by this audit. Treat those as targeted remaining coverage, not as confirmed defects.
- Exception path audit: IDT setup assigns NMI to IST1, double fault to IST2, and page fault to IST3. `exception_dispatch()` has a nested-entry guard that disables interrupts and halts; ordinary exceptions update counters/last-vector/RIP, report vector/error/RIP/CR2 over serial, stage a crash record (capture-only), and record health telemetry. A usercopy page fault follows the fixup path, clears its active marker, adjusts saved RIP, clears the dispatch guard and returns. Other unhandled exceptions display a VGA fatal message and halt.
- Crash-record persistence is intentionally not performed from exception context: `exception_dispatch()` calls `pros_crash_record_capture()`, while `pros_crash_record_flush_pending()` performs block-device write/flush. A repository code search for `pros_crash_record_flush_pending` returned only its declaration and implementation (the other references are inside the crash-record self-test); no production call site was found on the default branch. This is a concrete persistence-integration gap to resolve: add/identify a safe non-fault-context caller, then verify pending-record durability and retry after storage errors. Do not move block I/O into the exception handler.
- No source code was changed in this audit. This is a source-coverage checkpoint only; no build or runtime test was run for this docs update. PR #642 remains open/unmerged and Phase 1 remains incomplete.


## 2026-11-18 — cross-thread stack-alias regression and wait/reap coverage review

**PR:** #642 — `phase1/transactional-wait-reap-20261114`  
**Reviewed source head:** `34ea7ba851cfb217f961d56f65a7406506a49697`  
**Scope:** read-only source review of the newest alias regression, process wait preflight, and current exact-head CI evidence.

### Exact-head CI

- Build and boot-test run [#44260473712](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44260473712): **success**.
- Security architecture run [#44260473711](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44260473711): **success**.
- Both runs are associated with the reviewed commit SHA above. This verifies the required hosted workflows for this head; it does not replace the additional targeted wait/reap regression below.

### Source review result

- The latest `thread_kernel_selftest()` addition creates a second otherwise-valid kernel thread stack, replaces one mapped page with the first thread's physical stack page, verifies that each per-thread stack validator still accepts its own metadata/mapping, and verifies that the global registry validator rejects the cross-record physical-page alias. It then restores an independently allocated page and reaps the fixture on the normal path.
- This closes the previously identified **registry-level pairwise alias branch test**. It is stronger than merely duplicating a stack-slot index because the two stack records and mappings are independently valid before the global alias check.
- `process_wait()` still correctly runs the aggregate read-only gates before releasing resources: self-handle reference accounting, process registry validation, handle-table close preflight, address-space destroy preflight, and thread-process reapability.
- The existing process wait/reap corruption fixtures cover external process-object references, malformed run-queue endpoints, active TSS RSP0/current stack, malformed later-thread stack metadata, active target CR3, bad handle-object refcount, and corrupted owned-page metadata. They preserve representative process state, registry links, resource handles/refcounts, and the caller's exit-code sentinel, then restore fixtures and reach a successful final reap.

### Remaining targeted coverage (not confirmed source defects)

- The new cross-thread alias test is currently a **thread-registry self-test**, not an end-to-end `process_wait()` rejection/retry fixture. Add a focused process-owned two-thread fixture that aliases a mapped physical stack page while preserving each per-thread mapping check, invokes both `process_wait()` and `thread_reap_process()`, proves rejection with no teardown, restores the original mapping/metadata, and then proves exactly-once successful reap.
- Extend zero-mutation snapshots to explicitly include the stack allocator's allocation/quarantine bitmap words and physical allocator ownership for every stack page in the late-target rejection case. Existing checks cover important descriptors and links but do not explicitly compare every one of these global metadata words.
- Continue the separate PMM/VMM failure-injection and crash-record persistence integration gates documented above. Do not move storage I/O into exception context; identify a safe deferred flush caller.

### Disposition

The latest exact-head Build and Security workflows pass, and the cross-thread alias validator now has a dedicated registry-level regression. **Phase 1 remains IN PROGRESS / NOT EXIT-GATE COMPLETE.** PR #642 remains open and unmerged. Do not merge or begin Phase 2 until the end-to-end alias wait/reap rejection-and-retry fixture, remaining global ownership snapshots, and all other Phase 1 gates are reviewed and pass on one exact head.


## 2026-11-18 — Native spawn rollback and initial-stack work package verified

**Reviewed PR head:** `646388874996d60dc6bfc88457d5d5f26354273a` (documentation reconciliation commit follows this source head).

### Source and regression evidence

- `kernel/process.c`: `process_spawn_internal()` keeps construction non-runnable until ELF loading, argv/envp stack construction, initial user-thread setup, process registration, and final queue publication. Deterministic failpoints 1–5 cover address-space initialization, post-loader construction, thread/kernel-stack creation, process registration, and queue publication. Failpoints 6–7 deliberately reject aggregate rollback preflight before mutation for unpublished and registered/queued children; the self-test restores the injected invariant and retries cleanup.
- `kernel/elf_loader.c`: `pros_elf_selftest()` checks the mapped initial stack's argc, argv/envp NULL terminators, pointer bounds, 16-byte alignment, and exact NUL-terminated bytes for both arguments and the environment string.
- `kernel/kernel.c`: the scheduler-created child fixture independently checks the actual child stack's argc, argv/envp terminators, pointer bounds, alignment, and exact `/init`, `elf-runtime`, and `PROS_ELF_RUNTIME=1` bytes before the CPL3 handoff. The boot path also verifies scheduler handoff rollback, SYS_EXIT(42), and parent exit/wait/reap.
- This closes the prior argv/envp-content assertion gap and the spawn-construction/rollback stage coverage gap. It does not prove arbitrary hardware-failure recovery or every possible cleanup fault after a commit preflight.

### Exact-head workflow verification

- Build and boot-test: [run 44292223796](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44292223796) — **success**.
- Security architecture: [run 44292223802](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44292223802) — **success**.
- The Build workflow's merge-checkout verification step passed for PR head `646388874996d60dc6bfc88457d5d5f26354273a`; the generated merge checkout was `ede5bb6`.
- ISO QEMU and Native BIOS QEMU both emitted the required spawn rollback, argv/envp verification, scheduler-created CPL3 launch, SYS_EXIT, and exit/wait/reap markers. Native BIOS QEMU ended at the configured observation timeout (exit 124) after the required markers; this is not represented as a natural kernel shutdown.
- The runner selector used GitHub-hosted fallback; no local-runner execution is claimed.

### Remaining Phase 1 gates

This work package is **CLOSED** for the current source head. Phase 1 remains **OPEN**: complete wait/reap zero-mutation/fault-injection coverage, panic/fault handoff, and all other master Phase 1 exit criteria still require implementation/review and exact-head evidence. PR #642 remains open and unmerged; no Phase 2 work is started here.


## 2026-11-18 — Cross-thread alias rejection now snapshots allocator state

- Added `thread_stack_allocator_snapshot()`, a read-only, interrupt-state-preserving snapshot of the 64-slot allocation and quarantine bitmaps. It intentionally avoids registry validation so corruption tests can snapshot allocator ownership while the registry is deliberately malformed.
- Extended the real process wait/reap cross-thread stack-page alias fixture to snapshot both slot bitmaps, physical allocator free-page count, all eight stack-page records and allocation states, and every corresponding stack VA-to-PA mapping before rejection.
- After both `process_wait()` and direct `thread_reap_process()` reject the alias, the fixture requires every snapshot to remain unchanged and the deliberately displaced page to remain free. It then restores a unique allocated page and rechecks reapability.
- Source head: `0168b8bed009efdb824762f5b8b21b8ea97a8397`. Build/boot run [44303434840](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44303434840) and Security run [44303434802](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44303434802) both passed. Exact merge checkout: `11fe330d`; warnings-as-errors build, ISO QEMU, and Native BIOS QEMU passed. Native BIOS QEMU used the bounded timeout 124 after required markers. GitHub-hosted fallback was selected because repository runners could not be inspected.
- This closes one specifically identified end-to-end zero-mutation snapshot gap. The broader wait/reap matrix, panic handoff, and Phase 1 exit gate remain open. PR #642 remains open/unmerged.


## 2026-11-25 — Heap rollback-poison fail-closed regression

**Inspected source head before this change:** `0b34dce8e97b7b698257ec7133a0a4241e8450b0`.  
**Implementation commits:** `df9024e712377290fe9adef4e5e9fe1df56e7fa5`, `4728ee97aecc778b2196b7f49c258bc8c5eb058e`, and `92b61ed9e39791aa8423bd0c10efbd64d09ea27e`.

### Source-first coverage reconciliation

- Re-read the current PMM batch-free, mixed-free, paging reverse-map, large-leaf, page-table hierarchy alias, and heap-growth tests before adding coverage.
- The existing source already exercises duplicate/misaligned/stale PMM batch members, mixed user/table allocator-type and cross-array alias rejection, stale bitmap members, reverse-map ownership, 2-MiB/1-GiB aliases, duplicate page-table child pointers, page-table allocation failure at the 2-MiB boundary, first/mid-growth PMM failures, and fresh-extension retry. Those cases were not duplicated.
- One focused gap remained: the heap's fail-closed `heap_growth_poisoned` branch had no direct regression proving that a rollback rejection blocks subsequent allocations while preserving the committed frontier and heap usage.

### Implementation

- Added a one-shot rollback-rejection test seam to `kernel/heap.c`.
- Extended `heap_selftest()` to force one page of temporary heap growth, reject the rollback commit, and assert that the heap is poisoned, the frontier and `heap_used` remain unchanged, and the retained page remains allocated.
- The test then verifies a second large allocation is rejected while poisoned. It explicitly unmaps/frees the deliberately retained page and only then clears the poison state so the rest of boot-time self-tests can continue.
- This seam validates the heap's fail-closed response to a rollback rejection. It does **not** replace the separate paging self-tests that inject actual alias/corruption conditions into the paging preflight.

### Verification and disposition

- The change is committed to PR #642. The exact new head must pass the warnings-as-errors Build/boot workflow and Security workflow before this regression is considered runtime-verified.
- No Build/QEMU/Security PASS is claimed for this head until the workflow runs identify this exact commit.
- PR #642 remains open and unmerged. Phase 1 remains incomplete; do not begin Phase 2.


## 2026-11-27 — PR #642 current exact-head verification and handoff

**Tested source head:** `8fb50ff2dfaf3877b996cda91261c99b39151900`.

### Exact-head workflow evidence

- Build & Boot-test #11629, run `45865294634`: **success**. The merge-checkout identity check, architecture/documentation contracts, CI path mapping and QEMU timeout policy, DML unit tests, Security Control Center service tests, timer IRQ assembly invariants, warnings-as-errors kernel/artifact build, Phase 1 exception-return diagnostic, ProsenjitFS block-init diagnostic, exFAT formatter check, ISO QEMU boot, and native BIOS QEMU boot all passed.
- Security Architecture #11117, run `45865294588`: **success** on the same exact head.
- The workflow runner selector completed successfully; the exact selected runner identity is not inferred here beyond the job evidence.

### Source/review disposition

- The current process wait path still composes its read-only process-registry, self-handle reference, handle-table, address-space, thread/address-space-disjointness, and thread-reapability gates before calling destructive resource release. Spawn rollback has separate aggregate preflights for unpublished and registered children.
- This source observation is not a substitute for the targeted negative-path matrix or independent review. The current PR has no submitted independent reviews or inline review threads at this checkpoint.
- The panic handoff remains a bounded terminal assembly continuation; persistent crash-record flushing is intentionally not performed in exception context and still lacks an identified production deferred-flush caller. Do not add block I/O to the exception/panic path.
- Phase 1 remains **IN PROGRESS / NOT EXIT-GATE COMPLETE**. Remaining work includes the documented complete wait/reap and spawn rollback rejection/retry coverage, PMM/VMM and heap rollback audit closure, safe deferred crash-record persistence integration, and independent source review. No Phase 2 work is authorized by these workflow passes.
- PR #642 remains open and unmerged. These runs verify the tested source head only; any subsequent commit requires its own exact-head verification.


## 2026-11-27 — wait/reap commit-phase cross-subsystem audit

**Audited branch:** `phase1/transactional-wait-reap-20261114`  
**Scope:** source-level trace of `process_wait()` through handle close, address-space destruction, thread-stack reap, object release, and registry unlink. No runtime result is claimed by this entry.

### Commit contract confirmed in source

- `process_wait()` keeps local interrupts excluded across its aggregate checks, resource release, state transition, and `process_unregister()`. Nested lifecycle helpers save/restore the incoming IF state, so they preserve the outer disabled state on the supported single-CPU design.
- Handle-table close-all performs a complete read-only table preflight before iterating. The preflight validates slot-zero/reserved/generation invariants, object header/type/refcount, rights masks, and per-object in-table reference counts. `object_release_impl()` has no destructor callback or allocator side effect: after header validation it decrements the refcount and changes type to NONE only at zero. Under the same interrupt exclusion, the per-entry close operation should therefore be deterministic after successful preflight; no independently fallible callback is present in this implementation.
- Address-space destruction reconstructs the complete owned-leaf/page-table sets, rejects active CR3, duplicate/aliased table and leaf ownership, invalid owned-page records, thread-stack overlap, and PMM ownership mismatches before one `physical_page_free_mixed_bitmaps()` commit. The PMM routine repeats the whole-bitmap preflight under its own IRQ guard and mutates allocator bitmaps/free count only when that preflight succeeds. After PMM commit, address-space root/list clearing and owned-record `kfree()` are bounded metadata cleanup.
- Thread-process reap validates process thread ownership and current RSP/TSS RSP0, builds the complete fixed-size stack teardown plan, then calls the combined paging-unmap/PMM-free transaction. Registry/slot metadata is cleared only after that transaction succeeds; no subsequent resource-release API is called in the thread commit tail.
- Process unregister checks registry membership, child absence, DEAD state, empty address space, expected object refcount, no live/current process thread, and thread reapability before thread reap. Object release and process/identity registry unlink follow the successful stack teardown.

### Remaining evidence gap (not a confirmed source defect)

The code structure provides read-only revalidation and batched commits, but the current boot regression does not demonstrate an injected failure at every commit boundary or a late-target rejection after earlier targets pass. Existing tests cover several important corruption cases (active CR3, handle refcount, owned-page mismatch, cross-thread stack-page alias, TSS/RSP context) and assert preservation/retry for selected cases. Keep the full negative-path/fault-injection matrix OPEN until each boundary is exercised and exact-head CI/QEMU evidence is available. Do not describe source-level determinism as runtime-proven transactional atomicity.

### Current verification state

- Documentation head before this entry: `3b1163c237070b617a219084dde5c2996155e931`.
- Build & Boot-test #11636, run `45921559488`: pending at last check; no jobs had started.
- Security Architecture #11124, run `45921559501`: success on that prior documentation head.
- This new documentation commit requires fresh exact-head workflow verification. Phase 1 remains IN PROGRESS; PR #642 remains open/unmerged; Phase 2 is not authorized.


## 2026-11-27 — wire reap-context preflight regression into boot path

**Source change:** `kernel/kernel.c`, commit `48ea4d3ed4049c1c91e8e2f89c0813ee08d95ccf`.

- `thread_process_reap_context_selftest()` was already declared and implemented. It drives the same read-only validator used by `process_wait()` with synthetic current-RSP and TSS-RSP0 values, then injects a temporary duplicate PML4 subtree and checks rejection, restoration, registry integrity, and unchanged free-page count.
- The boot path did not call this self-test. Added the call in `user_mode_test_complete()` after the spawned child is confirmed ZOMBIE/dead and immediately before the real `process_wait()`. Failure now halts with a specific serial diagnostic; success emits a dedicated marker.
- This integrates the regression into the actual Build & Boot-test/QEMU path; it is **not yet a runtime PASS**. The latest Build & Boot-test workflow is pending with no jobs started, so the new source commit has no exact-head compiler/QEMU evidence yet.
- This closes the test-invocation gap only. It does not complete every commit-boundary fault-injection case, deferred crash-record persistence, or Phase 1 exit gates. Keep PR #642 open/unmerged and Phase 2 blocked.


### Exact workflow result for reap-context boot integration

- Source commit under test: `48ea4d3ed4049c1c91e8e2f89c0813ee08d95ccf`.
- Security Architecture #11130, run `45921863747`: **success** on that source commit.
- Build & Boot-test #11642, run `45921863739`: **cancelled** before any job started. No compiler, ISO QEMU, native BIOS QEMU, or boot self-test result is available for the new call site.
- Documentation-only follow-up commits `0ad64a57881e96667ea73792bebfc6387574dc7c`, `21ab0f7ca440c8fc42fa968e9b4e1a321925baff`, and `fbc38ed4052c66894c150b9af5e8d94b77468c26` have no PR-triggered workflow runs. Therefore there is no exact-current-head Build PASS.
- Current PR head at this note: `fbc38ed4052c66894c150b9af5e8d94b77468c26`. Security success on `48ea4d3...` is not exact-head evidence for this later documentation head.



## 2026-11-27 — exact-head verification and reap-preflight regression result

**Current PR head verified:** `b02d6c4c5e2ae480912f0d6da896803c01eb287a`.

- Build & Boot-test #11653, run `45921999344`: **success on this exact PR head**. The merge-checkout/head identity check, architecture/documentation contracts, selected dependency checks, warnings-as-errors kernel/artifact build, Phase 1 exception-return diagnostic, ProsenjitFS block-init diagnostic, exFAT formatter check, ISO QEMU boot, and native BIOS QEMU boot steps all completed successfully.
- Security Architecture #11141, run `45921999356`: **success on this exact PR head**. The security architecture contract validation completed successfully.
- The Build job's exact-head workflow includes the newly wired reap-context regression in the kernel boot path. The boot-test workflow completed successfully; this is the first exact-head workflow evidence in this log that includes that call site. Do not extrapolate this to arbitrary corruption, SMP safety, or the full transaction failure matrix.
- The reap-context regression checks synthetic current-RSP/TSS-RSP0 rejection and a temporary duplicate PML4 subtree rejection/restoration. The caller additionally checks unchanged free-page count and re-validates reapability before the real wait/reap.
- Current review state at this check: **0 review submissions and 0 inline review threads**. CI success does not substitute for independent source review.
- PR #642 remains **OPEN / UNMERGED**. Phase 1 remains **IN PROGRESS**. Remaining gates include the complete teardown/rollback failure-injection and preservation/retry matrix, PMM/VMM transactional heap-growth audit closure, panic/fault-detection audit closure, safe deferred crash-record persistence integration, and independent source review. No Phase 2 work is authorized.
- These results apply only to the exact SHA above. Any later commit, including documentation-only changes, requires fresh exact-head checks.



## 2026-11-27 — wait/reap and allocator rollback regression matrix cross-audit

**Audited sources:** `kernel/process.c`, `kernel/thread.c`, `kernel/paging.c`, `kernel/memory.c`, and `kernel/heap.c`. This is a source/test-coverage audit; no new source implementation or new runtime result is claimed here.

### Existing wait/reap negative-path coverage confirmed

- `process_selftest()` already keeps a single zombie available for retry while testing reserved handle-slot corruption and an invalid address-space root. It checks that wait rejects before changing the caller's exit-code output, child state, root/refcount, or registry visibility.
- Registry corruption coverage includes a non-canonical next pointer, a process-list cycle, and direct unregister against a cyclic registry. The fixtures restore links before the successful retry.
- Thread teardown coverage corrupts the process object header, stack slot, stack-page descriptor, stack size, cross-thread physical-page ownership alias, and TSS.RSP0. Rejected waits preserve the zombie/root/refcount/registry and then retry after restoring the injected field.
- The paging batch fixture supplies two complete thread-stack plans but changes the **last** expected VA->PA physical address. `paging_unmap_pages_expected_and_free()` must reject before clearing any PTE; the test then checks every original mapping remains intact. This is the relevant late-target rejection case, not merely a first-element failure.
- `thread_process_reap_context_selftest()` separately checks synthetic live-RSP and TSS.RSP0 aliases and duplicate kernel page-table subtree rejection/restoration, including unchanged free-page count and valid retry.
- `process_unregister_stack_preflight_selftest()` checks a synthetic TSS.RSP0 alias prevents CR3 switch, registry unlink, object release, and stack reap; after restoring RSP0, unregister succeeds.
- PMM self-tests cover duplicate and misaligned members in batch-free operations, including a 256-page batch with the duplicate at the final slot. The mixed user/page-table bitmap free routine validates the complete bitmap set before mutating either allocator bitmap/free count.
- Heap growth tests cover injected failure before the first mapping, after one mapping, real PMM allocation failure, page-table allocation failure at a 2 MiB boundary, rollback rejection/poisoning, retained-page ownership, cleanup, and successful retry. The expected bounded empty page-table cache allowance is explicitly checked.

### Remaining confirmed evidence gap

- The paging helper has a defensive branch for the unexpected case where `physical_page_free_batch()` rejects **after** the helper has cleared all target PTEs; it restores every saved PTE. PMM batch-free itself has a complete read-only preflight and all-or-nothing mutation, so ordinary single-CPU execution should not reach that branch after an identical successful preflight. However, there is no dedicated fault-injection seam/test that forces the PMM commit to reject at that exact point and proves the PTE restoration path at runtime.
- The existing late-target mismatch fixture verifies that all PTEs remain mapped, but its assertions do not explicitly snapshot every PMM bitmap class/free-page counter and every thread registry-slot/quarantine bit across the same failed call. Existing PMM and thread tests cover those subsystems independently; a combined full-state snapshot would make the cross-subsystem contract stronger.
- No SMP claim is made. The reasoning depends on the documented single-CPU local-interrupt-exclusion model.
- The crash-record persistence audit remains separate: production panic capture is RAM-only, with no normal-context attach/deferred flush/reboot-readback integration.
- Keep Phase 1 **IN PROGRESS**. The next focused test slice is a deterministic PMM-commit rejection seam scoped to the paging transaction self-test, asserting restoration of every PTE plus PMM allocation/user/page-table bitmaps and free-page count, followed by successful retry. Do not add a production runtime failpoint or weaken PMM preflight to manufacture the rejection.
- PR #642 remains open/unmerged pending exact-head required CI and independent review. No Phase 2 work is authorized.



## 2026-11-27 — paging PTE restoration after PMM commit rejection

**Source implementation added:** `kernel/paging.c` and `kernel/include/paging.h`.

- Added a one-shot self-test seam that simulates the PMM batch-free call returning rejection only after paging preflight has succeeded and all target PTEs have been cleared. The seam does not alter PMM allocator validation or bitmap mutation logic.
- Added a `paging_selftest()` case with one mapped normal page and one additional user page in the free batch. The injected rejection must be observed as consumed at the commit point; the test then verifies the original VA->PA mapping is restored, both pages remain allocated, the extra page retains user-mappable classification, and the free-page count is unchanged.
- The same transaction is retried without injection; the test verifies the mapping is absent, both pages are released, and the free-page count increases by exactly two.
- The test explicitly asserts the injection seam was consumed. This prevents a preflight rejection from falsely passing as proof of the post-PTE-clear rollback branch.
- This is a **simulated PMM commit-return rejection**. It proves the paging layer's PTE restoration branch and preservation/retry behavior when the PMM API returns failure. It does **not** force PMM's internal bitmap preflight or mutation routine itself to fail, nor does it prove an actual hardware/allocator fault at that layer.
- Exact-head Security Architecture run #11151 passed on source head `1a177a338e920641c808af2da2c06a3e87a1076d`. Exact-head Build & Boot-test run #11663 was queued/pending with no job started at the time of this entry. The earlier run #11660 was still executing its native BIOS QEMU stage on the prior source head; it is not evidence for the final source head.
- PR #642 remains open/unmerged. Phase 1 remains **IN PROGRESS**; independent review, broader rollback/failure matrix, remaining allocator/panic audits and crash-record persistence integration remain outstanding. No Phase 2 work is authorized.



### Self-test fault-injection scope hardening

- Follow-up review removed the PMM commit-rejection arm/observe functions from the public paging header/API. The one-shot arm and consumed-state assertion are now private static state used directly by `paging_selftest()`.
- The production paging transaction still contains the defensive rollback branch, but callers outside the self-test cannot arm this synthetic rejection.
- This is a source-scope hardening change; exact-head CI for the updated source is pending. Current source head: `a66b8fca4f14695b1ff20edd78aad136bae3ad75`.



### Exact-head CI result update — 2026-11-27

- Build & Boot-test run #11665 (`45930014912`) completed **SUCCESS** on exact source/docs head `d17f78ef115268252cbc4bac24c666e0dddb79df`. All listed steps passed, including kernel/artifact build, Phase 1 exception-return diagnostic, ProsenjitFS block-init diagnostic, exFAT formatter, ISO QEMU boot, and native BIOS QEMU boot.
- Security Architecture run #11153 (`45930014905`) also completed **SUCCESS** on that same exact head.
- These results predate the subsequent private-scope hardening source commits and documentation commit. They are not represented as verification of the current head.
- Current latest documentation head at the time of this entry is `93fec48699c2681b0fb266d017fec6b67139c992`; its Security Architecture run #11158 passed, while Build & Boot-test #11670 was queued with no job started. Fresh exact-head Build & Boot-test remains required.



### PMM allocation-class preservation assertion refinement

The paging rollback self-test now asserts both sides of the allocator-class invariant after the simulated commit rejection: the normal page remains allocated and **not** user-mappable, while the separately allocated user page remains allocated and user-mappable. This tightens the preservation check beyond merely asserting that both pages remain allocated. Source head: `f672a8144cadb1ab4647d714df552bda82344404`; exact-head CI pending.



### Exact-head CI reconciliation — 2026-11-27 — source head `1a3934ad6cc55af57fee353c53bcf5a5f5faa17f`

- Security Architecture run #11164 (`45930380687`) completed **SUCCESS** on this exact source head.
- Build & Boot-test run #11676 (`45930380665`) initially failed its ISO QEMU marker check because the second (exFAT) USB partition persistence attempt returned `PROS_VFS_EIO` (`-5`); the first FAT32 partition persistence check passed. Kernel build, Phase 1 exception-return diagnostic, and ProsenjitFS block-init diagnostic had already passed. Native BIOS QEMU was skipped after the ISO step failed.
- The failed job was re-run without source changes. On the retry, ISO QEMU and native BIOS QEMU both completed **SUCCESS**, and the complete Build & Boot-test job completed **SUCCESS** on the same exact source head. The transient exFAT persistence failure did not reproduce on retry.
- This is recorded as a transient first-attempt QEMU USB exFAT persistence failure followed by a successful same-head retry; it is not hidden or reclassified as a pass on the first attempt.
- Latest source change in this slice is the paging self-test allocation-class assertion refinement (`f672a8144cadb1ab4647d714df552bda82344404`); no production USB/FAT/exFAT source was changed in response to the transient failure.
- PR #642 remains open/unmerged. Independent review is still absent; Phase 1 remains **IN PROGRESS / NOT EXIT-GATE COMPLETE**.



### Exact-head CI completion — documentation head `5520fa360b8ea590d9ae1beb3eb86c5a07054e1e`

- Build & Boot-test run #11678 (`45930979474`) completed **SUCCESS** on this exact head. Kernel/artifact build, Phase 1 exception-return diagnostic, ProsenjitFS block-init diagnostic, exFAT formatter, ISO QEMU boot, and native BIOS QEMU boot all passed.
- Security Architecture run #11166 (`45930979581`) completed **SUCCESS** on the same exact head.
- This verifies the latest docs head as of this entry. It does not establish completion of the separately documented crash-record persistence integration or independent review.
- PR #642 remains **OPEN / UNMERGED**; Phase 1 remains **IN PROGRESS / NOT EXIT-GATE COMPLETE**.


## 2026-11-27 — spawn rollback aggregate-preflight and lifecycle cross-audit

**Reviewed source head:** `05a8981f697aa4763d9ebe1521ee063e0af84681`.

- Re-read `process_spawn_discard_unregistered()`, `process_spawn_discard_registered()`, `thread_spawn_process_rollback_preflight()`, `thread_spawn_rollback_preflight()`, `thread_abort_unpublished()`, `process_exit()`, `thread_terminate_process_preflight()`, `thread_terminate_process()`, `ipc_channel_cancel_waiter_preflight()`, and `ipc_channel_cancel_waiter()`.
- The previously identified composition gap is now closed in source: both spawn rollback paths perform aggregate read-only gates before the first mutation. These include process publication/state/integrity, exact self-handle reference accounting, complete handle-table and address-space destruction preflights, cross-checking address-space-owned pages against all thread stacks, and the bounded global thread registry/run-queue plus exact process-thread ownership/queue-membership/stack/RSP/TSS checks.
- Unpublished rollback then calls the separately guarded thread-abort commit before closing handles and destroying the address space. Registered rollback removes the exact queued thread, marks thread/process DEAD, closes handles, destroys the address space, and unregisters. Existing negative fixtures reject both unregistered and registered rollback when a peer thread violates the global preflight, compare representative state/resources, restore the injected field, and retry. The registered path also rejects a child that still has a descendant and succeeds after that descendant is exited/reaped.
- Process exit similarly performs the thread/IPC waiter preflight before switching away from the process CR3. The termination commit repeats the preflight under local interrupt exclusion; each channel cancellation validates the bounded channel state and exact waiter membership. The existing boot regression now covers two process-owned blocked waiters on one channel. This remains a single-CPU/local-interrupt-exclusion argument, not SMP synchronization.
- No new confirmed source defect was established in this focused cross-audit; no source patch was made. The remaining concerns are verification breadth and the separately tracked panic/crash-persistence work, not a newly confirmed ordinary-path failure.

### Exact-head CI reconciliation

- Build & Boot-test run #11680 (`45932301503`) completed **SUCCESS** on exact head `05a8981f697aa4763d9ebe1521ee063e0af84681`, including warnings-as-errors kernel/artifact build, Phase 1 exception-return diagnostic, ProsenjitFS block-init diagnostic, exFAT formatter, ISO QEMU boot, and native BIOS QEMU boot.
- Security Architecture run #11168 (`45932301492`) completed **SUCCESS** on the same exact head.
- These runs validate the tested source/docs head and existing boot regressions. They do not prove crash-record disk persistence, SMP safety, or close the remaining Phase 1 exit gates. PR #642 remains open/unmerged; independent review is still required.


## 2026-11-27 — exact-head CI completion and crash-persistence boundary

**PR #642 head:** `68f0d101ee5c7bb6f537cf66d0ca8f9bdf6e4a40`.

- Build & Boot-test #11710, run `45943970065`: **SUCCESS** on the exact PR head. The job completed kernel/artifact build, architecture/documentation validation, DML/service checks, timer IRQ invariants, Phase 1 exception-return and ProsenjitFS diagnostics, exFAT formatter verification, ISO QEMU boot, and native BIOS QEMU boot.
- Security Architecture #11198, run `45943970090`: **SUCCESS** on the same exact head.
- The exact-head results supersede the previous entry that described Build #11710 as pending. They do not prove production crash-record persistence.
- Current source audit confirms the native ATA object is kernel-static, the block callback self-reference and geometry/callback contract are checked, and bounded IDENTIFY serial/firmware/model metadata is retained and tested.
- The legacy MBR reservation guard rejects malformed/out-of-range/overlapping extents and protective MBRs. Unsupported GPT/hybrid layouts remain fail-closed; no GPT reservation proof is claimed. The bootloader already maps BIOS EDD AH=48 for the active boot drive to a validated ATA controller/channel/master-slave path, which the kernel probes; the remaining identity cross-check is EDD-reported sector count/sector size versus ATA IDENTIFY capacity/sector size.
- No production crash-record attach, panic-safe raw writer, durable write, or reboot/readback exists. Crash persistence remains NOT INTEGRATED / NOT VERIFIED.
- Governance correction: independent review is not a mandatory merge gate per the user's instruction. Required source/test/doc/CI evidence still applies. PR #642 remains OPEN / UNMERGED; Phase 1 remains IN PROGRESS; do not start Phase 2. Merge requires explicit user approval.


### EDD-to-ATA mapping refinement — 2026-11-27

- Re-read `boot/native_stage2.asm` and the kernel handoff consumer. EDD AH=48 is queried for the active BIOS boot drive; the bootloader validates the ATA interface/device-path record and checksum, then passes the controller/channel and master/slave selector in the versioned handoff.
- The kernel validates that descriptor and probes the same ATA path; PCI IDE receives further controller class/subclass, compatibility-mode channel and I/O-enable checks. This path mapping is already implemented.
- The remaining consistency gate is to retain EDD total sectors and bytes-per-sector and compare them with ATA IDENTIFY capacity and the kernel's 512-byte sector contract. This comparison is not yet implemented or tested.
- Audit-only refinement; no source code or runtime PASS is claimed. Latest documentation commit: `e4a215fdacc02d99c0d4a932112018ac93f0b37c`; fresh exact-head Build/Boot and Security verification is required.


## 2026-11-27 — EDD geometry and ATA logical-sector validation

- Implemented Boot Protocol v1 opaque device payload v4 (56 bytes) carrying EDD AH=48 total sectors and bytes/sector. Boot Protocol v1 header/version remains unchanged; total allocation is 1000 bytes and the device payload starts at offset 944.
- Stage 2 only authorizes the ATA path when EDD geometry is nonzero and valid. The kernel validates descriptor version, size, flags, geometry and reserved field.
- Kernel runtime compares EDD sector count/size with the ATA IDENTIFY-derived block capacity/sector size before partition parsing; mismatch fails closed.
- ATA IDENTIFY word 106 and words 117–118 are now checked so the 512-byte PIO implementation rejects malformed or non-512-byte logical-sector devices instead of claiming false geometry.
- Added parser tests for malformed/missing geometry and unknown flags, positive geometry match and negative capacity/sector-size mismatch; added ATA logical-sector metadata tests.
- Exact source head `bc4f6351ed7c0dd67b0a47b7c6a3ae4387e84eea`: Security Architecture run `45945636645` **SUCCESS**; Build/Boot PR run `45945636628` **PENDING**. No runtime PASS is claimed until the exact-head Build/ISO QEMU/native BIOS QEMU run completes.
- Crash-record production attachment, panic-safe raw writer, storage-originated-fault exclusion, durable write/flush and reboot/readback remain NOT IMPLEMENTED / NOT VERIFIED. Phase 1 remains IN PROGRESS; Phase 2 is not started. PR remains OPEN/UNMERGED; merge requires explicit user approval.


## 2026-11-27 — partition ownership audit correction and runtime evidence

- `partition_probe()` now detects GPT primary and backup header signatures independently of protective-MBR presence. A missing protective MBR can no longer make a disk with a primary-only or backup-only GPT signature fall through as MBR.
- `partition_read_mbr()` now requires a successful probe classified as MBR before parsing entries; GPT returns unsupported.
- Crash reservation validation rejects extended MBR types `0x05`, `0x0F`, and `0x85` until EBR-chain ownership is fully verified.
- Added regression fixtures for primary-only GPT, backup-only GPT, MBR-reader rejection, and all three extended-MBR types.
- Exact source head `0957eb5760a76d7214d3b92f78ef6485030cd077`: Build/Boot-test run `45946574520` **SUCCESS**; Security Architecture run `45946574535` **SUCCESS**. ISO QEMU and native BIOS QEMU both emitted the partition discovery self-test PASS marker. Native BIOS QEMU also emitted EDD/ATA geometry match, ATA identity validation, and ATA PIO → MBR → ProsenjitFS mount PASS markers.
- This closes the discovered GPT-signature-without-protective-MBR fallback and unsupported extended-MBR acceptance for the tested path. It does not claim GPT support, full EBR traversal, or production crash-record persistence.
- Crash-record attach, panic-safe raw writer, storage-originated-fault exclusion, durable write/flush, and reboot/readback remain NOT IMPLEMENTED / NOT VERIFIED. Phase 1 remains IN PROGRESS; Phase 2 is not started. PR #642 remains OPEN/UNMERGED; merge requires explicit user approval.


## 2026-11-27 — block activity marker for panic exclusion

- Added atomic `block_device_io_active()` depth tracking around public block read/write/flush calls, including validation, device callbacks, and storage health callbacks.
- Added self-test callbacks that require a nonzero activity state during device read/write/flush and check that the counter returns to zero after successful, failed, invalid-range, and unsupported-flush paths.
- Initial Build/Boot run `45947494535` failed because the self-test compared the no-flush counter against a baseline captured before its own successful flush fixture. Corrected the test baseline in commit `a1a6a5dc5fae5b3c812cced8a2d159bdecf66370`; no product behavior change was required.
- Exact-head Build/Boot run `45947778902`: **SUCCESS**. Exact-head Security Architecture run `45947779077`: **SUCCESS**. ISO and native BIOS QEMU completed; no block-storage-health self-test error appeared. Native BIOS EDD/ATA geometry and ProsenjitFS mount markers remained PASS.
- The counter is a prerequisite only. The future panic-only raw writer must check it and refuse storage I/O when nonzero. That writer, crash-record production attachment, durable flush, and reboot/readback remain NOT IMPLEMENTED / NOT VERIFIED.


## 2026-11-27 — raw ATA panic-write primitive and exact-head evidence

- Added `pros_ata_pio_panic_write_flush()`: one-sector (512-byte) PIO write plus cache flush, with a finite 100,000-poll wait budget per wait phase. It supports LBA28 and LBA48.
- The raw path bypasses block wrappers and storage health callbacks. It requires a validated ATA identity and flush command, checks the LBA range and 512-byte geometry, refuses when `block_device_io_active()` is nonzero, and uses a fail-fast ATA lock (with a second block-active check after lock acquisition).
- Added fake-I/O tests for successful LBA28/LBA48 write+flush, active-block-I/O suppression, held-lock refusal, forced-BSY timeout, unsupported flush rejection before write, and flush failure after data transfer.
- Exact source head `805f0a5169d7e06844595be26e6a1c09190e5f5f`: Build/Boot run `45948558332` **SUCCESS**; Security Architecture run `45948558352` **SUCCESS**. ISO QEMU and native BIOS QEMU completed; native BIOS logs include the full ATA PIO self-test, EDD/ATA geometry match, ATA identity validation and ProsenjitFS persistent mount PASS markers.
- The primitive is not yet connected to `crash_record.c` or `panic_handoff.asm`; no actual crash record has been written. The panic handoff still enters an assembly terminal halt path. Production raw-I/O callback attachment, panic-stack C continuation, record commit, reboot/readback and torn-write recovery remain NOT IMPLEMENTED / NOT VERIFIED.


## 2026-11-27 — production fatal-path call connected to panic crash writer

- Connected the existing RAM-only exception capture to the registered panic raw-write callback. After frame normalization and cli, the fatal dispatcher calls pros_crash_record_panic_flush_pending() before the non-returning assembly panic handoff.
- The call is gated on successful capture and excludes NMI (2), double fault (8), and machine check (18). A failed write leaves the pending record and slot cursor intact in RAM; successful write+flush advances the two-slot sequence.
- Boot attachment remains fail-closed: EDD geometry must match ATA IDENTIFY; ATA identity and cache-flush command must be valid; MBR reservation validation must prove both crash LBAs unowned. The callback is published only after both on-disk slots have been scanned.
- Raw ATA write is one 512-byte sector plus cache flush, supports LBA28/LBA48, uses a 100,000-poll budget per wait, bypasses block/health wrappers, and refuses active public block I/O or an already-held ATA lock.
- The write executes on the current validated exception/IST context before the terminal assembly panic handoff; no C device-I/O continuation was added to the dedicated panic stack.
- Exact source head 4dc353699e7476cf2952d5dc9a8e1badc5dbb09a: Build/Boot run 45959012072 **SUCCESS**; Security Architecture run 45959012097 **SUCCESS**. ISO and native BIOS QEMU emitted "persistent crash record self-test passed"; native BIOS emitted "crash record panic writer attached (no record written)". The build's linked-ELF inspection also found the fatal dispatcher call to pros_crash_record_panic_flush_pending() and callback call to pros_ata_pio_panic_write_flush().
- **Runtime limitation:** no fatal exception was deliberately injected into the production QEMU boot, so an actual on-disk crash record and reboot/readback are not yet verified. Fake callback tests, ATA fake-I/O tests, and boot-time attachment are PASS; production crash write/readback and power-loss/torn-write tests remain NOT TESTED.


## 2026-11-27 — panic persistence verification handoff

The crash-persistence audit now defines the next required end-to-end regression: an explicitly armed native-BIOS QEMU test triggers a real fatal CPU exception through the IDT/production dispatcher, confirms raw ATA write+flush success, stops QEMU, then starts a second QEMU process against the same retained disk image and verifies the recovered record fields/checksum before consuming it.

This is a test-plan/documentation update only. No exception injection, boot-time recovery consumer, or two-boot workflow was added in this commit. Current production source integration and fake-I/O tests remain as previously recorded; actual fatal-exception disk write, reboot/readback, torn-write recovery, and physical hardware behavior remain **NOT TESTED**. PR #642 stays OPEN/UNMERGED; Phase 1 remains IN PROGRESS; Phase 2 has not started. Exact-head Build/Boot and Security checks are required for this documentation commit. No merge is authorized without the user's explicit approval.


## 2026-11-27 — exact-head CI result for panic-persistence handoff

The documentation handoff commit `a4b5b6a61745d0c44027b9e24085942c1d412daa` is now verified on the exact PR head:

- Build/Boot run `45969024633`: **SUCCESS**, including ISO QEMU and native BIOS QEMU.
- Security Architecture run `45969024717`: **SUCCESS**.
- This is verification of the current source and documentation state, not proof of real panic-record durability. Native BIOS still boots only once and does not deliberately trigger a production fatal exception.

The next required implementation is the QEMU-only controlled exception + raw ATA write/flush + second-boot readback and failure/recovery matrix. Until those tests pass, actual disk persistence and reboot recovery remain **NOT TESTED**. PR #642 remains OPEN/UNMERGED; Phase 1 remains IN PROGRESS; Phase 2 has not started. Merge requires explicit user approval.


## 2026-11-27 — crash-record subsystem reattach regression

Commit `2e6f541d1415f8d8bb2bfc9a2394344f417fecb9` adds a crash-record subsystem restart regression to `pros_crash_record_selftest()`. After a successful fake raw panic write, the test detaches the subsystem and reattaches it to the same in-memory disk image, then checks every persisted record field and the restored next-slot cursor. This validates slot scanning/recovery after RAM state is reset.

This is explicitly an in-process fake-I/O test, not a real reboot or production fatal-exception disk-write test. The controlled native-BIOS exception trigger, same-image second QEMU boot/readback, and failure/torn-write matrix remain outstanding. Phase 1 remains IN PROGRESS; Phase 2 has not started; PR #642 remains OPEN/UNMERGED.


## 2026-11-27 — fake-I/O torn-write recovery matrix extended

The crash-record self-test now injects a partial 24-byte sector write into the newest slot, discards the pending RAM state by detaching, and verifies that reattach selects the older valid committed record. It then invalidates that older slot too and verifies that attach returns `PROS_CRASH_RECORD_ECORRUPT` and leaves the subsystem unavailable. The reattach path also validates all persisted record fields after the earlier successful raw panic write. Fault-injection state is reset in cleanup.

These are fake-I/O, in-process recovery tests. They do not replace the outstanding real production fatal-exception + ATA write/flush + second-QEMU-boot readback test. Phase 1 remains IN PROGRESS; Phase 2 has not started; PR #642 remains OPEN/UNMERGED.


## 2026-11-27 — panic callback flush-failure retry coverage

Commit `f4531761ee01f71b0c1a2848ed100a7375cbca0a` adds a separate fake callback case where all 512 bytes are copied but the callback reports flush failure. The crash-record layer must retain the pending record and slot cursor, then successfully retry. This complements pre-write failure and partial-sector/torn-write cases. It is a callback-contract regression only; physical ATA flush behavior and real reboot durability remain unverified.


## 2026-11-27 — recovery test fixture correction

Commit `3c9f87ba4ff8eb4ded5a50cc4688a7c3a217ed63` fixes the final fail-closed assertion in the torn-write recovery test: it now corrupts slot 0, the older valid record, rather than slot 1, which was already invalid from the simulated partial write. This makes the both-slots-invalid scenario real. Await exact-head CI before treating the test as verified.


## 2026-11-27 — torn-write recovery fixture ordering correction

- Exact previous head `fd09c0793dec2669e4cf951872c81851d4a228d6` passed Security Architecture run `45979983938`, but Build/Boot run `45979984038` failed in ISO QEMU at the persistent crash-record self-test. The kernel build and earlier diagnostics passed; native BIOS QEMU was skipped because ISO QEMU did not reach its required markers.
- The failure was in the regression fixture, not evidence of a production write-path failure. After clear, the fixture committed vector 4 to slot 0, then incorrectly committed vector 3 to slot 1 before enabling the torn-write fault. The subsequent torn write therefore targeted slot 0, invalidating vector 4; the test incorrectly expected vector 4 to survive and slot 1 to remain the next slot.
- Corrected `kernel/crash_record.c`: retain vector 4 as the valid slot-0 record, leave vector 3 pending, then enable the torn-write fault so the partial write targets slot 1. Reattach must select vector 4 and set the next-slot cursor to slot 1; corrupting slot 0 then makes both non-empty slots invalid and must return `ECORRUPT`.
- Source correction commit: `1a2acccee00259f50bd61217372fdda726784c9a`. Exact-head Build/Boot and Security reruns are required; no PASS is claimed yet for this correction.
- This remains an in-process fault-injection regression only. It does not prove a real fatal exception writes to disk or that a second QEMU process/reboot can read the record. PR #642 remains open/unmerged; Phase 1 remains in progress; merge requires explicit user approval.


## 2026-11-27 — reserved-sector indexing correction after QEMU regression

- Exact head `e41ae93847ea4d4aee469d524728cfab65ae96cf`: Security Architecture **PASS** (run `45982799013`); Build/Boot **FAIL** (run `45982799046`). Kernel build, architecture/documentation checks, diagnostics and formatter checks passed. ISO QEMU reached early kernel boot but emitted `ERROR persistent crash record self-test failed`; native BIOS QEMU was skipped.
- Source/log inspection isolated the remaining fixture defect: the crash-record device is attached with `first_lba = 1`, so logical slot 0 is backing `disk[1]` and logical slot 1 is `disk[2]`. The both-invalid test corrupted `disk[0]`, outside the two-sector reservation, leaving the valid slot-0 record intact. The test's expected `ECORRUPT` result was therefore wrong for the bytes it had actually modified.
- Corrected the corruption target to `disk[1][offsetof(struct pros_crash_record, checksum)]`. This now corrupts the actual older valid record in logical slot 0 after the torn logical slot-1 write, so both reserved slots are non-empty and invalid before reattach.
- Source correction commit: `2d597cdd0be6e104d7ae5766ebceb025f964169a`. Exact-head Build/QEMU and Security reruns are required; no PASS is claimed yet.
- This remains a fake backing-device regression, not proof of a real fatal exception disk write or a second-process reboot/readback. PR #642 remains open/unmerged; Phase 1 remains incomplete.


## 2026-11-27 — exact-head CI green; crash persistence acceptance remains open

- PR #642 exact tested head before this documentation-only entry: `5c941535a1847c0ac825e730eff4dd6b2bf1581f`.
- Build/Boot run `45984200366`: **SUCCESS**. Security Architecture run `45984201461`: **SUCCESS**. Build job `140456594880` verified the PR merge checkout matched the tested head and completed kernel build, ISO QEMU boot, and native BIOS QEMU boot.
- Both QEMU paths logged `persistent crash record self-test passed`. Native BIOS also logged `crash record panic writer attached (no record written)`; this is explicit evidence that the production panic writer was attached but no actual panic record was committed in that boot. Therefore CI green does not close the production crash-persistence requirement.
- Outstanding acceptance: armed controlled fatal exception via real IDT and production dispatcher; raw ATA write+flush confirmation; second QEMU process booting the same retained image and validating the record with the normal reader; integration-level write/flush/torn-slot/both-invalid failure matrix.
- PR #642 remains OPEN/UNMERGED. Phase 1 remains IN PROGRESS; Phase 2 has not started. No merge performed; user approval remains required before merge.


## 2026-11-27 — production crash-record two-boot verification completed

PR #642 exact source head `addbbf224cd83db22893293c868e639f73a87494` passed Build/Boot run `46003358809` and Security Architecture run `46003358778`. The Build/Boot job verified the PR merge checkout's second parent matched the tested head, built the isolated crash-test image, and completed the production crash-record two-boot harness.

Boot 1 used GDB to release the post-attachment test gate and execute real IDT vector 6 via `ud2`; the production raw ATA write+flush callback succeeded. A new QEMU process booted the same retained image and the production reader recovered sequence=1/vector=6. The two reserved sectors at LBA 2046–2047 were byte-identical before and after Boot 2. The full image changed only outside that reserved region and is retained as diagnostic information.

This closes the QEMU real-panic-write and second-process recovery gate, not physical power-loss or hardware durability. Production-path write/flush fault injection, explicit CR2/timestamp comparison, and the remaining Phase 1 exit criteria still require audit/verification. PR #642 stays OPEN/UNMERGED; Phase 1 remains IN PROGRESS; Phase 2 has not started; merge requires explicit user approval.


## 2026-11-27 — corrected production crash-record two-boot gate; latest docs-head CI PASS

The corrected crash-record acceptance test was validated on source commit
`47686f1ab822d9a45fdbe5dd59f20860849bbf21` and then recorded in the latest
PR documentation head `68d7394a59cdae6c4c0e5ca7b1ce34ab16a22cec`.

- Exact source-head Build/Boot run `46007518022`: **SUCCESS**.
- Exact source-head Security Architecture run `46007518007`: **SUCCESS**.
- Latest documentation-head Build/Boot PR run `46010757430`: **SUCCESS**.
- Latest documentation-head Security Architecture PR run `46010757456`: **SUCCESS**.
- Build, Phase 1 linked-ELF diagnostics, ProsenjitFS block-init diagnostics,
  exFAT formatter validation, ISO QEMU, native BIOS QEMU and isolated crash
  image build completed successfully on the latest docs head.
- The production test executed the controlled vector-6 fatal path, performed
  the raw ATA sector write plus flush, then started a **new QEMU process**
  against the same retained raw image. The production reader recovered
  sequence=1/vector=6. Reserved crash-record sectors LBA 2046–2047 remained
  byte-identical across Boot 2. The log reports
  `REAL PANIC WRITE+FLUSH AND TWO-BOOT RECOVERY PASS`.
- The early-boot timestamp gate correctly accepts timestamp=0 because IRQs
  may still be masked; the controlled UD2 test still requires CR2=0.
- This is QEMU production-path success evidence. It does not prove physical
  ATA hardware behavior, physical power-loss durability, or torn-sector
  recovery under actual power interruption.

**Current PR state:** #642 is OPEN and UNMERGED. Phase 1 remains IN PROGRESS;
Phase 2 has not started. Continue auditing the remaining Phase 1 acceptance
criteria and keep the source/docs status synchronized. Merge requires
explicit user approval.


## 2026-11-27 — exact-head Phase 1 process-execution acceptance evidence

Validated PR head: `c0e4e15a56694952dffc2aabf1140070e8aeadc8`.

Exact-head CI:
- Build/Boot push `46013741059`: SUCCESS.
- Build/Boot PR `46013756609`: SUCCESS.
- Security Architecture push `46013741041`: SUCCESS.
- Security Architecture PR `46013756707`: SUCCESS.

The PR Build/Boot trace reached and passed:
- Scheduler-created CPL3 launch, initial argv/envp content/terminator/alignment checks, native SYS_EXIT and parent wait/reap.
- Native spawn rollback stage failpoints and aggregate rollback-preflight rejection/retry cases.
- Wait/reap full-preflight retry, process-thread stack ownership/reap, TSS RSP0 and active-stack rejection cases.
- PMM/VMM, heap and address-space deep-invariant self-tests.
- Production crash-record fatal vector-6 write+flush followed by recovery in a new QEMU process against the same retained image.

The corresponding exit-gate criteria in `docs/COMPATIBILITY-FIRST-IMPLEMENTATION-MODEL.md` Phase 1 are evidenced on this exact PR head. This does not claim SMP support, a general user-facing launcher, dynamic ELF linking, a completed microkernel service boundary, physical ATA hardware behavior, or actual power-loss durability.

PR #642 remains OPEN/UNMERGED. No merge or Phase 2 implementation is started without explicit user approval/integration of this dependent PR.

## 2026-11-28 — process address-space root allocation failure regression

Source head: `84c16345686b44fb60285548845d15698d260fdb`.

Added a process-lifecycle regression that arms the PMM one-shot allocation failure immediately before `process_init()`. The failure is consumed by the root page-table allocation inside `address_space_create()`. The test requires initialization to fail without changing the process object type/reference count, PID, address-space root/owned-page list, registry links, or PMM free-page count, and verifies the PMM failed-allocation counter increments exactly once.

Important seam distinction: `address_space_create()` uses its own address-space table allocator and therefore does not consume the paging.c `paging_test_table_alloc_fail_after()` seam. The test correctly uses `physical_memory_test_fail_alloc_after(0)`, which reaches `physical_page_alloc_table()`'s PMM allocation path.

Exact-head validation for `84c16345686b44fb60285548845d15698d260fdb`:
- Build/Boot push run `46102187915`: **SUCCESS**.
- Build/Boot PR run `46102193996`: **SUCCESS**.
- Security Architecture push run `46102187923`: **SUCCESS**.
- Security Architecture PR run `46102194004`: **SUCCESS**.
- Build/Boot completed warnings-as-errors kernel build, ISO QEMU, native BIOS QEMU, and production crash-record write+flush/two-boot recovery. QEMU logs include `process lifecycle self-test passed`.

This closes the specific `process_init()` root-page allocation-failure coverage gap. It does not imply that every allocation boundary in every subsystem has been exhaustively fault-injected. PR #642 remains OPEN/UNMERGED; Phase 1 integration/closure and review remain pending, and Phase 2 has not started.



## 2026-11-28 — spawn rollback handle/address preflight rejection retry coverage

Source head: `718eed50486c514f4a08a671176dec960d0cb4dc`.

Added two deterministic negative-path cases to `process_spawn_rollback_selftest()`:

- **Handle-table gate:** corrupt the reserved metadata of an otherwise empty handle slot. The unregistered rollback must reject during close-all preflight without unregistering the thread, closing handles, destroying the child address space, or releasing the process object. Restore the slot metadata and retry the same rollback successfully.
- **Address-space gate:** alter an owned-page record so it no longer matches its mapped user leaf. The unregistered rollback must reject during address-space preflight without releasing the thread stack or changing the process/address-space lifetime. Resolve the authoritative PA through the child's own address space, restore the ownership record, and retry cleanup successfully.

These cases complement the existing wait-channel and additional-owned-thread rollback rejection/retry fixtures. The process lifecycle self-test passed in both ISO and native BIOS QEMU traces on the exact source head.

Exact-head CI:
- Build/Boot run `46108086750`: **SUCCESS**.
- Security Architecture run `46108086693`: **SUCCESS**.
- Kernel/artifact build, Phase 1 exception-return and ProsenjitFS diagnostics, exFAT formatter validation, ISO QEMU, native BIOS QEMU, isolated crash-test image build, and production crash-record write+flush/two-boot recovery all passed.
- Crash persistence log: `REAL PANIC WRITE+FLUSH AND TWO-BOOT RECOVERY PASS`.

This closes the specific unregistered-spawn rollback **handle-table and address-space preflight rejection/retry coverage gap**. It does not inject arbitrary failures inside destructive commit operations, establish SMP safety, or prove physical power-loss/torn-sector durability. The destructive operations remain designed to be non-failing after their complete read-only preflight under the current single-CPU model.

PR #642 remains OPEN/UNMERGED. Phase 1 integration/closure remains pending; Phase 2 has not started. No merge is authorized without explicit user approval.


## 2026-11-29 — authoritative exact-head Phase 1 status refresh

Current PR #642 head after synchronizing the canonical audit and debug log: `aa9bd38135338ff876a765fb54e0bbbdc5ca3400`.

- Build/Boot run [46178931125](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46178931125): **PASS** on this exact head.
- Security Architecture run [46178931132](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46178931132): **PASS** on this exact head.
- The Build job completed the warnings-as-errors kernel/artifact build, ISO QEMU, native BIOS QEMU, and production crash-record fatal vector-6 write+flush followed by recovery in a second QEMU process.
- Its log includes the scheduler-created CPL3 launch, exact argv/envp contents, process wait/reap full-preflight retry regression, CPL3 user-mode/IPC syscall test, and terminal crash-record recovery PASS marker.
- Re-audited the bounded thread registry, cross-thread stack-page uniqueness, aggregate process rollback preflight, and wait/reap preflight/commit ordering. No new confirmed defect was established in this source slice.

The Phase 1 exit gate defined in `docs/COMPATIBILITY-FIRST-IMPLEMENTATION-MODEL.md` is evidenced as met on this branch. This is not a claim that the PR is merged or that broader product limitations are complete. The implementation remains single-CPU; SMP, public general-purpose spawn/wait/exit ABI, dynamic ELF, full user-space microkernel service separation, Linux/Windows compatibility, and physical ATA power-loss durability are not claimed.

PR #642 remains Draft/Open/Unmerged. Phase 2 remains blocked until explicit owner authorization to integrate this dependent PR.


## 2026-11-29 — aggregate lifecycle graph snapshot completion checkpoint

Source head: `ad8b468f031fde475103b63c8e8f3f4ee8137578`.

Extended the exact graph-level zero-mutation recorder beyond spawn rollback failpoints to all covered wait/reap and process-exit rejection fixtures. The process-side recorder compares all registered process descriptor bytes, process identity records/links, target child owned-page nodes and allocator ownership, and the full target user page-table graph. The thread-side recorder compares all thread descriptor bytes, trusted identity slots, run-queue topology, current thread/TSS RSP0, stack reservation/quarantine state, and every stack-arena leaf's PA/effective flags/PMM allocation plus its page-table parent path.

Added exact snapshot assertions for unregistered/registered peer-thread spawn rollback rejection, descendant rejection, IPC waiter mismatch on process exit, reap-context RSP/RSP0 aliases, and the wait/reap rejection matrix (descendant, queue, process list, handles/object refcounts, root, stack metadata/ownership, duplicate stack page and TSS alias). External IPC channel and duplicate-object bytes are explicitly compared where they are not part of the process/thread descriptor graph.

Exact-head Build/boot run `46223016123`: **SUCCESS**. Exact-head Security architecture run `46223016152`: **SUCCESS**. QEMU logs confirm the process lifecycle self-test, scheduler-created CPL3 process launch, native SYS_EXIT and exit/wait/reap transaction, CPL3 user-fault termination and parent continuation, and production crash-record two-boot recovery all passed.

This closes the previously tracked aggregate graph-snapshot coverage gap for the deterministic spawn rollback and wait/reap rejection fixtures. It does not claim arbitrary corruption immunity or SMP safety. Destructive teardown remains preflight-first and non-failing after commit begins under the current single-CPU interrupt-excluded contract. PR #642 remains open/unmerged.


## 2026-11-29 — exact-head lifecycle and panic persistence refresh

PR #642 source checkpoint remains `c4529dcfb74527650df3b9a51db24914197cbe4b`; the subsequent commits in this documentation sequence only synchronize audit records.

- Exact-head Build/Boot run [46225338279](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46225338279): **SUCCESS**.
- Exact-head Security Architecture run [46225338313](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46225338313): **SUCCESS**.
- Build/Boot completed warnings-as-errors build, lifecycle/architecture checks, ProsenjitFS block-init diagnosis, ISO QEMU, native BIOS QEMU, production crash-record image build, and fatal vector-6 write+flush followed by second-process recovery.
- Panic persistence ordering was corrected so storage I/O starts only after the assembly handoff has switched to the dedicated panic stack. NMI/DF/MC skip persistence and halt.
- Phase 1 native process-execution gate remains evidenced as met on the branch. This is not whole-OS completion and does not claim SMP, dynamic ELF, public general-purpose launch ABI, full user-space microkernel separation, Linux/Windows compatibility, or physical ATA power-loss durability.

Project gate clarification: independent review is not a mandatory requirement for this project. Source cross-check, regression coverage, and exact-head required CI are the validation requirements. PR #642 remains Draft/Open/Unmerged; explicit owner approval is still required before merge.
