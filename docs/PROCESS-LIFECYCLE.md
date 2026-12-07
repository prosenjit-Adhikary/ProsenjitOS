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

Process destruction has an intended two-stage lifecycle, but the current `main` implementation must not be described as a fully preflighted transaction:

1. `process_exit()` terminates eligible threads and changes the process to ZOMBIE only after thread termination succeeds; the exit code is retained.
2. `process_wait()` currently performs the read-only `thread_process_reapable()` check, calls `process_release_resources()` (handle-table closure and address-space destruction), marks the process DEAD, and then calls `process_unregister()`.
3. `process_unregister()` reaches `thread_reap_process()`, which performs additional owned-kernel-stack, TSS RSP0 and current-RSP checks. Those checks therefore occur after `process_release_resources()` has already begun.

**Known safety gap on inspected main:** a late thread-reap/unregister failure can happen after handles or address-space resources have already been released. The code may restore the process state to ZOMBIE, but that does not restore released resources or prove retry-safe teardown. The earlier statement that wait first frees thread stacks and only then releases handles/address space was incorrect and has been removed.

The required invariant is stronger: complete a non-mutating preflight for thread stacks/TSS/current RSP, active CR3/address-space destruction, and every handle/object reference before the first irreversible release; alternatively use explicit, testable teardown progress that is safely retryable. Keep this as an unmet gate until the source change and failure-injection tests prove it. See [NATIVE-SPAWN-CONTRACT.md](NATIVE-SPAWN-CONTRACT.md) and [FOUNDATION-AUDIT.md](FOUNDATION-AUDIT.md).

## Current-main status checkpoint — 2026-12-03

The ordering above was rechecked against `main` commit `7bb921612a22a831d659875987a459d54be884aa`. PR #727 (CPL3 execute/exit/wait/reap) and its prerequisite PRs #715, #717, #718 and #726 were open and unmerged at the time of audit. Do not apply candidate-branch behavior to main. Re-fetch those PRs and exact-head tests before changing this status.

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

