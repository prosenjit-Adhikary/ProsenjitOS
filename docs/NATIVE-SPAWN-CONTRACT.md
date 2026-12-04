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

## Phase 1 software exit-gate evidence

The Phase 1 implementation requirements in `docs/COMPATIBILITY-FIRST-IMPLEMENTATION-MODEL.md` are covered by the current source and exact-head hosted CI:

- native spawn construction, hash-bound executable admission, ELF mapping, argv/envp stack, owned kernel stack, initial CPL3 frame, initial thread registration, policy/capability setup, and final publication;
- stable interrupt-frame ABI and per-thread TSS RSP0 contract, with CPL3 timer preemption still disabled;
- exit/wait/reap preflight for handles, address space/CR3, thread stack ownership, TSS RSP0 and current RSP;
- deterministic PMM and heap allocation failures, admission digest/deny, partial PT_LOAD mapping, user/kernel stack allocation, thread/frame, actual run-queue admission, actual process-register publication failure, and teardown preflight rejection tests;
- documented ELF64 ET_EXEC limits, including rejected PT_DYNAMIC, PT_INTERP and PT_TLS.

Exact tested head: `547a6f465da7b91c44e0d950d35584f50e523335`. Build/Boot run `47301457336` and Security Architecture run `47301457297` both passed. The build included warnings-as-errors, focused regressions, ISO QEMU and native BIOS QEMU. Both QEMU paths emitted the native CPL3 child exit/wait/reap success marker and all required new admission/rollback markers.

This establishes the **hosted software/QEMU Phase 1 exit gate** on that exact head. It does not establish physical-hardware behavior. Any hardware-specific claim still requires a real-device test and recorded results.

The PMM hook permits the child page-table root allocation and then fails the next PT_LOAD physical-page allocation; the heap hook fails the owned-page metadata allocation during the same spawn path. The process-register hook forces the actual registry publication call to return failure after queue admission, proving that the already-enqueued thread is removed and its stack/resources are reclaimed.

## Future production launch-path work (outside this Phase 1 gate)

1. **VFS-backed executable resolution and lifetime:** `process_spawn()` currently accepts an image buffer and a hash-bound admission record. A production caller-side open/read/admit/close transaction should retain a stable VFS file reference while reading and bind the VFS admission result to the exact bytes. A filesystem read alone must never authorize execution.
2. **User-facing launch ABI:** no public spawn/wait syscall exists. A future versioned ABI must copy and validate all user pointers, define PID/handle return semantics, bound argv/envp counts and bytes, validate caller policy, and preserve wait status if user copy-out fails. Do not expose kernel pointers.
3. **Process/thread object ownership:** the current API receives caller-owned process/thread storage. A production launcher needs explicit object-storage lifetime and PID/TID allocation/reuse rules, or a documented external owner with equivalent guarantees.
4. **Limits and concurrency:** SMP scheduler/process/handle synchronization, concurrent spawn/exit/wait, and CPL3 timer preemption remain out of scope. Do not claim them until independently implemented and tested.
5. **ELF expansion:** dynamic linking, interpreters, TLS and relocations remain unsupported; add them only as separately designed loader/runtime work with their own tests.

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

## Current VFS executable-open primitive

The VFS now defines `PROS_VFS_O_EXEC` for ordinary process-context opens. It is valid only with read access and cannot be combined with write, create, or append. The VFS checks both READ and EXECUTE against the same retained vnode at open time, and revalidates both permissions before every non-empty read. Path traversal already requires EXECUTE/search permission on each directory. This closes the gap where a file could be read as an executable without checking its execute bit.

This primitive is not yet a complete path-based process launcher. The production launcher must call it using the requesting process identity, derive admission evidence only from trusted kernel/filesystem sources, retain the open file until bounded reading and admission finish, and pass the exact bytes plus digest-bound admission record into the existing transactional `process_spawn()`. The boot-only `vfs_kernel_file_open()` remains privileged and must not be used as a substitute for user/process executable permission checks.

## Stable VFS executable-read snapshots

The VFS now exposes provider-backed `vfs_file_snapshot_lock()`, `vfs_file_get_size()`, and `vfs_file_get_security_metadata()`. A snapshot is valid only for an open read-only handle whose provider implements the complete guarantee. Unsupported providers fail closed. The VFS records the snapshot only after provider acquisition succeeds, requires the same open actor to release it, and allows successful provider close to release it if the caller skips explicit unlock. A failed close preserves the handle and snapshot state for retry.

- **FatFs FAT32/exFAT:** a volume-wide snapshot-reader count is serialized with writable opens. Snapshot acquisition fails if any writer handle already exists; new writable opens fail while a snapshot is active. Writer/snapshot counters are decremented only after a successful FatFs close, and counter/list invariants are checked before invalidating the FIL.
- **ProsenjitFS:** snapshot readers and writable handles are counted under the filesystem I/O gate. All mutation entry points (file write/truncate, inode/allocator updates, metadata changes, namespace mutations, preallocation and unmount) use a mutation gate that rejects while snapshots exist. Reads and metadata queries remain serialized by the ordinary I/O gate.
- **Trust boundary:** both providers currently return UNKNOWN/unavailable local security metadata. The VFS forcibly clears provider-supplied ELF-format and signature-validity fields. The kernel ELF validator and separate signature authority own those claims. Snapshot consistency does not grant executable trust; FatFs and ProsenjitFS remain quarantined unless the digest-bound kernel trust authority independently allows the exact image.
- **Process ownership:** persistent mount lifetime references are separate from short-lived VFS operation pins. Process descriptors retain their root mount, children inherit it, and transactional abort/reap releases it before final process unregister.

This is a stable-read primitive, not a completed launcher. The next integration step must stage a bounded image from the snapshot, validate ELF, retrieve provider metadata while the snapshot is held, call digest-bound admission on those exact bytes, close/release the snapshot with retry-safe cleanup, and only then invoke transactional process spawn. It does not add a public spawn/exec syscall or trust root.


## Digest-bound local executable trust authority

The kernel admission broker now ignores caller-supplied `metadata.local_trusted`. Local trust is granted only when the SHA-256 digest of the exact bytes being admitted matches an entry in the kernel-owned executable-trust table. The table supports idempotent grant, exact-digest lookup, and revocation; admission hashes the bytes on every call, so replacing or modifying the file produces a different identity and does not inherit the old grant. Generic metadata callers also cannot manufacture signature-valid evidence; the signed-admission path carries verifier output directly into policy evaluation.

The current table is a bounded, volatile in-memory policy registry (64 digest entries), not a persistent trust database. Its grant/revoke functions are kernel-internal interfaces and are not exposed as user syscalls. No boot/install trust source is wired to populate it yet; until an authenticated manifest, package-verification flow, or explicit trusted administrative policy is implemented, an otherwise unsigned local executable remains quarantined. A future VFS launcher must derive the grant from that trusted source, retain the opened file, hash the exact bounded read, and use the resulting digest-bound admission record. Never grant trust based on a path string, filename, mutable metadata flag, or caller-provided digest without independently hashing the content.


## VFS provider executable-trust capability

A VFS provider's local executable-trust metadata is accepted only when its registered kernel provider carries `PROS_VFS_PROVIDER_EXEC_TRUST_AUTHORITY`; the capability is rejected when combined with `PROS_VFS_PROVIDER_USERSPACE`. The VFS admission bridge hashes the exact image bytes, acquires a refcounted temporary digest-trust hold, evaluates admission, and releases the hold. Overlapping admissions of identical content cannot revoke one another's temporary authority, and a temporary hold cannot revoke a separate permanent grant. The provider capability is only an authorization gate: it does not itself provision a trust database or make FatFs/ProsenjitFS trusted. Production providers remain fail-closed until they obtain local policy evidence from an authenticated kernel trust source.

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
