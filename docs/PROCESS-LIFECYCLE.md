# Process Lifecycle and Isolation Contract

## Scope

This document records the current process lifecycle invariants used by ProsenjitOS. It is intentionally independent of filesystem implementation work so the process subsystem can evolve without coupling to NTFS or VFS metadata changes.

## Lifecycle

A process progresses through these states:

- **NEW** — initialized but not yet runnable.
- **READY** — registered and eligible for scheduling.
- **ZOMBIE** — exited; exit status is retained until the parent reaps it.
- **DEAD** — resources have been released and the process is removed from the PID registry.

The current process manager does not permit a DEAD process to transition back to another state.

## Parent/child rules

- A child records both `parent_pid` and a direct `parent` pointer.
- A parent supplied to `process_create()` must be active.
- `process_wait()` accepts only a direct child of the supplied parent.
- A non-zombie child cannot be reaped.
- Reaping releases the child's handle table and address space before unregistering it.
- A second wait after successful reaping fails because the child is no longer present in the live PID registry.

## Resource lifetime

Process address spaces are switched with the process context. A process cannot be reaped while one of its threads is still current, and process exit first terminates all non-dead threads and removes them from runnable queues. The kernel CR3 is restored when the current process exits.

Process destruction is deliberately two-stage:

1. `process_exit()` changes a live process to ZOMBIE and preserves its exit code.
2. `process_wait()` first removes dead thread records and frees their owned kernel stacks, then releases handles/address space, marks the process DEAD, and unregisters it. Active/current or queued thread stacks cannot be reaped.

This keeps exit status observable while preventing the PID registry from exposing a reaped process.

## Capability and syscall policy

Each process owns an independent handle table, capability policy, and syscall policy. Handle operations require an active process. A limited-security process starts without administrative capability, while a super-security process receives the full capability policy.

Syscall-policy changes are restricted to the super-security control path, and policies are validated against the supported syscall mask before installation.

## Isolation boundary

The process object owns an address-space object and a handle table. Resource release therefore forms an explicit isolation boundary: address-space teardown and handle closure occur before the process can be unregistered.

This contract is a design invariant, not a claim that the complete user-mode/ELF startup subsystem is finished. ELF loading, init/service management, and user-space utilities remain separate roadmap milestones.

## Regression expectations

Any future process-manager change should preserve:

- unique live PIDs;
- direct-parent-only wait semantics;
- zombie exit-status retention;
- exactly-once resource reclamation;
- rejection of double reap/unregister;
- no capability grant beyond the process capability policy;
- no syscall policy bits outside the supported mask;
- address-space teardown before process unregister;
- no owned physical page may be mapped twice in one address space;
- user mappings are restricted to the dedicated PML4[1] user region;
- a parent cannot exit while a direct child remains live or zombie;
- process objects are unregistered only after their final object reference is released.



## Session orchestration foundation — initial repository audit (2026-12-09)

**Audit baseline:** default branch `main`, commit `6c1a1db354a6c57a0fb5d0d345f3d96e024eb420`. This section records the source-backed baseline only; it does not claim a kernel session manager or Phase 3 completion.

### Existing authoritative mechanisms

- `struct pros_process` owns a kernel object, PID/parent identity, lifecycle state, address space, capability/syscall policy, and process handle table. `process_exit()` transitions a live process to ZOMBIE after thread termination; `process_wait()` reaps a direct child only after thread reaping and resource release.
- `struct pros_thread` distinguishes process-owned and kernel-owned threads. Process-owned threads retain a process pointer; kernel workers have no process/address-space owner.
- Process handles are generation-encoded capability handles and are managed by the process-owned handle table. This is not equivalent to a session identity or session generation.
- The kernel service manager has bounded registration, dependency-ordered startup, reverse dependency shutdown, retry counters, and explicit DEFINED/STARTING/RUNNING/STOPPING/FAILED/STOPPED states.
- IPC channels have bounded message/waiter storage and scheduler wakeup integration. The IPC channel API does not expose a session identity or per-session authorization contract.
- The Desktop Management Layer is userspace-owned. Its DML runtime is a backend-neutral orchestration layer, not a kernel session authority or a production process launcher.

### Confirmed gaps and constraints

- The current process and thread structures have no session ID, session-generation field, session pointer, or session-owned resource registry.
- No kernel session lifecycle API or session registry was found in the audited default-branch source tree.
- The scheduler source explicitly documents a single-CPU allocator assumption until scheduler/run-queue locking is implemented. The service-manager header separately requires single-owner serialization. These constraints prohibit claiming SMP-safe concurrent session operations.
- The current kernel IPC contract and available event-related source inventory do not establish session-scoped IPC/EVENT authorization. A dedicated event subsystem contract was not found in the audited tree.
- Existing process PID uniqueness is scoped to live registry entries; it must not be reused as a session identity/generation scheme.
- Process teardown and thread reap ordering are established invariants. Any future session teardown must compose with them without releasing a process/thread/resource still current, queued, referenced, or waiting in IPC.

### Existing in-progress work and dependency evidence

- PR #772 (`7d8bade0be8f8cb6194e8c763b559e5e1b565a0d`) is an open Draft userspace DML orchestration reconciliation. It implements bounded dependency ordering and mock-backend lifecycle/rollback/retry tests. Its exact-head Build & Boot-test run #48362615659 and Security architecture run #48362615703 succeeded; this verifies that PR's host/build gates only, not a kernel session manager or production launch.
- PR #778 is stacked on the DML runtime branch and attempts a native DML process adapter. Its exact head `a67a166fce1fa7d5ab19f1acf1e42e163af771ca` failed Build & Boot-test run #48372424055 because `user/desktop/dml_native_backend.h` includes missing `../../include/abi/process.h`; the DML registry/runtime host tests passed before that compile failure. Security architecture run #48372424270 succeeded. Do not treat the native adapter as integrated or verified.
- Process spawn/wait/termination work is still represented by open, stacked Phase 1 PRs (#773, #776, #777 and their prerequisites). The Phase 3 integration boundary must be rechecked against the merged, reviewed native process ABI before binding session lifecycle to it.

### Required implementation sequence

1. Complete the current source/PR audit for process, thread, scheduler, handle/object, IPC, service and event ownership; reconcile the process ABI dependency stack before adding callers.
2. Preserve the documented architecture boundary: desktop/session orchestration belongs in userspace DML, not kernel-core. Do not add a competing kernel desktop/session manager.
3. Specify a DML session identity/generation and stale-reference contract in the existing DML runtime specification. Keep kernel process identity, object/handle authority, and session orchestration as distinct concepts.
4. Establish the real native process ABI dependency chain and verify the spawn, parent-authorized stop/termination, wait/reap, executable-trust, usercopy, and process-handle contracts before connecting DML to production processes.
5. Extend the existing DML runtime (rather than creating a parallel orchestrator) for any missing lifecycle/identity/cleanup behavior, with backend contracts that fail closed when suspend/resume or service operations are unsupported.
6. Enforce cross-session resource access through kernel-owned process handles/capabilities and validated IPC/EVENT contracts; do not treat a userspace session ID as authorization by itself. Add kernel session tags only if a separately reviewed ABI/architecture change proves they are required.
7. Add service association/start/stop propagation through the existing native service/process contracts, preserving explicit ownership and retryable cleanup.
8. Add deterministic negative, failure-injection and concurrency tests; run focused tests, warnings-as-errors build, security workflow and applicable QEMU/SMP tests on the exact candidate commit.

### Evidence boundary

This audit used GitHub source and workflow records at the baseline above. It did not modify kernel code, run a local compiler, execute QEMU, run a physical-hardware test, or prove SMP behavior. The DML host tests and PR workflows cited above apply only to their exact PR heads and scopes. Phase 3 remains **NOT IMPLEMENTED / NOT VERIFIED** at this audit checkpoint.


### Architecture-boundary correction — 2026-12-09

The canonical native-spawn contract explicitly states that desktop/session logic does not belong in kernel-core. Therefore, the Phase 3 session orchestrator must extend the existing userspace DML runtime rather than introducing a parallel kernel desktop/session manager. Kernel enforcement remains authoritative for process identity, object/handle lifetime, capabilities, usercopy, and IPC/EVENT authorization; a DML session identifier alone must never grant access.

The Phase 2 object-lifecycle PRs (#759–#761) are still open Drafts and unreviewed. Their latest exact-head Build & Boot-test and Security architecture runs succeeded, but they are not merged. The inspected #759 object implementation protects refcount updates with local interrupt exclusion, not a demonstrated cross-CPU atomic/reference-count protocol; its own comments and current source do not establish SMP-safe object lifetime. The process-wait/reap PR #642 is also still open and unreviewed; newer transactional reap integration PR #749 is open Draft. Native process ABI PRs #773, #776 and #777 are open Drafts and unreviewed, despite their cited exact-head CI runs succeeding. These dependencies must be reviewed and integrated before claiming production DML process lifecycle.


## Phase 3 implementation checkpoint — 2026-12-09

### Completed incremental DML slice

- PR #780 extends the existing DML runtime from PR #772 with a runtime-local session reference: one-based root catalog ID, monotonically increasing 64-bit generation, and runtime-address cookie.
- A reference is issued only for a healthy RUNNING root plus all RUNNING dependencies. Validation rejects malformed, stopped, superseded, and cross-runtime references. Runtime storage is zero-initialized/initialized once; generation exhaustion fails closed rather than wrapping.
- Exact tested head: `cfc687ec42ae83e84c81a6a5b136ae894e40674c`. Build & Boot-test run #48374962661 passed the selected docs/architecture and DML host-test gates (`desktop manager tests passed`; `desktop runtime tests passed`). Security Architecture run #48374962811 passed on the same head. Kernel build and QEMU boots were skipped by changed-path selection and are not counted as passes.

### Updated native adapter evidence

- PR #778 has advanced to head `27ab58436c47c649b0aa9c85747218441b147a7e`. Its exact-head Build & Boot-test run #48374863951 and Security Architecture run #48374863901 both succeeded.
- The adapter is still force-stop-only and its own contract says it is not suitable for user-facing graceful desktop logout. It uses injected-syscall host tests; it does not claim an actual CPL3 invocation of the adapter, a boot-time DML service, display/input delivery, or a running desktop session.
- Earlier PR #778 head `074a3f374cdb809a3bb31f6b4b13c502aa75d969` failed due to a type mismatch between the DML compatibility request alias and a hard-coded canonical struct tag. That historical failure is superseded by the newer head and its passing exact-head workflows; do not report the old failure as the current head's status.

### Remaining Phase 3 blockers

- PRs #759–#761 (object lifecycle/owner release/capability revocation), #642/#749 (transactional process reap), and #773/#776/#777 (native process wait/spawn/termination ABI stack) remain open Draft/unmerged and have no formal reviews. Their earlier exact-head CI passes do not substitute for review/merge or prove integration with the DML runtime.
- The DML runtime still supports one active root session per runtime and is single-owner/serialized. There is no implemented suspend/resume process API, multi-session concurrency, session-aware kernel IPC/EVENT authorization contract, or session service graceful-shutdown protocol in the audited source.
- The native adapter is force-stop-only. A graceful service stop protocol and production CPL3 launch path remain necessary before treating session service orchestration as production-ready.
- The DML session reference is not an authorization capability. Cross-session access must remain enforced by kernel process handles/capabilities and validated IPC/EVENT contracts; the current single-session runtime does not establish multi-session isolation.

**Status:** Phase 3 is **PARTIALLY IMPLEMENTED / BLOCKED**, not complete. The session identity slice has exact-head DML/security test evidence, but process integration, suspend/resume, graceful service lifecycle, session isolation and broader integration/QEMU/SMP verification remain open.


## Cross-phase prerequisite status refresh — 2026-12-09

This refresh expands the Phase 3 gate to include unfinished Phase 1 and Phase 2 work, as requested. The listed PRs are current open heads; all have zero submitted reviews in the audited review lists. A successful CI run is build/test evidence for that exact head, not approval, merge, or proof of complete architectural integration.

### Phase 1 dependency stack

| PR | Scope | Current gate |
|---|---|---|
| #642 | Transactional process wait/reap | Open, non-draft, unmerged; GitHub reports mergeable=false; no submitted reviews. Exact head `a6df5f13d26d30a2f21587ad893b75f8089179ac` has Build/Boot run #46412287902 and Security run #46412288029 successful. Resolve mergeability and obtain review before integration. |
| #749 | Transactional reap preflight integration | Open Draft; exact head `869170c4d6619ca5b67db434fd69bd2bbb95fafa`; Build/Boot #47479291852 and Security #47479291849 successful. |
| #758 | VFS path-based native spawn | Open Draft, stacked on executable snapshot branch; exact head `156eb5e9a8a35e5383d11e4fef17ddd58afe4d5f`; Build/Boot #48373606602 and Security #48373606574 successful. |
| #773 | Nonblocking direct-child wait/reap ABI | Open Draft, stacked on #758 base; no review. Revalidate exact-head CI and syscall/usercopy contract during integration. |
| #776 | Bounded native process spawn ABI v1 | Open Draft, stacked on #758 base; exact head `0a51a641f17401f65e36171f20a3c586cf727644`; no review. |
| #777 | Parent-authorized direct-child termination ABI | Open Draft, stacked on #776; exact head `e2ca6030b0bceefc32ec63d87b608e56a34c103e`; no review. |

### Phase 2 dependency stack

| PR | Scope | Current gate |
|---|---|---|
| #759 | Native object and capability handle lifecycle | Open Draft, stacked on #758; exact head Build/Boot #47394262010 and Security #47394262008 successful. |
| #760 | Checked owner release and IPC channel teardown | Open Draft, stacked on #759; exact head Build/Boot #47357560327 and Security #47357560535 successful. |
| #761 | Object-wide capability revocation and finalizer groundwork | Open Draft, stacked on #760; exact head Build/Boot #47478318436 and Security #47478318480 successful. Its later source includes a cross-CPU atomic spinlock and deferred finalizer dispatch, superseding the earlier #759-only UP interrupt-exclusion implementation; NMI safety and process/thread subsystem SMP coverage remain separate constraints. |
| #763 | Cross-process Windows HANDLE transfer | Open Draft, stacked on #761; exact head Build/Boot #47479607511 and Security #47479607505 successful. |
| #764 | Authorize guest HANDLE transfer through process handles | Open Draft, stacked on #763; exact head Build/Boot #47480846168 and Security #47480846133 successful. |
| #766 | Linux VFS open-file-description contract and FD namespace | Open Draft, stacked on #764; exact head Build/Boot #47538521822 and Security #47538521811 successful. |
| #767 | Windows HANDLE waitability contract | Open Draft, stacked on #766; Build/Boot #48375977459 was in progress at audit time; Security #48375977469 succeeded. |

### Cross-phase execution rule

- The Phase 1 process ABI and reap lifecycle are prerequisites for a production DML backend. The DML backend PR #778 currently documents force-stop-only teardown and explicitly is not a graceful desktop logout/service protocol.
- Phase 2 guest HANDLE/FD tables are separate namespaces adapted over native objects; they do not by themselves prove all Windows waitability, Linux open-description semantics, or cross-session authorization paths are fully integrated.
- Keep PRs open and unmerged until source review, dependency ordering, exact-head tests, and repository review policy are satisfied. Do not rewrite/rebase stacked branches blindly; first inspect commit ancestry and conflicts.
- No Phase 1/2 completion claim is made by this status refresh. Phase 3 remains in progress; no SMP claim is made for process registry, scheduler, IPC, or service-manager concurrency.


### Newly confirmed Phase 2 integration failure — PR #767

- Rechecked PR #767 after its previously running Build/Boot workflow completed. Exact head remains `f95033011030250c1765bfc3215f5492be3792a0`; Security Architecture run #48375977469 succeeded, but Build/Boot run #48375977459 failed in the ISO QEMU boot-marker stage.
- The kernel serial log reports `ERROR thread kernel self-test failed rc=0xFFFFFFFFFFFFFC15` (signed -1003). The required cooperative-scheduler TSS RSP0 milestone is therefore absent because the kernel self-test failed earlier; this is not merely a stale CI marker.
- The failing assertion is in `thread_kernel_selftest()`: after publishing a coordinated EVENT owner link through `thread_wait_primary_test_ops`, it expects `thread_wait_registration_valid(&probe)` to reject the synthetic table and `thread_process_termination_preflight(termination_probe_process)` to reject termination. The combined assertion returns -1003 if either expectation is violated. The exact failing subcondition is not yet isolated; do not guess or weaken the test. Next action is to split the assertion into independently diagnosable checks, confirm registry membership and trusted EVENT-op identity, then fix the production/test contract and rerun full QEMU.
- PR #767 remains Draft/Open and must not be treated as passing until this exact-head boot regression is fixed and rerun.


## Phase 3 execution refresh — 2026-12-10

This refresh supersedes stale head/status references in the 2026-12-09 checkpoint above. It records current GitHub branch heads and exact workflow evidence; it does not declare any phase complete.

### DML workstream

- **PR #772 — DML orchestration:** exact head `5152a0731264daff793680dc800f4e8b55bd82a4`. Build/Boot run #48378264475 and Security Architecture run #48378264514 succeeded. Scope is backend-neutral DML dependency ordering, mock-backed start/stop, rollback and cleanup retry. This is host-side orchestration evidence, not production process launch or kernel session management.
- **PR #778 — native DML adapter:** exact head `5cf680e0bb720e4a8f6facaa305dd63fd353bc32`. Build/Boot run #48378374211 and Security Architecture run #48378374240 succeeded. The adapter is host-tested through injected syscall transport; it has no demonstrated CPL3 launch through the adapter. Its stop path is force-stop-only and is explicitly not a graceful service/logout protocol.
- **PR #780 — DML session identity:** exact tested head `cfc687ec42ae83e84c81a6a5b136ae894e40674c`. Build/Boot run #48374962661 and Security Architecture run #48374962811 succeeded. The Build workflow selected documentation/architecture and DML host tests; kernel build and QEMU were skipped. The identity is a DML-local stale-reference token, not an authorization capability. Its branch is 5 commits behind and diverged from the current #772 branch; ancestry/conflict reconciliation is required before integration.
- **PR #779 — this audit:** documentation-only. It does not add kernel session APIs or production service behavior.

### Phase 1 / Phase 2 prerequisite refresh

- **PR #642:** open, non-draft, unmerged. Exact branch head `a6df5f13d26d30a2f21587ad893b75f8089179ac`; Build/Boot #46412287902 and Security #46412288029 succeeded. The branch is diverged from current `main` (5 commits behind); GitHub reports it non-mergeable. No submitted review was found.
- **PR #749:** open Draft. Its recorded exact head `869170c4d6619ca5b67db434fd69bd2bbb95fafa` has Build/Boot #47479291852 and Security #47479291849 successful. It remains unmerged and unreviewed.
- **PR #758:** open Draft. Exact head `156eb5e9a8a35e5383d11e4fef17ddd58afe4d5f`; Build/Boot #48373606602 and Security #48373606574 succeeded. This is a VFS-backed spawn path/ABI integration slice; it does not supply a blocking, lost-wakeup-safe parent wait or graceful child-stop protocol.
- **PR #766:** open Draft. Exact branch head `2ec2e52dd7fc3b904b54e2aced5f29b233deba7e`; Build/Boot #48377850217 and Security #48377850085 succeeded. The Linux FD/open-file-description baseline does not complete Linux exec or the broader Phase 2 waitability work.
- **PR #767:** the pre-fix head `11e48a7d94d5ab9af69bd91efb540ac71a87f78f` failed Build/Boot run #48449082581 in ISO QEMU. The serial log reports `thread_kernel_selftest()` return `-10032`; the required cooperative-scheduler TSS RSP0 milestone is absent. A focused self-test expectation correction was committed as `b6f1a9165adbc2d0939ff9a8784563531dde915f`. Security Architecture run #48450092457 succeeded on the fix head; Build/Boot run #48450092461 was still in progress at this refresh. No QEMU PASS is claimed for the fix head.

### Phase 3 exit-gate status

The DML runtime still supports one active root session per runtime and serializes operations through a single-owner callback guard. The existing native adapter cannot gracefully stop services and is not enabled for a user-facing session. No production suspend/resume process API, multi-session concurrency, session-scoped IPC/EVENT authorization, production CPL3 DML launch, or SMP-safe scheduler/process/service synchronization has been demonstrated.

The DML identity token must not be treated as a security boundary. Cross-session authorization must be enforced by kernel-owned handles/capabilities and validated IPC/EVENT contracts. The current evidence supports only a partially implemented DML orchestration/identity foundation.

**Status remains: Phase 3 PARTIALLY IMPLEMENTED / BLOCKED.** Phase 1/2 PRs remain open and unmerged; the #767 fix is awaiting exact-head Build/Boot completion. No completion or SMP-safety claim is made.


### 2026-12-10 — DML session identity lifetime hardening

- Continued implementation in the existing Phase 3 session-identity PR #780; no duplicate orchestrator or new parallel PR was created.
- Source review found that using only a runtime object's address as the session-reference cookie could allow an old reference to become valid if zero-initialized storage were later reused at the same address and its per-runtime generation restarted.
- Added a monotonically allocated runtime-instance cookie, fail-closed on sequence exhaustion, and retained the runtime-address binding so copied runtime storage at a different address is rejected.
- Added a host regression that stops a session, zeroes and reinitializes the same runtime storage, starts a new session with generation 1, and requires the previous lifetime's reference to return ESTALE.
- Exact candidate head: `b6fdfc25aebf613e0d01dc82d5603e708dde82f6`. Security Architecture run #48457686736: **SUCCESS**. Build/Boot run #48457686752: **SUCCESS**. Its exact-head job verified the PR merge checkout and completed architecture/documentation validation plus `Validate desktop scripts and run DML unit tests` successfully. Kernel build, ISO QEMU, native BIOS QEMU, and unrelated suites were **skipped by changed-path policy**, not passed.
- Result: the DML-local, single-owner session-orchestration foundation (dependency-first start, reverse stop, rollback/retry, health query, generation-bound session references, cross-runtime and storage-reuse stale-token rejection) is implemented and its selected exact-head host CI gates pass. This is Phase 3 implementation progress, not a production desktop session or kernel/SMP validation claim.
- PR #780 remains Draft/Open/Unmerged. Its base is the current PR #772 branch; compare reports 26 commits ahead and 5 behind/diverged. GitHub currently reports mergeable=true, but the dependency must be reconciled/revalidated before Phase 3 acceptance.
- This hardening completes only the DML-local token lifetime gap. It does not provide kernel authorization, SMP-safe concurrent DML, multi-session isolation, production process launch, graceful service shutdown, suspend/resume, or GUI boot.


### 2026-12-10 — Native DML adapter syscall/IPC integration audit

A source-level audit of the exact PR #772 base branch (desktop/dml-session-runtime-reconcile-20261209) found an additional production integration blocker that host-injected adapter tests cannot cover:

- include/abi/syscall.h reserves process syscall numbers 16–19, but kernel/syscall.c on this branch has no dispatcher cases for WAIT, SPAWN, SPAWN_CLEANUP_RETRY, or TERMINATE. The dispatcher falls through to PROSENJIT_SYSCALL_ENOSYS. Therefore PR #778's injected transport tests do not demonstrate that its real int 0x80 backend can launch, wait for, or stop a process on this base.
- The process ABI compatibility declaration in user/desktop/dml_native_abi.h is explicitly a compile-time fallback. The canonical include/abi/process.h was not present on the inspected base ref.
- The current IPC syscall surface exposes send/receive against an already-held IPC handle. The inspected DML/process ABI does not yet establish a trusted bootstrap path that gives a newly spawned desktop service a session-scoped control endpoint and gives the session manager the corresponding owner capability.
- PR #778's stop callback is force-stop-only. It cannot be enabled for user-facing session shutdown until a kernel-authorized graceful-stop handshake, timeout/cancel behavior, and post-exit wait/reap contract are implemented and tested.
- The adapter's source comments also contain stale syscall-number wording (ID 12/9) in dml_native_backend.h; the actual constants in dml_native_abi.h are 16/17/18/19. Correct this documentation before treating the adapter as review-ready.

Required sequence: (1) reconcile and land the canonical native process ABI/dispatcher stack; (2) add a capability-safe session-control endpoint bootstrap to process creation; (3) define graceful-stop request/acknowledgement and timeout/escalation semantics; (4) add CPL3 tests for spawn, control-channel handoff, graceful exit, timeout, authorized force-stop, wait/reap and cleanup retry; (5) only then connect the native adapter to DML startup and shutdown. Keep the backend disabled for interactive sessions until these gates pass.

This is a source audit, not a runtime test. It does not claim the process syscalls are implemented or that IPC bootstrap is impossible in every future design; it records that neither contract is present in the inspected branch. Phase 3 remains IN PROGRESS / BLOCKED.


### 2026-12-10 — Session-control IPC bootstrap prerequisite

The IPC source audit narrows the graceful-stop blocker further:

- The kernel has IPC channel send/receive, waiter registration, wakeup, revoke and destroy primitives. The syscall surface sends/receives only through a capability handle already present in the caller's handle table.
- Current user-space ABI has no IPC_CREATE operation. The inspected boot code creates channels in kernel-owned storage and grants handles to known boot/test processes; DML cannot create an owned session-control channel through the public ABI.
- PROCESS_SPAWN request v1 contains executable path, argv and envp offsets only. It has no initial-handle transfer list or session-control bootstrap field. HANDLE_TRANSFER targets an already registered process PID and therefore cannot solve the pre-launch bootstrap by itself.
- Consequently, a graceful stop protocol needs two kernel-owned pieces before user-space DML can use it: a safe IPC endpoint creation/ownership API and an atomic spawn-time capability handoff (or an equivalent race-free bootstrap mechanism). A user-provided numeric handle or PID is not an authorization substitute.
- The channel must remain owned/referenced until both manager and child references are closed; teardown must revoke/wake waiters and defer reclamation until no active waiter or in-flight operation can retain a raw pointer. Reuse the existing object/IPC lifecycle owners rather than creating a parallel DML channel pool.

This makes the next implementation dependency explicit: extend the existing IPC/object lifecycle stack and the canonical process spawn ABI, then add CPL3 tests for endpoint creation, one-time child handoff, cross-session denial, graceful STOP/ACK, child exit/wait/reap, timeout and channel teardown. No new IPC_CREATE or spawn-handle ABI is claimed by this document. Phase 3 remains IN PROGRESS.


### 2026-12-10 — Atomic DML control-plane serialization

- Continued the existing PR #780 session-identity workstream; no duplicate PR or runtime implementation was created.
- Replaced the non-atomic callback-only guard with a GCC atomic try-gate around every public DML runtime API. Concurrent runtime calls fail fast with ESTATE; callbacks execute while the gate is held, so same-runtime and cross-runtime re-entry cannot race lifecycle state, active order, or session-generation updates.
- Added a pthread host regression: one thread blocks inside the start callback while another calls the active query; the concurrent query must return ESTATE, then the first thread is released and the session stops cleanly.
- The DML manager/catalog is required to remain immutable while the runtime is active. This is serialized DML control-plane access, not parallel multi-session support and not kernel/process/IPC/scheduler SMP certification.
- Candidate PR #780 branch head after the source/test/header changes: `17559604646b610ab90758407a63e4a3b0e735a7`. Build/Boot workflow status must be checked against this exact head before claiming validation.

- Extended the session-reference regression matrix to reject nonzero reserved fields, zero generations, wrong-but-in-range root IDs, altered runtime cookies, altered runtime addresses, and out-of-range catalog IDs with the appropriate EINVAL/ESTALE results. Candidate source/test head is now `cc6f874884c1b1069c81f7cc702830f6cccb0f0e`; exact-head CI must be checked separately.


### IPC channel lifetime audit — in-flight operation pinning

A deeper review of the current IPC owner contract found that a dynamic user-space channel cannot safely be exposed by merely allocating a channel and installing a handle:

- The IPC_SEND/IPC_RECEIVE syscall paths validate the handle-table entry and then pass its raw object pointer into channel operations. The inspected paths do not acquire an object reference that pins the IPC object for the duration of the operation.
- A concurrent HANDLE_CLOSE can therefore race an in-flight syscall unless the syscall acquires an operation reference atomically with handle validation. The owner-side channel destroy API explicitly requires quiescing raw-pointer callers, but the public IPC syscall path does not currently demonstrate that quiescence.
- object finalizers run synchronously after the object lock is released. However, ipc_channel_destroy currently invokes object_release_owner while still holding the channel lock and then continues to touch/unlock the channel. A finalizer that frees or recycles dynamically allocated channel storage at that point would create a use-after-free/reuse race.
- The safe prerequisite is an atomic handle-acquire-and-retain operation (or equivalent operation pin), followed by guaranteed release on every syscall exit; then redesign channel owner teardown so finalization/reclamation occurs only after the channel lock is no longer held and all waiters/in-flight operations are quiescent. Failed teardown must retain a retryable owner token and must not recycle the slot.

Do not implement IPC_CREATE or a DML session-control channel pool until these object/IPC lifetime rules are enforced and regression-tested. This is the concrete safety reason the session-control bootstrap remains blocked, not merely missing API plumbing.


### 2026-12-10 — Atomic runtime gate exact-head validation

Candidate PR #780 head `cdc847b1bd0a970f5a03f761e85e494dc24b6894` has now passed both exact-head workflow gates:

- Security Architecture run `48462701885`: SUCCESS.
- Build and boot-test run `48462701855`: SUCCESS. The changed-path policy selected architecture/documentation validation and desktop script/DML host unit tests; the pthread concurrency regression and session-reference validation matrix ran in the desktop unit-test step.
- Kernel build, ISO QEMU, and native BIOS QEMU were not selected and therefore were not executed. This pass is not kernel/CPL3 or desktop GUI boot evidence.

The PR remains Draft/Open/Unmerged and still needs the process syscall, IPC control-channel bootstrap, graceful shutdown, and real CPL3 lifecycle integration described above.


## 2026-12-10 — Phase 3 DML identity and serialization revalidation

- Refreshed PR #780's base from the earlier PR #772 checkpoint `7d8bade0be8f8cb6194e8c763b559e5e1b565a0d` to the current PR #772 head `5152a0731264daff793680dc800f4e8b55bd82a4`. The stacked PR remains mergeable and its changed-file set is limited to the DML runtime/header/tests/status document.
- Added a session-reference output-preservation regression: when the runtime retains tracked processes but has no valid root, `get_session_ref()` returns ESTATE and leaves the caller's output unchanged.
- Exact PR #780 head `1bbe1bfba03beb30481aaf590d1fbf589b7d16f7`: Security Architecture run #48463093242 **SUCCESS**; Build/Boot run #48463093171 **SUCCESS**. The Build job verified the merge checkout, architecture/documentation contracts, DML manager/runtime host tests (including pthread concurrency and session-reference tests), kernel build, exFAT check, and ISO QEMU boot. Native BIOS QEMU was skipped by changed-path policy and is not claimed as passed.
- This validates the DML-local session identity/serialized-control-plane foundation on the refreshed #772 base. It does not demonstrate a production native DML session, graceful service shutdown, IPC bootstrap, suspend/resume, multi-session isolation, CPL3 adapter launch, or SMP safety.

### IPC control-channel prerequisite clarification

The object-wide finalizer callback in PR #761 is dispatched after the *object lock* is released, but the current `ipc_channel_destroy()` still calls `object_release_owner()` while holding the separate channel lock. Therefore a channel finalizer can still run while that channel lock is held. The earlier audit finding remains valid: teardown must use a deferred-finalizer event and dispatch it only after the channel lock is released. Separately, IPC_SEND/IPC_RECEIVE still dereference the native handle-table entry after an unretained check; a new atomic handle-acquire-and-retain API must pin the object for the complete syscall operation, including the transition from empty RECEIVE to registered waiter. Do not add IPC_CREATE or transfer a session-control handle through spawn until both lifetime gates are tested.


### PR #781 — IPC operation-lifetime prerequisite (2026-12-10)

The audit-found raw-pointer lifetime gap is now being addressed in a dedicated prerequisite branch/PR, without duplicating the existing DML or IPC owner work:

- `handle_acquire()` atomically validates the native handle token, generation, rights, object type/state and retains the object under the object lock.
- IPC_SEND/IPC_RECEIVE now hold an operation reference for every direct channel pointer use; IPC_RECEIVE drops that pin only after a successful waiter registration has taken its own reference.
- Each IPC waiter owns one channel reference until send/wake, thread cancellation, or revoke removes it. Self-tests now assert reference counts through those paths and clean up the kernel test channel owners.
- PR #781 is Draft/Open on top of the existing Phase-2 open-description branch. Candidate head at this audit point: `bb1e4e54ff3b3b3f8e3b174f2f47a6b3e58c7b74`; Security Architecture is SUCCESS and Build/Boot is still running. No exact-head kernel/QEMU pass is claimed yet.
- This prerequisite does not create user-space IPC channels and does not solve dynamic channel finalizer ordering, spawn-time capability handoff, graceful STOP/ACK, or SMP scheduler locking. Those remain explicit gates before DML can use a session-control channel.

If exact-head kernel/QEMU validation passes, PR #770's base will be moved onto this IPC-lifetime prerequisite so the existing DML PR stack inherits the fix. Do not claim Phase 3 completion before that dependency is integrated and the remaining session-control path is tested.

- Latest PR #781 candidate after moving channel teardown behind all shared-channel regressions: `f80162b3163236ca9a43b497815dc1175f7714fc`. Exact-head Build/Boot is pending and Security Architecture is running; the previous ISO QEMU failure remains open until this head is verified.


## 2026-12-10 — Phase 3 DML session-orchestration foundation gate

**Foundation status: COMPLETE at the DML/userspace orchestration boundary.** This supersedes earlier audit checkpoints that predate the refreshed #772/#780 heads; it does not waive the separate production integration gates below.

- PR #772 current head `5152a0731264daff793680dc800f4e8b55bd82a4`: Build/Boot #48378264475 and Security Architecture #48378264514 succeeded. The tested scope is the backend-neutral DML dependency/session orchestrator and its host regression suite.
- PR #780 is now based on that exact #772 head. Exact PR #780 head `1bbe1bfba03beb30481aaf590d1fbf589b7d16f7`: Build/Boot #48463093171 and Security Architecture #48463093242 succeeded. The Build job verified the PR merge checkout, architecture/documentation contracts, DML manager/runtime tests (including pthread concurrency and session-reference regressions), warnings-as-errors kernel build, exFAT check and ISO QEMU boot. Native BIOS QEMU was skipped by changed-path policy.
- The completed DML foundation now includes dependency-first start, reverse-order stop, rollback and retryable cleanup, single-root session health reporting, runtime-local session references, monotonically increasing 64-bit generations and runtime-instance cookies, stale-after-stop/restart and cross-runtime/storage-reuse rejection, fail-closed generation exhaustion, and an atomic nonblocking gate across all public runtime APIs. Concurrent callers fail fast with ESTATE; backend callback re-entry is rejected.
- Regression coverage also proves that an unhealthy/incomplete runtime does not overwrite the caller's session-reference output, and that the serialized runtime gate rejects a concurrent query while start is blocked in a backend callback.

**Phase boundary:** This completes the Phase 3 *session-orchestration foundation*, not a production desktop session. A DML session reference is not a kernel capability or authorization grant. The following remain separate production-integration gates and must not be claimed complete: real CPL3 process launch through the reviewed ABI, spawn-time IPC/bootstrap-handle transfer, safe IPC operation pinning and channel finalizer ordering (being hardened on the existing Phase 2 object branch), graceful service stop/timeout/cancellation, suspend/resume, multi-session isolation/concurrency, session-aware IPC/EVENT authorization, display/input/compositor integration, physical hardware and SMP validation. The native DML adapter in PR #778 remains force-stop-only and host-tested through an injected syscall transport; it has no demonstrated CPL3 launch.

PR #772, #778 and #780 remain Draft/Open/Unmerged; exact-head CI does not substitute for formal review, dependency-stack reconciliation or merge approval. No merge was performed.


### 2026-12-10 — IPC operation pin and channel-finalizer prerequisite verification

- PR #761 exact head `6d833d77f04342e6d0fada585786ecc34b7675c6` adds atomic native `handle_acquire()` and `process_acquire_handle()` operations. The handle-table slot/generation/rights/type check and strong object reference increment happen under the same global object/handle lock.
- IPC_SEND and IPC_RECEIVE now hold that operation reference across usercopy and channel access. RECEIVE keeps the pin until either the message is consumed or the waiter registration has taken its own channel reference; all return paths release the operation pin.
- `process_handle_type()` and `process_revoke_handle()` no longer dereference a raw native handle-table object pointer after a separate unretained check.
- `object_release_owner_deferred()` now separates finalizer detachment from callback dispatch. `ipc_channel_destroy()` dispatches its finalizer only after releasing the channel lock. Regression coverage re-enters the channel lock from the finalizer and verifies an operation pin prevents destroy after handle close.
- Exact-head Security Architecture #48464538037 **SUCCESS** and Build/Boot #48464538052 **SUCCESS**, including kernel build, ISO QEMU and native BIOS QEMU.
- This closes the specific IPC operation-lifetime and channel-lock/finalizer-order findings on PR #761's tested head. It does not create IPC_CREATE, transfer a session-control handle during spawn, or provide graceful service shutdown. Those are still required before a production DML session-control channel can be used.



### PR #781 exact-head kernel and ISO QEMU PASS — 2026-12-10

- PR #781 candidate `e560365367ee3f9f061f4d5c51814f7d579024e8`: Security Architecture #48464653074 SUCCESS; Build/Boot #48464653094 SUCCESS.
- Exact Build/Boot selected kernel/boot-artifact build, timer IRQ invariants, exFAT formatter and ISO QEMU. QEMU logs include successful process-exit IPC waiter cleanup, wait/wakeup, early-wakeup retry, queued-message race, cancellation/wake recovery, native object/handle lifecycle, object-wide revocation and IPC channel owner-lifecycle markers.
- Native BIOS QEMU was skipped by changed-path policy. This is not a BIOS validation claim.
- The handle operation pin and waiter-reference lifetime gap is now implemented and ISO-QEMU validated on PR #781's branch. User-space IPC_CREATE, spawn-time capability handoff, finalizer-safe dynamic channel reclamation, graceful STOP/ACK, and SMP scheduler/IPC synchronization remain open.
- Next integration action: merge the PR #781 dependency into the existing PR #770 → #772 → #778/#780 stack without duplicating source work, then continue with the channel-creation/bootstrap contract.


### 2026-12-10 — Verified IPC lifetime prerequisite integrated into DML stack

- PR #781 exact-head `e560365367ee3f9f061f4d5c51814f7d579024e8` passed Security Architecture #48464653074 and Build/Boot #48464653094, including kernel build and ISO QEMU. The process-exit IPC waiter cleanup, block/wakeup, early-wakeup retry, queued-message race, cancellation/wake recovery, object lifecycle and channel owner-lifecycle markers were present in QEMU logs. Native BIOS QEMU was skipped.
- Integrated PR #781 into the existing desktop dependency stack without duplicating its source: #770 branch merge commit `078fbc5dbc3bcab9fb797e6deba3f0da7e6e5fc2`; #772 branch merge commit `d197ada467afb4fb12e540748aa2722930db7b1b`; #778 branch merge commit `72772a8e3d8ccb66e17c8247967549b88e203132`; #780 branch merge commit `2a49dda5183865fdde695c8c794ef616e4ac3ed8`.
- PR #770's exact-head Security Architecture #48465215705 and Build/Boot #48465215728 passed. For the integrated DML heads, Security Architecture passed (#772 #48465299506, #778 #48465366759, #780 #48465426870); their Build/Boot runs were still in progress at this log point and must be checked on exact head.
- The operation-pin prerequisite now sits beneath the DML stack. It does not provide IPC_CREATE, spawn-time capability handoff, dynamic channel finalizer-safe reclamation, graceful STOP/ACK, or real desktop CPL3 execution.


### 2026-12-10 — refreshed DM stack snapshot after session-identity CI

Latest branch snapshots after concurrent integration updates:

- PR #770 catalog head `078fbc5dbc3bcab9fb797e6deba3f0da7e6e5fc2`: Build/Boot #48465215728 and Security #48465215705 SUCCESS. Its base currently points at IPC-pin head `390c7ba1c56cce93c7d0266397cef6aa08fe21e3`; the IPC-pin branch has since advanced, so the stack still needs one final source-head sync after that branch settles.
- PR #772 DML orchestration head `d197ada467afb4fb12e540748aa2722930db7b1b`: Build/Boot #48465299513 and Security #48465299506 SUCCESS.
- PR #778 native process adapter head `72772a8e3d8ccb66e17c8247967549b88e203132`: Build/Boot #48465366761 and Security #48465366759 SUCCESS.
- PR #780 session identity head `2a49dda5183865fdde695c8c794ef616e4ac3ed8`: Build/Boot #48465426846 and Security #48465426870 SUCCESS. Build included DML runtime/manager tests, kernel build and ISO QEMU boot; native BIOS was skipped by changed-path policy.
- PR #781 IPC/process prerequisite is actively advancing. Current head `f2970b3b2fe0148227390fdd1ec02fb88ff51d7d` includes a new copy-before-reap user-wait implementation; Security #48466906176 SUCCESS and Build/Boot #48466906224 IN PROGRESS. Do not treat the new process-wait work as passed until that exact-head run completes.

The DML session-orchestration foundation remains complete at its defined backend-neutral boundary. The broader production desktop stack is not yet fully synchronized: wait for PR #781's current head to stabilize, sync the latest IPC/process base into the catalog/DML stack, then rerun exact-head checks. No merge or hardware/SMP claim is made.


### 2026-12-10 — DML graceful session-control implementation (validation in progress)

- PR #781 kernel candidate adds IPC_CREATE (syscall 20) with two independent kernel-owned IPC queues, IPC_TRY_RECEIVE (21), cooperative SCHED_YIELD (22), and spawn request ABI v2. The parent-to-child queue is transferred to the child with READ-only rights; the child-to-parent queue is transferred with WRITE-only rights. The child receives these local handles in RDI/RSI before its initial frame is published.
- The kernel rejects missing, equal, aliased, wrong-type, or insufficient-rights control endpoints. Both objects are pinned and checked for distinct identity before transfer; partial transfer failure is rolled back with the unpublished child.
- Kernel IPC_CREATE uses bounded static channel slots with object finalizers. The factory reference is dropped with object_release() so the remaining process handles own the object; the last handle close reclaims the slot.
- PR #778 native DML candidate uses spawn ABI v2, sends STOP on the parent-to-child endpoint, polls ACK on the separate child-to-parent endpoint, yields cooperatively, waits/reaps, then closes both endpoints. Timeout retains the backend slot for retry. Force termination is opt-in only.
- Added a reusable event-loop helper and a required manifest feature bit, PROS_DML_FEATURE_SESSION_CONTROL_V1. The native backend refuses to launch a manifest that does not explicitly opt into this control contract.
- DML host test head 059cf48737fc3dc4442f26e268be17d7256e5734 passed Security Architecture and Build/Boot, including the selected DML host regression suite. The newer feature-gate/doc head a3112ce84ee1f1a1c2b7ef13c508c7a303b72b43 has CI IN PROGRESS.
- Kernel head de9e84503644a19bade3e565b481fd9a3f83c30b: Security Architecture #48493014267 SUCCESS; Build/Boot #48493014327 IN PROGRESS. An earlier QEMU attempt exposed IPC_CREATE factory-reference handling; the reference-release path was corrected, and the exact latest head must be rechecked before accepting the CPL3 STOP/ACK milestone.

Phase 3 remains IN PROGRESS. Do not mark complete until exact-head kernel QEMU proves endpoint creation, spawn-v2 transfer, CPL3 STOP/ACK, process exit/reap and both endpoint closes; PR #778 exact-head host tests pass; the DML stack is reconciled onto the current kernel base; and production desktop entrypoints actually integrate the event-loop helper. SMP/multi-session synchronization and real GUI boot remain separate validation gates.


## 2026-12-13 — Phase 3 execution re-audit

This checkpoint refreshes the Phase 3 status against live PR heads and exact-head Actions runs. It does not supersede source-level implementation requirements or treat separate-branch test results as one combined integration pass.

### Repository and PR state

- Repository default branch is `main`; the Phase 3 audit, DML orchestration, native adapter, and kernel integration work already exist on their respective branches. No duplicate branch or PR was created.
- PR #779 (this audit branch) remains Draft/Open/Unmerged at the audited head. Its Build/Boot run 48830802420 and Security Architecture run 48830802411 completed successfully.
- PR #772 DML orchestration head `d197ada467afb4fb12e540748aa2722930db7b1b`: Build/Boot run 48465299513 and Security Architecture run 48465299506 succeeded.
- PR #778 native DML adapter head `90809abd55e5a1ec580d26cb4ea5cc168ebe1e2d`: Build/Boot run 48692840244 and Security Architecture run 48692840192 succeeded. These include DML host tests, not a real CPL3 DML process launch.
- PR #784 integrated DML/kernel ABI source head `4877c728b0935067f802bdd0e74b69b41a1d01b4`: Build/Boot run 48698256797 and Security Architecture run 48698256781 succeeded. The Build workflow selected DML host tests; kernel/QEMU validation is separately recorded on the kernel dependency branch.
- PR #783 IPC receive-copyout transaction head `31ace3438b265949b3ff4bc311dc179a2e269700`: Security Architecture run 49067328923 succeeded; Build/Boot run 49067328864 was still in progress at this checkpoint.
- PR #788 mixed blocking WaitAny/WaitAll head advanced from `fc0fe9ad5c7c82321e331d86f59291d65f5dbaee` to `d4906c83e2505ef522031c39a74ccec4f30ea7f7`. The former exact-head Build/Boot run 49016796430 failed compiling `kernel/syscall.c` because the Wait ABI comment was prematurely closed, which caused the subsequent helper to be parsed incorrectly. Commit `d4906c83e2505ef522031c39a74ccec4f30ea7f7` repairs the comment boundary. The new exact-head Build/Boot run 49067395271 was in progress; Security Architecture run 49067395274 succeeded. Do not count the new Build/Boot as PASS until it completes.

### Confirmed implementation boundary

- The canonical architecture remains userspace DML orchestration over kernel-owned process, HANDLE/capability, and IPC authority. No parallel kernel session manager was introduced.
- DML source includes dependency-ordered start, reverse-order stop, rollback/retry, bounded lifecycle events, generation-bound runtime-local identity, stale-reference rejection, a serialized runtime control plane, native process adapter, executable-verifier gate, and capability-scoped STOP/ACK control endpoints.
- PR #784 uses the canonical shared process/syscall ABI headers and removes its local syscall-number/fallback ABI duplication.
- The DML native backend and STOP/ACK helper are currently host-tested through injected/mock syscall transports. The integrated DML source is not yet demonstrated launching a real CPL3 child through the native adapter and completing STOP/ACK, wait/reap, endpoint closure, and resource-baseline restoration in one QEMU regression.
- The runtime currently supports one active root session per runtime instance. Parallel multi-session orchestration and suspend/resume are not implemented.
- DML lifecycle events are not kernel EVENT objects and do not provide kernel-enforced session-scoped EVENT authorization. Session-associated service restart/supervision and full kernel service-manager registration are not implemented.
- Scheduler/service-manager locking remains UP-oriented in the audited architecture. Host pthread stress is not proof of kernel SMP safety or physical hardware validation.

### Remaining dependency-ordered gates

1. Complete exact-head Build/Boot for PR #783 and PR #788; inspect complete logs and preserve failures as failures until fixed and rerun.
2. Add a production CPL3/QEMU DML fixture that exercises trusted spawn-v2, IPC STOP/ACK, child exit, parent wait/reap, both endpoint closes, and process/handle/channel counts returning to baseline.
3. Add negative CPL3 regressions for executable trust denial, malformed/unauthorized control endpoints, malformed ACK, child crash, timeout, and cleanup retry.
4. Integrate the STOP/ACK helper into a real DML-managed service event loop; host protocol tests alone do not prove an application participates in graceful shutdown.
5. Define service crash/restart policy and test failure propagation and retry, or explicitly keep unsupported behavior fail-closed.
6. Define suspend/resume only after a reviewed native process/scheduler contract exists; do not simulate it in DML alone.
7. Keep multi-session isolation and concurrency gated until session identity, resource association, IPC/EVENT authorization, and ownership are enforced consistently.
8. Reconcile and obtain independent review/merge approval for the Phase 1/2 prerequisite PR stack (#777, #781, #782, #783 and related native process ABI/object-lifecycle PRs). Draft/unmerged dependencies are not a completed integration gate.
9. Run the required exact-final-head warnings-as-errors, static/security, kernel/QEMU, ABI, IPC/EVENT, and applicable SMP tests after the final combined ancestry is stable.

**Status at this checkpoint: Phase 3 PARTIALLY IMPLEMENTED / IN PROGRESS.** No Phase 3 completion claim is made. The DML foundation and host/security validation are present, but real CPL3 integration, production failure/security regressions, reviewed dependency integration, and SMP/multi-session gates remain open.


### 2026-12-13 — CI failure follow-up

- PR #783 exact-head Build/Boot run 49067328864 failed during ISO QEMU boot after the kernel printed `IPC channel owner-lifecycle self-test failed rc=0xFFFFFFFFFFFFFFF1` (self-test return -15). Earlier kernel milestones, including object/handle lifecycle and capability revocation, had passed. The failing assertion is the new IPC receive-reservation test that sends a second message while a synthetic blocked waiter remains queued. The previous compound assertion did not identify which subcondition failed.
- Added deterministic subcondition return codes in commit `86836dc0c10d776863ae5a84ff02e088506f0b24` to distinguish send failure, waiter-count mutation, waiter identity mutation, and queue-count mismatch. Exact-head Build/Boot run 49067604879 was pending and Security Architecture run 49067604859 was in progress at this update. Root cause and fix are not yet established.
- PR #788 exact-head Build/Boot run 49067395271 failed QEMU after compilation and host DML tests succeeded. The required marker `coordinated IPC production signal/revoke worker handoff passed` was absent. QEMU diagnostics locate the last worker execution at `wait_worker_entry+0x542`, immediately after its STI/HLT park sequence; this is evidence of a stalled worker-handoff path, not proof of the underlying cause. Security Architecture run 49067395274 succeeded. Keep this PR failing until the IPC worker handoff is diagnosed, corrected, and rerun.
- PR #779 audit documentation commit `9a5dfba435a84df25ace9119e876d73aa4ba8984` passed exact-head Build/Boot run 49067476906 and Security Architecture run 49067476874. Documentation checks passing do not imply the dependent implementation PRs pass.


### 2026-12-13 verification refresh — supersedes earlier pending notes

- Phase 2 IPC receive-copyout PR #783 is now validated at exact head `86836dc0c10d776863ae5a84ff02e088506f0b24`: Build/Boot #49067604879 and Security Architecture #49067604859 succeeded. The owner-lifecycle regression was corrected to use a valid blocked IPC waiter registration and an explicitly retained object reference.
- Phase 2 wait-coordinator stress PR #785 passed Build/Boot #49014221351 and Security Architecture #49014221535 at exact head `fe61232082cf83ff690164cc8f24d4ac8540dbdd`. PR #788 adds blocking mixed-owner WaitAny/WaitAll coverage; its malformed C comment was fixed, but the subsequent QEMU run timed out at the new test's diagnostic step 36. The current branch splits that assertion into diagnostic checkpoints and requires a fresh exact-head run.
- Phase 2 Windows HANDLE waitability PR #767 passed Build/Boot #49006429973 and Security Architecture #49006429841 at exact head `5cc568ffffaabad5f5e94498708c4e40e4fce54c`. Phase 1 direct-child termination PR #777 passed Build/Boot #48700127940 and Security Architecture #48700127945 at exact head `30bd8a601f4e66e16eaf70ee46eed6b39127f020`.
- Phase 3 DML/kernel ABI integration PR #784 passed Build/Boot #48698256797 and Security Architecture #48698256781 at exact head `4877c728b0935067f802bdd0e74b69b41a1d01b4`; DML host tests ran. This does not prove the real CPL3 session launch/STOP/ACK/wait/reap path. Its base dependency PR #783 has since advanced, so revalidate the combined ancestry after dependency integration.
- The implementation remains a DML userspace orchestration foundation, not a kernel session authority. It has dependency-ordered start/stop, generation-bound runtime-local references, lifecycle events, a mandatory executable verifier callback, native process ABI adapter, and a STOP/ACK helper. It does not yet provide suspend/resume, real CPL3 DML launch/shutdown proof, service restart/supervision, multi-session isolation, or kernel-enforced session-scoped IPC/EVENT authorization.
- All listed PRs remain open Drafts unless GitHub state is changed separately. CI success is scoped to the exact commit and selected workflow steps. No merge, independent review, full SMP certification, or Phase 1–3 completion is implied by these results.

**Current status: Phase 1/2 — implementation slices exist, but dependency PRs remain open and review/merge integration is incomplete. Phase 3 — PARTIALLY IMPLEMENTED / IN PROGRESS.**


### CI status correction — latest exact heads

- PR #783 diagnostic commit `86836dc0c10d776863ae5a84ff02e088506f0b24` completed Build/Boot run 49067604879 SUCCESS and Security Architecture run 49067604859 SUCCESS. The previously failing IPC reservation self-test therefore passed on this exact head. The diagnostic split remains useful; the earlier -15 event is not assigned a confirmed root cause.
- PR #788 diagnostic commit `6feb1b4bd102dc24cefb75946bfc311a42f22c7c` still failed Build/Boot run 49067663458 at the same missing IPC production worker-handoff marker; Security Architecture run 49067663378 succeeded. The added per-assertion codes isolate the mixed blocking wait setup checks but did not resolve the downstream QEMU failure.
- Added QEMU serial-tail output to the existing PR #788 workflow in commit `c393da30ea50dd66ea3801572c7b0e53ea134578` so the next exact-head run exposes the final diagnostic markers rather than only the first 160 serial lines. Its exact-head Actions runs had not appeared at this checkpoint.


### Integration branch freshness check — PR #784

- PR #784 remains Draft/Open and unmerged. Its source head is `4877c728b0935067f802bdd0e74b69b41a1d01b4`; its base branch now points to `86836dc0c10d776863ae5a84ff02e088506f0b24`.
- GitHub currently reports `mergeable=false`; compare metadata reports the PR head/base have diverged (26 commits ahead, 7 behind; merge base `ed84a255983283b867ce0ffa7687f7327d89e89f`). The base-side changes since the merge base touch `kernel/ipc.c`, `kernel/kernel.c`, and `scripts/test_timer_irq_assembly.sh`; PR #784's feature-side changes do not list those paths. This file-set comparison is useful evidence but is not a substitute for a refreshed GitHub mergeability result or a tested combined commit.
- The earlier PR #784 Build/Boot and Security PASS runs were on its older source head and do not validate the latest base branch. No merge, forced ref move, or speculative conflict resolution was performed. The branch must be safely synchronized with the latest Phase 2 base and then tested on the resulting exact combined head before integration can be marked PASS.
- No independent review decision was present in the PR metadata at this checkpoint; PR #784 remains Draft/Open.


### PR #784 mergeability refresh — 2026-12-13

- A later live PR refresh now reports PR #784 as mergeable. The current head is `05b5c0b2a626cdaf8cb60b76f5835575c9bc3368`; the earlier `mergeable=false` snapshot was stale and is superseded.
- Exact-head Security Architecture run 49068077755 succeeded. Build/Boot run 49068077770 was in progress at this checkpoint. Its result must be checked before any combined-integration PASS is recorded.
- The current PR #784 head includes a refreshed Phase 2 base audit note. The still-open production CPL3 DML launch/STOP/ACK/reap regression remains a Phase 3 blocker regardless of host-test or security-workflow success.


### Related PR ownership and prerequisite audit

- PR #780 is Closed/Unmerged by explicit supersession, not abandonment: its generation-bound DML session reference, stale-after-stop/restart checks, runtime cookie, and reinitialization guard were integrated into PR #778. PR #778 remains the authoritative native DML adapter branch for that work; no duplicate implementation was created.
- PR #772 (DML runtime) and #778 (native backend) remain Draft/Open/Unmerged and their recorded exact-head Build/Boot and Security workflows passed. PR #782 executable trust gate also remains Draft/Open/Unmerged with recorded Build/Boot and Security success.
- Phase 1 process ABI prerequisites #776 (spawn), #777 (authorized child terminate), and #773 (wait/reap) remain Draft/Open/Unmerged. Related Phase 2 ownership/capability prerequisites #759 and #760 currently report `mergeable=false`; #761, #763, #764, #766, #767, and #781 remain Draft/Open/Unmerged. These are not safe to treat as completed merely because descendant branches compile.
- This audit is scoped to PRs whose titles/source dependencies touch Phase 3 DML/session lifecycle, process/thread/scheduler, IPC/EVENT, HANDLE/object lifetime, and native service integration. Unrelated APIC/network workstreams were not treated as Phase 3 dependencies.


### 2026-12-13 — mixed-owner blocking wait regression resolved on PR #788

- Latest PR #788 exact source head: `c2c904506139f7155b5435ee6b1375c6c8494a94`. Build/Boot run `49078360033` (build job `150967517014`) and Security Architecture run `49078360034` both completed SUCCESS.
- QEMU serial evidence on that exact head includes all of: `mixed EVENT/PROCESS/THREAD immediate WaitAny/WaitAll regressions passed`, `mixed blocking EVENT/PROCESS/THREAD WaitAny/WaitAll regressions passed`, `coordinated EVENT production signal/revoke worker handoff passed`, `coordinated IPC production signal/revoke worker handoff passed`, `coordinated timeout/deadline worker handoff passed`, `CPL3 user-mode and IPC syscall test passed`, and `Phase 1 native process exit/wait/reap lifecycle passed`.
- The prior failure to reach the IPC worker-handoff marker is no longer present on this exact head. The temporary diagnostics used to isolate the earlier mixed blocking wait failure were removed in the final commit; the original regression assertions remain. This resolves the observed #788 QEMU blocker for this branch, subject to normal review/integration.
- PR #788 remains Draft/Open and unmerged. It is a test/hardening branch based on `hardening/wait-coordinator-smp-stress-20261212`; its PASS does not by itself prove that the full Phase 1/2/3 stacked PR ancestry is merged or validated as one final commit.

### Refreshed Phase 3 DML status — remaining production gates

- Current DML integration branch PR #784 remains Draft/Open at `05b5c0b2a626cdaf8cb60b76f5835575c9bc3368`. Its source imports the DML runtime, native process adapter, session STOP/ACK helper, mandatory executable verifier callback, and canonical shared Phase 1/2 ABI headers.
- The DML runtime's single-owner root session, generation-bound runtime-local identity, operation gate, reverse-order shutdown, rollback and retry paths, and mock-transport tests are implemented. This does not provide kernel session object ownership, multi-session isolation, or suspend/resume.
- The DML native adapter is userspace source and the existing desktop CI compiles/tests it on the host with a mock syscall transport. The current QEMU kernel test reaches CPL3 and independently validates IPC/EVENT syscalls, HANDLE operations, process exit/wait/reap and scheduler preemption; it does not invoke the DML adapter from a real CPL3 desktop process.
- Remaining Phase 3 blockers are therefore concrete: (1) build and launch the DML native backend as a real CPL3 program using the canonical ABI; (2) exercise trusted PROCESS_SPAWN V2, per-child IPC STOP/ACK, process wait/reap, handle closure, and baseline resource counts in QEMU; (3) add negative CPL3 authorization/trust-denial, malformed ACK, crash, timeout and cleanup-retry cases; (4) define a reviewed process/scheduler contract before suspend/resume; (5) decide/implement kernel-visible session ownership and cross-session authorization rather than treating userspace generation tokens as capabilities; and (6) add multi-session and service supervision only with explicit architecture/API contracts.
- Dependency PRs #776/#777/#773 and Phase 2 PRs #759/#760/#761/#763/#764/#766/#767/#781 remain open/unmerged. PR #759 and #760 currently report `mergeable=false`; no dependency is to be treated as merged from a passing descendant-branch CI run.
- Status remains **PHASE 3 IN PROGRESS / NOT COMPLETE**. The mixed blocking wait regression is resolved on PR #788's exact head, but the DML-specific real CPL3 session lifecycle and kernel session-isolation contracts are still not implemented/verified.
