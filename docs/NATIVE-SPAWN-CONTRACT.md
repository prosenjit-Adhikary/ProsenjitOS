# Native Spawn Contract

## Status and scope

This document defines the native ELF process-launch contract and records the implementation boundary. The current Phase 1 branch now contains an internal kernel `process_spawn()` prepare/publish/rollback path, a hash-bound executable-admission check, a scheduler-created CPL3 first-entry frame, and a finite child exit/wait/reap QEMU regression. This is **not** a public spawn/exec syscall or a complete userspace launch service.

Architecture boundary: native ELF applications use the Native Subsystem; Windows executables use the separate Windows Subsystem. Both may later integrate with the Shared Desktop Integration Layer. Desktop/session logic does not belong in kernel-core.

## Current source facts (Phase 1 branch)

- `process_spawn()` is an internal kernel API. It accepts a bounded image buffer, a kernel-produced `pros_file_admission_record`, and bounded argv/envp vectors. It recomputes SHA-256 and rejects a record that does not match the exact image bytes.
- After parent/capability checks and process initialization, `process_spawn()` calls `pros_security_exec_admit()` before ELF mapping. Only `ALLOW` proceeds. `BLOCK` and `QUARANTINE` do not publish or enqueue a child; rollback releases the unpublished process resources. Production callers must obtain the admission record from the VFS/security provider path (for example, `vfs_file_admit()`) or another explicit kernel trust authority. The kernel-embedded regression fixture uses a clearly named local-trust helper only for its built-in test image.
- The spawn transaction constructs the address space, loads ELF and argv/envp, allocates an owned kernel stack, builds the stable per-thread CPL3 IRET frame, enqueues the thread, and registers the process as the final publication step under the current UP IRQ-exclusion model. Failures before publication use `process_spawn_abort()`.
- The first user frame is stored in `thread->user_interrupt_frame_storage`. The long-mode interrupt-frame ABI is 20 qwords (160 bytes): 15 GPRs followed by RIP, CS, RFLAGS, saved RSP and saved SS. A scheduler-created native child has now entered CPL3 under QEMU, validated argc/argv, exited through `PROSENJIT_SYS_PROCESS_EXIT`, and been waited/reaped by a kernel worker.
- `process_wait()` now performs read-only preflight of process/object state, child ownership, thread/stack ownership (including checked stack range, stack slot/mappings/pages, active TSS RSP0 and current RSP), inactive CR3, and the complete handle table before destructive teardown. Thread stacks are reaped before handles/address-space resources; a later process-resource teardown rejection leaves a registered ZOMBIE that can be retried without those thread records.
- The public syscall ABI includes process exit (ID 8), but does not expose general spawn or wait. `enter_user_mode()` remains a boot-time handoff, not the production spawn interface.
- The ELF loader accepts bounded ELF64 x86-64 `ET_EXEC` images with validated `PT_LOAD` segments and rejects `PT_DYNAMIC`, `PT_INTERP`, and `PT_TLS`. Dynamic linking, interpreters, TLS, relocations and a general dynamic linker are not supported or claimed.
- CPL3 timer preemption remains disabled. The tested child launch is selected by the scheduler while the bootstrap kernel is in CPL0; IRQ0 preemption is not used to preempt a CPL3 user thread. The lifecycle synchronization model is UP-only, not SMP-safe.

These are source-backed implementation facts for the Phase 1 branch, not a claim that every Phase 1 exit gate is complete.

## Remaining gaps before the Phase 1 exit gate

1. **VFS-backed executable resolution and lifetime:** `process_spawn()` receives an image buffer and a hash-bound admission record. The caller-side open/read/admit/close transaction, stable VFS file reference while reading, and path/handle authorization must be completed and tested as one supported production call path. A filesystem read alone must never authorize execution.
2. **Fault injection:** the Phase 1 branch now injects failures after process initialization, executable admission, ELF load, thread initialization, initial-frame construction, before queue admission, and after queue admission/before process publication. It also injects a PT_LOAD failure after the first image page is mapped, user-stack page allocation failure after image mapping, kernel-thread stack allocation failure, actual run-queue admission failure, admission-digest mismatch, explicit execution denial, and malformed ELF. Each spawn failure asserts that no PID-visible child, address-space root, thread registry record, run-queue link, or owned kernel stack remains. Process wait/reap self-tests separately exercise invalid handle-table preflight, active-CR3 rejection, and thread-stack/TSS/RSP ownership failures while preserving a retryable ZOMBIE. Remaining test depth: direct failure inside the PMM/heap allocator implementation and a forced `process_register()` internal failure are not separately injected; the current publication failpoint is immediately before registration and verifies rollback of the already-enqueued thread.
3. **User-facing launch ABI:** no public spawn/wait syscall exists. A future versioned ABI must copy and validate all user pointers, define PID/handle return semantics, bound argv/envp counts and bytes, validate caller policy, and preserve wait status if user copy-out fails. Do not expose kernel pointers.
4. **Process/thread object ownership:** the current API receives caller-owned process/thread storage. A production launcher needs explicit object-storage lifetime and PID/TID allocation/reuse rules, or a documented external owner with equivalent guarantees.
5. **Limits and concurrency:** SMP scheduler/process/handle synchronization, concurrent spawn/exit/wait, and CPL3 timer preemption remain out of scope. Do not claim them until independently implemented and tested.
6. **Exact-head verification:** warnings-as-errors build, focused regressions, ISO and native BIOS QEMU launch/exit/reap evidence, and the security workflow must all pass on the same final PR head. Physical hardware tests must be recorded separately and must not be inferred from QEMU.

## Required launch contract

### Inputs

A future public, versioned spawn interface must accept only bounded, validated user inputs:

- executable path or an already-authorized executable handle;
- bounded argument and environment vectors with explicit total byte/count limits;
- requested working directory only when VFS support and permissions are defined;
- a documented inheritance policy for handles/capabilities;
- explicit launch flags with unknown bits rejected.

Do not accept kernel pointers from userspace. Copy and validate all user memory through the user-copy boundary before using it; reject invalid pointers, unterminated strings, overflow, excessive counts, and aggregate-size overflow.

### Admission and construction order

1. Validate ABI version/flags, caller state, argument bounds, and execute authorization.
2. Resolve the executable through VFS; require a regular file and retain a stable reference while reading.
3. Run the existing executable-admission/security policy before loading. Bind the admission result to the exact bytes by digest. Only `ALLOW` may proceed; block/quarantine decisions must not publish a runnable child.
4. Validate ELF format, machine/class, segment ranges, alignment, permissions, entry point, and unsupported features. Do not claim dynamic linking or relocations unless implemented.
5. Create a child process in a non-runnable construction state. Do not expose it as READY before its image, user stack, and initial thread are fully valid.
6. Build the address space and map only validated loadable segments with appropriate permissions. Reject overflow, overlap/invalid ranges, W+X policy violations where enforced, and user/kernel address-boundary violations.
7. Build a bounded user stack containing argument/environment data and the ABI-defined initial stack layout; record the validated user entry and stack pointer.
8. Allocate and own a distinct kernel stack for the initial thread. Build a stable, validated CPL3 IRET frame; the scheduler publishes the selected owned stack top as TSS RSP0. Never call a user entry point as a kernel C function.
9. Apply the child syscall/capability policy and documented handle-inheritance policy. Default to least privilege; never inherit privileged handles implicitly.
10. Enqueue the initial thread and publish/register the child only after every previous step succeeds. Publication must be the final commit point; no partially initialized process may become runnable.

### Success result

Return a child PID/handle only after successful publication. The ABI must define whether the parent receives a PID, a process handle, or both; raw kernel pointers are never returned. The initial thread must begin at the validated ELF entry in user mode.

### Failure and rollback invariants

Any failure before publication must leave no externally visible child and no runnable thread. Rollback must be idempotent or guarded by explicit ownership flags and must release, in reverse dependency order:

- queued/runnable state (if publication was attempted);
- registered thread records and their owned kernel stacks;
- mapped ELF pages and page-table/address-space resources;
- inherited/created handles and references;
- executable file/VFS references and temporary image/argument buffers;
- process registry membership, parent-child linkage, and process object ownership.

Do not call final process unregister while the address-space root exists, a thread is live/current, or object references remain. Do not publish a PID/exit result before the corresponding lifecycle transition succeeds. A rollback error must be surfaced and diagnosed; it must not be hidden by returning generic success.

## Required lifecycle semantics

- Parent exit policy must be explicit: reject exit while live children exist, or implement reparenting before permitting exit. Do not leave dangling parent pointers.
- Wait/reap must validate parent-child ownership and output-buffer validity before mutating state. A failed user copy-out must not silently reap a child or lose its exit status.
- Exit, wait, and spawn must define behavior for duplicate requests, PID exhaustion/reuse, quarantined callers, and concurrent lifecycle operations.
- Scheduler/run-queue and process registry operations need synchronization before SMP or concurrent spawn/exit is supported. Existing single-path tests do not prove race freedom.
- The public syscall number, register convention, errors, and ABI version change must be added deliberately with compatibility tests; do not reuse existing syscall numbers.

## Focused verification gates

Before marking the native launch path complete:

1. Source-level tests for each failure point and rollback ownership.
2. Tests proving failed spawn leaves no PID-visible child, runnable thread, leaked address space, kernel stack, handle, or VFS reference.
3. Tests for malformed ELF, invalid user buffers, oversized arguments, permission/admission denial, allocation failure, and PID collision/exhaustion.
4. A real user-mode launch test proving CPL3 entry and correct initial stack/argument ABI.
5. Exit/wait/reap tests including live-thread refusal, child ownership, failed user copy-out, and repeated cleanup.
6. Warnings-as-errors build and focused kernel regressions.
7. ISO and native BIOS QEMU evidence plus security checks on the exact tested commit. Do not count queued or still-running jobs as passes.
8. Separate physical-hardware evidence for any hardware-specific claims.

Do not run broad smoke-test matrices for every documentation change. Run focused checks for changed source; run full build/QEMU and security gates when executable kernel code or ABI behavior changes.

## Explicit non-goals

This contract does not implement a Windows PE/.exe runtime, MSI installation, dynamic linker, display server, input service, compositor, XFCE session, or general package manager. Those depend on the native launch contract and separate subsystem interfaces.
