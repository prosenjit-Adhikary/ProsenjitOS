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

Each process owns an independent native handle table, capability policy, and syscall policy. Handle operations require an active process. A limited-security process starts without administrative capability, while a super-security process receives the full capability policy. Native handle encoding, generation/stale-token behavior, rights attenuation, transfer, current UP-only limitations and remaining object-storage lifetime work are specified in [OBJECT-MODEL.md](OBJECT-MODEL.md). The current native spawn path starts children with an empty handle table; it does not implement general handle inheritance.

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



## IPC receive copy-out transaction — Phase 2 follow-up (2026-12-11)

The IPC syscall receive path previously removed the queue head before copying both the message bytes and the returned length to CPL3 memory. A late usercopy fault could therefore lose a message even though the syscall returned EFAULT. The two output ranges were also independently validated without rejecting overlap, allowing the length write to overwrite payload bytes after dequeue.

The follow-up API adds a kernel-private, monotonically generated single-message reservation. `ipc_channel_receive_reserve()` snapshots the current head without dequeuing and returns an opaque token; `ipc_channel_receive_commit()` removes that exact reserved head only after both user outputs have copied successfully; `ipc_channel_receive_cancel()` releases the reservation while preserving the queued message. Competing receivers fail with EBUSY while a reservation is outstanding. Channel revoke/destroy refuse to invalidate an in-flight reservation. The existing kernel-buffer `ipc_channel_receive()` is implemented as reserve+commit.

Both blocking and nonblocking CPL3 receive syscalls now reject overlapping or overflowed output ranges before acquiring/dequeuing, perform both copy-outs while the message remains reserved, cancel on any copy fault, and commit only after both writes succeed. Tests cover reservation persistence, cancellation, stale/mismatched tokens, second receiver rejection, revoke/destroy rejection while reserved, and half-open output-range alias/overlap/adjacency/overflow cases. Exact-head kernel/QEMU CI is required before this implementation is considered verified.


### Exact-head verification — transactional IPC receive

- Tested source head `0cb337f3a7930b387a14b5e00707a9bd973c4d41` in Build/Boot workflow `48696970384` and Security Architecture workflow `48696970344`; both completed successfully.
- Build job compiled the kernel and ISO QEMU boot test passed. Native BIOS QEMU was skipped by the dependency-aware workflow for this PR's selected path.
- QEMU serial output contained the IPC channel owner-lifecycle, revoked-channel teardown, IPC wait-queue, cancellation/recovery, and CPL3 IPC/EVENT syscall PASS markers. The new receive reservation self-test is executed as part of `ipc_channel_selftest()` during kernel startup.
- This does not yet constitute a CPL3 injected usercopy-fault test of the new transactional syscall path; that remains an explicit follow-up verification gate.
