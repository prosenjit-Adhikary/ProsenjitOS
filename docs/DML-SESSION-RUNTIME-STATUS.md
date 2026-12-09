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
