# Native Spawn Contract

## Status and scope

This document defines the native ELF process-launch contract and records the implementation boundary. The current Phase 1 branch contains an internal kernel `process_spawn()` prepare/publish/rollback path and `process_spawn_path_owned()` VFS-backed launcher. The latter performs process-context executable authorization, stable snapshot staging, exact-byte admission, retry-safe close/release handling, and then invokes the owned spawn transaction. A scheduler-created CPL3 child has been launched through this VFS path and completed the exit/wait/reap lifecycle under ISO and native BIOS QEMU. This is **not** a public spawn/exec/wait syscall or a complete userspace launch service.

Architecture boundary: native ELF applications use the Native Subsystem; Windows executables use the separate Windows Subsystem. Both may later integrate with the Shared Desktop Integration Layer. Desktop/session logic does not belong in kernel-core.

## Current source facts (Phase 1 branch)

- `process_spawn()` is an internal kernel API. It accepts a bounded image buffer, a kernel-produced `pros_file_admission_record`, and bounded argv/envp vectors. It recomputes SHA-256 and rejects a record that does not match the exact image bytes. Production kernel launch now enters through `process_spawn_path_owned()`, not by trusting a caller-supplied path string or metadata flag.
- After parent/capability checks and process initialization, `process_spawn()` calls `pros_security_exec_admit()` before ELF mapping. Only `ALLOW` proceeds. `BLOCK` and `QUARANTINE` do not publish or enqueue a child; rollback releases the unpublished process resources. Production callers must obtain the admission record from the VFS/security provider path (for example, `vfs_file_admit()`) or another explicit kernel trust authority. The kernel-embedded regression fixture uses a clearly named local-trust helper only for its built-in test image.
- The spawn transaction constructs the address space, loads ELF and argv/envp, allocates an owned kernel stack, builds the stable per-thread CPL3 IRET frame, enqueues the thread, and registers the process as the final publication step under the current UP IRQ-exclusion model. Failures before publication use `process_spawn_abort()`.
- The first user frame is stored in `thread->user_interrupt_frame_storage`. The long-mode interrupt-frame ABI is 20 qwords (160 bytes): 15 GPRs followed by RIP, CS, RFLAGS, saved RSP and saved SS. A scheduler-created native child has now entered CPL3 under QEMU, validated argc/argv, exited through `PROSENJIT_SYS_PROCESS_EXIT`, and been waited/reaped by a kernel worker.
- `process_wait()` now performs read-only preflight of process/object state, child ownership, thread/stack ownership (including checked stack range, stack slot/mappings/pages, active TSS RSP0 and current RSP), inactive CR3, and the complete handle table before destructive teardown. Thread stacks are reaped before handles/address-space resources; a later process-resource teardown rejection leaves a registered ZOMBIE that can be retried without those thread records.
- The public syscall ABI includes process exit (ID 8) and a **nonblocking direct-child wait/reap** (ID 16). Wait takes the child PID in RDI and a writable `int32_t` exit-code pointer in RSI; it returns `EAGAIN` while the child is not yet a ZOMBIE. The kernel validates and copies the exit status before destructive reap, so an invalid output pointer leaves the zombie registered and retryable. This is polling wait, not a blocking wait queue. No public spawn syscall exists. `enter_user_mode()` remains a boot-time handoff, not the production spawn interface.
- The ELF loader accepts bounded ELF64 x86-64 `ET_EXEC` images with validated `PT_LOAD` segments and rejects `PT_DYNAMIC`, `PT_INTERP`, and `PT_TLS`. Dynamic linking, interpreters, TLS, relocations and a general dynamic linker are not supported or claimed.
- CPL3 timer preemption remains disabled. The tested child launch is selected by the scheduler while the bootstrap kernel is in CPL0; IRQ0 preemption is not used to preempt a CPL3 user thread. The lifecycle synchronization model is UP-only, not SMP-safe.

These are source-backed implementation facts for the Phase 1 branch. The hosted software/QEMU exit gate is demonstrated on the exact commit recorded below; physical-hardware validation and later public user-facing launch services remain separate.

## Phase 1 software exit-gate evidence

The Phase 1 native process-execution requirements and the additional VFS path-launch integration are covered by the current source and exact-head hosted CI:

- native spawn construction, hash-bound executable admission, ELF mapping, argv/envp stack, owned kernel stack, initial CPL3 frame, initial thread registration, policy/capability setup, and final publication;
- stable interrupt-frame ABI and per-thread TSS RSP0 contract, with CPL3 timer preemption still disabled;
- exit/wait/reap preflight for handles, address space/CR3, thread stack ownership, TSS RSP0 and current RSP;
- deterministic PMM and heap allocation failures, admission digest/deny, partial PT_LOAD mapping, user/kernel stack allocation, thread/frame, actual run-queue admission, actual process-register publication failure, and teardown preflight rejection tests;
- documented ELF64 ET_EXEC limits, including rejected PT_DYNAMIC, PT_INTERP and PT_TLS;
- VFS path launch using `O_READ | O_EXEC`, stable provider snapshot, bounded image staging, kernel ELF validation, metadata retrieval while the snapshot is held, exact-byte digest admission, and successful provider close before child publication;
- negative VFS launch cases for missing files, directory paths, execute/read permission denial, overlong paths, empty/oversized images, missing snapshot/size support, short reads, provider read errors, malformed ELF, and retry after provider-close failure;
- real scheduler handoff of the VFS-spawned child to CPL3, `argv` validation, process-exit status 37, parent wait/reap, and test-provider/mount teardown.

Earlier Phase 1 transaction/rollback baseline: `547a6f465da7b91c44e0d950d35584f50e523335` (Build/Boot run `47301457336`; Security Architecture run `47301457297`, both passed).

Current VFS path-launch integration exact tested head: `ec00d9342f3a2285725bb2f2c2f83f8ab19f05d4`. Build and boot-test run `47345918137` (#13151) and Security Architecture run `47345918084` (#12639) both completed successfully on that exact head. The build passed warnings-as-errors, focused regressions, ISO QEMU and native BIOS QEMU. Both QEMU serial logs contain the VFS rejection-matrix milestone, VFS-backed CPL3/`argv` milestone, and exit-status-37 milestone. Security architecture checks also passed.

This establishes the **hosted software/QEMU Phase 1 native process-execution and VFS path-launch gate** on that exact head. It does not establish physical-hardware behavior. Any hardware-specific claim still requires a real-device test and recorded results.

The PMM hook permits the child page-table root allocation and then fails the next PT_LOAD physical-page allocation; the heap hook fails the owned-page metadata allocation during the same spawn path. The process-register hook forces the actual registry publication call to return failure after queue admission, proving that the already-enqueued thread is removed and its stack/resources are reclaimed.

## Remaining work after the Phase 1 hosted software gate

1. **Authenticated production trust provisioning:** `process_spawn_path_owned()` now performs exact-byte VFS admission, but the kernel trust table is volatile and no authenticated boot/install/package trust source provisions it. FatFs and ProsenjitFS still report UNKNOWN local trust and remain fail-closed. Do not add a blanket provider trust flag or path-based trust shortcut.
2. **User-facing launch ABI:** public nonblocking direct-child wait/reap is now syscall ID 16; no public spawn syscall or blocking process-wait queue exists. A future versioned spawn ABI must copy and validate all user pointers, define PID/handle return semantics, bound argv/envp counts and bytes, and validate caller policy. Do not expose kernel pointers.
3. **Process/thread identity and capacity policy:** the kernel-owned slot wrappers remove caller-owned storage from the current launch path, but fixed slot capacity, PID/TID exhaustion/reuse, and long-running resource-pressure policy need explicit documented behavior and tests before a general launch service.
4. **Limits and concurrency:** SMP scheduler/process/handle synchronization, concurrent spawn/exit/wait, and CPL3 timer preemption remain out of scope. Do not claim them until independently implemented and tested.
5. **ELF expansion:** dynamic linking, interpreters, TLS and relocations remain unsupported; add them only as separately designed loader/runtime work with their own tests.
6. **Physical hardware:** hosted ISO and native BIOS QEMU tests do not prove real storage, firmware, interrupt-controller, or device behavior. Record real-hardware results separately.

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

`process_spawn_path_owned()` now consumes this primitive for the kernel-internal native launch path. It uses the active requesting process identity and retained root mount, opens with `PROS_VFS_O_READ | PROS_VFS_O_EXEC`, keeps a provider snapshot while staging a bounded image, validates ELF in the kernel, obtains security metadata under the same snapshot, calls `vfs_file_admit()` on those exact bytes, and requires `ALLOW`. The file must close successfully before `process_spawn_owned()` may publish a child. If close fails, a kernel-owned cleanup token preserves retryable state and no child is published. The boot-only `vfs_kernel_file_open()` remains privileged and is not a substitute for process-context permission checks.

## Stable VFS executable-read snapshots

The VFS now exposes provider-backed `vfs_file_snapshot_lock()`, `vfs_file_get_size()`, and `vfs_file_get_security_metadata()`. A snapshot is valid only for an open read-only handle whose provider implements the complete guarantee. Unsupported providers fail closed. The VFS records the snapshot only after provider acquisition succeeds, requires the same open actor to release it, and allows successful provider close to release it if the caller skips explicit unlock. A failed close preserves the handle and snapshot state for retry.

- **FatFs FAT32/exFAT:** a volume-wide snapshot-reader count is serialized with writable opens. Snapshot acquisition fails if any writer handle already exists; new writable opens fail while a snapshot is active. Writer/snapshot counters are decremented only after a successful FatFs close, and counter/list invariants are checked before invalidating the FIL.
- **ProsenjitFS:** snapshot readers and writable handles are counted under the filesystem I/O gate. All mutation entry points (file write/truncate, inode/allocator updates, metadata changes, namespace mutations, preallocation and unmount) use a mutation gate that rejects while snapshots exist. Reads and metadata queries remain serialized by the ordinary I/O gate.
- **Trust boundary:** both providers currently return UNKNOWN/unavailable local security metadata. The VFS forcibly clears provider-supplied ELF-format and signature-validity fields. The kernel ELF validator and separate signature authority own those claims. Snapshot consistency does not grant executable trust; FatFs and ProsenjitFS remain quarantined unless the digest-bound kernel trust authority independently allows the exact image.
- **Process ownership:** persistent mount lifetime references are separate from short-lived VFS operation pins. Process descriptors retain their root mount, children inherit it, and transactional abort/reap releases it before final process unregister.

This stable-read primitive is now integrated into the kernel-internal VFS path launcher. The integration regression covers provider capability absence, short/error reads, malformed ELF, size/path bounds, permission denial, and a provider-close failure followed by cleanup retry. The fixture's trusted provider is kernel-only and test-only; it does not grant trust to FatFs or ProsenjitFS. The integration does not add a public spawn/exec syscall or provision a production trust root.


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


## Public nonblocking process-wait ABI — 2026-12-09

Syscall ID 16 is now integrated on this VFS-backed launch branch. Its stable register
contract is RDI=direct-child PID and RSI=writable `int32_t` exit-status pointer. It is
CPL3-only and included in the per-process syscall policy mask. A live child returns
`EAGAIN`; a zombie's status is copied before destructive teardown; a failed/invalid
copy-out returns `EFAULT` and leaves the child registered as a retryable ZOMBIE.

This is deliberately a **nonblocking polling wait**. It does not register a waiter,
sleep the caller, or introduce a generic scheduler wait object. The current teardown
transaction uses UP local-IRQ exclusion and is not SMP-safe. The usercopy is kept inside
that UP transaction to prevent a child from being consumed between status delivery and
reap; it must not be treated as an SMP/page-pinning pattern. Before blocking wait or SMP,
the design must add a two-phase wait claim and a stable/pinned output-memory lifetime
strategy, plus typed generic wait-object registration, early-wake handling and
cancellation. See `docs/PROCESS-BLOCKING-WAIT-DESIGN.md`.

Focused self-tests cover the live-child EAGAIN path, invalid status destination preserving
the zombie, and CPL0 rejection of the public syscall. Exact-head CI is required before
this integration can be considered verified.


## Native application launch through the public ABI — 2026-12-31

The #777 descendant now exercises the full positive CPL3 launch lifecycle through syscall ID 17, not merely request rejection or child publication. The test launches the exact VFS-backed ELF through the public ABI, returns to the kernel, lets the scheduler execute that syscall-created child at CPL3, validates argc/argv/envp byte-for-byte, requires child exit status 37, and reaps it through the direct-child wait path. ISO QEMU and Native BIOS QEMU now require a dedicated marker for this end-to-end case.

This remains a synthetic trusted-provider fixture. Production publisher-key provisioning, a verified app package trust source, ProsenjitFS/FatFs executable trust, SMP-safe process publication/reap, and a complete userspace application manager remain separate gates. The init-purpose Ed25519 trust key is not reused for application publishers.


## CPL3 spawn cleanup retry acceptance — 2026-12-31

The public PROCESS_SPAWN ID 17 path now has a CPL3 close-failure recovery test: a one-shot provider-close failure must return EIO with a nonzero owner-bound cleanup token and no child PID; the caller must first prove an unknown/stale token is rejected with EINVAL without consuming the real token, then release the retained VFS snapshot/mount state through PROCESS_SPAWN_CLEANUP_RETRY ID 18; owner-mismatch EPERM remains covered by the kernel lifecycle self-test. only then may the same request be retried and publish a runnable child. The final child still executes its ELF entry at CPL3, verifies argv/envp, exits with status 37, and is reaped. Both ISO QEMU and Native BIOS QEMU require the cleanup-retry marker.

This remains a synthetic trusted-provider regression, not production application trust provisioning.


ELF validation regression coverage explicitly rejects PT_DYNAMIC, PT_INTERP, and PT_TLS as unsupported. The supported executable profile remains static ELF64 ET_EXEC; PIE, dynamic relocations, interpreter loading, TLS, and shared libraries are not supported.


The CPL3 boot-test parent is granted only the two syscall capabilities required by the recovery scenario: PROCESS_SPAWN (17) and PROCESS_SPAWN_CLEANUP_RETRY (18). The fixture asserts both bits; production process policy remains separately controlled.


Cleanup-token replay is rejected: after a successful ID 18 cleanup, a second use of the same token must return EINVAL (ESTALE mapping). The CPL3 regression verifies this before reissuing the same spawn request. Owner-mismatch EPERM remains covered separately.
