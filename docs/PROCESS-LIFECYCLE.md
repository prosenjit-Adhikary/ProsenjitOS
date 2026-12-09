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
