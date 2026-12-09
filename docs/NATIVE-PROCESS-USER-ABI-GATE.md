# Native Process User ABI Gate

Status: design gate only. No public spawn, wait, or terminate syscall is implemented by this document.

## Source audit (2026-12-09)

The current native launch chain is deliberately kernel-internal:

- `process_spawn_path_owned()` resolves a path from the active caller's retained root mount, checks execute access, stages a bounded stable snapshot, performs exact-byte admission, and delegates to the owned spawn transaction.
- `process_spawn_owned()` publishes the child only after its kernel-side construction and scheduler admission succeed.
- `process_exit()` commits a process to ZOMBIE only after thread termination succeeds.
- `process_wait()` is a synchronous kernel API. It returns `-2` while the child is not yet ZOMBIE; it does not block or register a waiter. On a ZOMBIE child it performs preflight and destructive reap under the current UP IRQ-exclusion transaction.
- The public ABI currently exposes only `PROSENJIT_SYS_PROCESS_EXIT` (ID 8) for process lifecycle. The syscall dispatcher has no public spawn or wait case.
- `copy_from_user()` and `copy_to_user()` validate ranges and recover from faults, but they do not pin user pages across a later asynchronous operation.
- `thread_terminate_process()` is a kernel lifecycle operation, not a parent-authorized userspace terminate contract.

These boundaries were checked in PR #758's current source: `kernel/process.c`, `kernel/syscall.c`, `include/abi/syscall.h`, `kernel/usercopy.c`, and `kernel/include/thread.h`.

## Non-negotiable ABI requirements

1. **Versioning and number allocation:** reserve new syscall IDs only after checking the complete shared ABI and policy-bit layout. Never reuse IDs 1–8 or add a number without updating the per-process syscall policy mask and ABI tests.
2. **Path and vector usercopy:** copy the path and every argv/envp string into bounded kernel-owned storage before VFS lookup or process creation. Bound path length, vector count, each string, aggregate bytes, arithmetic, canonical user range, and NUL termination. Never pass user pointers or user-owned vector arrays into the kernel spawn implementation.
3. **Caller authority:** derive the parent from `process_current()`; do not accept a parent pointer or PID supplied by the caller. The path launcher must continue to use the caller's retained root mount and execute authorization.
4. **Executable trust:** preserve exact-byte digest admission. A path, filename, caller-provided digest, mutable metadata flag, or UNKNOWN filesystem provider must never grant trust. No production DML adapter may use this ABI until an authenticated trust source admits the executable.
5. **PID publication:** define whether successful spawn returns a PID directly or through a user buffer. If a user output buffer is used, its fault/unmap race must not leave a published child whose PID was never delivered. Prefer a return convention that avoids fallible post-publication copy-out, subject to the syscall register ABI audit.
6. **Blocking wait:** do not implement userspace wait by spinning on the current `process_wait() == -2` result. Add a parent-child wait registration and scheduler block/wake protocol. Child exit must publish ZOMBIE and wake the correct parent waiter exactly once. Registration must close the check-then-sleep lost-wakeup window.
7. **Wait/reap transaction:** validate parent-child ownership before sleeping and again before reap. Define how exit status reaches userspace without losing it on a copy-out fault. A failed copy-out must not reap the child or discard its status. Do not hold IRQ exclusion or owner locks while copying arbitrary user memory or sleeping.
8. **Authorized termination:** define a separate parent-authorized graceful-stop/termination policy, including self-termination restrictions, child ownership, capability checks, and race behavior with exit/wait. Do not expose `thread_terminate_process()` directly as a syscall.
9. **Failure and concurrency:** specify duplicate wait, duplicate exit, PID exhaustion/reuse, child already exited, parent exit with live children, cancellation, timeout, and cleanup retry. Current process/scheduler lifecycle is UP-oriented; no SMP or concurrent lifecycle guarantee may be claimed.
10. **CPL3 verification:** add end-to-end tests for invalid/unmapped pointers, unterminated/oversized path and vectors, denied execute permission, UNKNOWN trust, successful spawn/argv/envp, child exit, blocking wait, exactly-once reap, unauthorized termination, and resource baselines.

## Required implementation sequence

1. Finish and validate the current internal VFS path-spawn transaction (PR #758).
2. Design and implement the parent-child wait queue plus lost-wakeup-safe scheduler integration; test wake-before-block, wake-after-block, duplicate waiter, parent teardown, and exactly-once reap.
3. Specify the stable syscall register convention and error namespace; update the ABI header and policy mask.
4. Implement bounded usercopy staging and a transactional public spawn entry point.
5. Implement blocking wait and safe status delivery/reap semantics.
6. Implement authorized termination only after its process/object ownership and race contract is reviewed.
7. Add CPL3 regressions and run exact-head warnings-as-errors, Security Architecture, ISO QEMU, and native BIOS QEMU.

## DML integration gate

PR #772 may continue developing its backend-neutral orchestration and tests. A production native adapter remains blocked until the public spawn, blocking wait/reap, and authorized termination contracts above exist and pass CPL3 tests. Do not wire a mock backend into boot and do not claim Xfce/KDE launch support before real adapter and display/input integration are validated.
