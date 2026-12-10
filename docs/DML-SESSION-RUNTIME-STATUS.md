# DML Session Runtime — Reconciled Status

## Scope of this milestone

This change selectively reconciles the existing DML dependency-order/session-orchestration implementation from the historical DML work with the current desktop catalog branch. It does not copy the historical branch wholesale and does not touch kernel, syscall, display, input, or boot code.

## Implemented in this change

- Restored deterministic dependency-first resolution into the current registry API.
- Preserved bounded traversal, shared-dependency de-duplication, cycle/missing-dependency rejection, and all-or-nothing output publication.
- Added explicit per-profile lifecycle states: STOPPED, STARTING, RUNNING, STOPPING, FAILED.
- Restored the single-owner session orchestrator with reverse-order shutdown, start-failure rollback, retained handles after stop failure, cleanup retry, runtime-storage validation, and callback re-entry rejection.
- Reused the existing runtime regression suite and connected it to the existing desktop-only test entry point.
- Kept the catalog consistency test in that same entry point.

## Important boundary

The runtime's start/stop callbacks are an abstraction. The current tests use a mock backend. This milestone does **not** provide a production native process adapter and does not claim that any desktop process, Xfce session, KDE session, or Windows-compatible shell can be launched.

A production adapter remains blocked on the reviewed public process spawn/wait/termination contract and its executable-trust, usercopy, ownership, and failure-rollback gates. Do not wire the mock backend into boot.

## Validation status

- Source changes are committed on this branch.
- The host regression suite is wired into `scripts/test_desktop_manager.sh`.
- Exact-head CI is required before treating the restored runtime as verified.
- Kernel/QEMU, physical hardware, display/input delivery, and boot-to-desktop runtime are outside this milestone and remain unclaimed.

## Next dependency

Complete and verify the native process-launch ABI and lifecycle contract, then implement a real adapter that returns a stable process handle only after successful launch and reports stop success only after termination and reap have completed.

## Native adapter blocker audit (2026-12-09)

The current source was re-checked against the DML adapter requirements. The following are distinct interfaces and must not be conflated:

| Required operation | Current source evidence | DML consequence |
|---|---|---|
| Spawn an executable by path | Kernel-internal `process_spawn_path_owned()` exists and resolves through the parent's retained root mount. | Not callable by a normal userspace DML service; no public spawn syscall is present in the inspected dispatcher/header. |
| Wait/reap a child | Kernel-internal `process_wait(parent, pid, exit_code)` exists and requires a zombie child. | No public userspace wait syscall; this is not itself a blocking wait operation. |
| Terminate a child | `process_exit()` is the child's own exit path. | No reviewed parent-authorized terminate/stop API was found. A production stop adapter cannot safely kill a desktop process yet. |
| Admit executable bytes | Path spawn checks execute permission and exact-byte admission. Digest-bound local grants are kernel-owned and volatile. | This does not make FatFs or ProsenjitFS production-trusted; caller-provided metadata or a filename must never grant trust. |
| Waitable process notification | The Windows HANDLE waitability work is in a separate Phase 2 PR and its own public wait syscall is still listed as pending. | Do not reuse an incomplete Windows guest HANDLE wait path as the native DML process API. |

### Integration sequence (do not bypass)

1. Review and land the native userspace process ABI contract: bounded usercopy for path/argv/envp, caller/root-mount ownership, execute capability, exact-byte trust admission, PID/handle publication, and failure cleanup.
2. Add parent-authorized graceful-stop/termination semantics and a wait/reap contract with explicit blocking/nonblocking behavior, exit status, timeout/cancellation, and exactly-once cleanup.
3. Add CPL3 tests for spawn success/failure, invalid pointers, permission denial, untrusted executable rejection, child exit, wait/reap, and resource baselines.
4. Only then implement the DML native adapter. It must retain a stable process identity, send a graceful stop request first, escalate only through an authorized termination API, and report stop success only after exit and reap.
5. Keep the adapter unavailable for filesystems whose executable trust remains UNKNOWN.

### Cross-PR ownership

- PR #758 owns the kernel-internal transactional VFS path-spawn chain; do not duplicate it.
- PR #751 owns digest-bound kernel-local executable trust; it does not provide persistent authenticated trust provisioning.
- PR #767 owns Windows HANDLE waitability; its remaining wait syscall/queue work is not the native POSIX process ABI.
- PR #772 owns DML dependency/session orchestration only. It must not implement a parallel process manager or fake public syscall wrappers.

This audit is a source/PR boundary check, not implementation or runtime validation. The latest exact head is `5e9549fa2486e161baff6eb2c59bc5ee8982a644`. At the time of this update, GitHub Actions reports zero workflow runs for this PR branch/head and the exact-head check-runs list is empty. There is no running or pending job, and no CI pass is claimed. The host regression suite has not been executed in this environment.


## Latest DML regression follow-up (2026-12-09)

- Commit `5e9549fa2486e161baff6eb2c59bc5ee8982a644` extends callback re-entry coverage to a second, zero-initialized runtime object and verifies rejected initialization leaves that object byte-for-byte unchanged.
- It also checks that `pros_dml_runtime_active()` rejects callback re-entry without modifying the caller's output pointer.
- These are host-side orchestration tests only. They do not supply a native process adapter, public spawn/wait/terminate ABI, or graphical session support.
- Exact-head CI status: no workflow run/check-run currently exists for this head. Do not report this as PASS or as a pending job.


## Generation-bound session identity slice — 2026-12-09

- Added a runtime-local session reference containing a one-based root catalog ID, a monotonically increasing 64-bit generation for each start attempt, and a runtime-address cookie that rejects cross-runtime token reuse.
- A reference is returned only for a healthy session whose root and every tracked dependency remain RUNNING. The output is preserved when no active session exists or the runtime is unhealthy.
- Validation rejects malformed references and returns ESTALE after stop or when a later session generation replaces the earlier instance. The generation counter is exhausted fail-closed rather than wrapping to reuse an old value.
- The token is scoped to one DML runtime instance. Runtime storage must be zero-initialized and initialized exactly once; reinitialization is rejected so the local generation counter cannot be reset while stale references may exist. It is not a kernel object, a cross-process/global identifier, or an authorization capability; kernel handles/capabilities remain the access-control authority. Production process adapter, suspend/resume, service supervision, and multi-session support remain separate gates.
- Regression tests cover valid identity, output preservation, stale-after-stop, stale-after-restart, and monotonic generation across repeated starts. Exact-head CI is required before calling this slice tested.


## Atomic runtime serialization and exact-head validation (2026-12-10)

- All public DML runtime APIs now use a global atomic nonblocking try-gate. Concurrent calls fail fast with ESTATE; synchronous backend callback re-entry is rejected. This serializes the DML control plane across CPUs but is not parallel multi-session support and does not certify kernel/process/IPC/SMP safety. The manager/catalog must remain immutable while the runtime is active.
- Added a pthread regression that holds the runtime inside a start callback while a second host thread calls active(); the second call must fail with ESTATE, after which start and stop complete normally.
- Added negative session-reference cases for reserved bits, zero generation, a different but valid root slot, altered runtime cookie/address, and out-of-range session ID.
- Exact candidate `cdc847b1bd0a970f5a03f761e85e494dc24b6894`: Security Architecture #48462701885 SUCCESS; Build/Boot #48462701855 SUCCESS. The selected Build/Boot checks included desktop script/DML host tests. Kernel build, ISO/QEMU and native BIOS/QEMU were skipped by changed-path policy.

## Phase 3 production integration gates still open

1. Reconcile the separate Phase-1 native process ABI/dispatcher stack with this DML branch. On the current PR #772 base, syscall IDs 16–19 are reserved but the dispatcher has no corresponding cases.
2. Add a capability-safe session-control channel bootstrap. Current user-space ABI has no IPC_CREATE, and PROCESS_SPAWN v1 has no initial capability handoff.
3. Before exposing dynamic IPC channels, add atomic handle acquire-and-retain for in-flight send/receive operations and safe waiter/finalizer teardown. The current syscall paths pass raw IPC object pointers after handle validation; channel destruction must not reclaim storage while a syscall/waiter can still use it.
4. Define graceful STOP/ACK, timeout/cancel, authorized force escalation, child exit and wait/reap semantics. PR #778 is force-stop-only and its injected transport host tests are not CPL3 launch proof.
5. Add CPL3 end-to-end tests for process spawn, session-control capability transfer, graceful shutdown, timeout, termination/reap, cleanup retry, and cross-session denial.
6. Integrate service supervision, crash recovery, and suspend/resume only after the underlying process and IPC contracts are stable.

**Status: Phase 3 IN PROGRESS / NOT COMPLETE.** The exact-head pass validates only DML-local host orchestration, concurrency serialization, and session-reference behavior. It does not demonstrate a bootable or production desktop session.
