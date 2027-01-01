# Native Spawn Contract

## Status and scope

Draft PR #1039 implements the kernel-side native application launch path, process lifecycle syscalls, staged publication, and a kernel reaper worker. This is not yet merge- or release-ready: exact-head build/boot CI is still running, no hardware/QEMU multi-CPU application launch has been demonstrated, and the separate application-publisher keyring is intentionally empty. Consequently, production application launch currently fails closed for every publisher until an application-specific public key is provisioned. This keyring is separate from the signed /init trust domain.

This document records the implemented contract and the remaining release gates. It does not claim a userspace runtime, dynamic linker, package manager, or application signing/release pipeline.

Architecture boundary: native ELF applications use the Native Subsystem and may later integrate with the Shared Desktop Integration Layer. This contract does not put desktop/session logic in kernel-core.

## Current source facts

- `struct pros_process` owns an address space, process state, user entry/stack fields, handle table, parent relationship, and security policies (`kernel/include/process.h`).
- `process_create()` initializes an address space, sets parent and security defaults, publishes the process as READY, and registers it. It does not itself load an ELF image or create a runnable thread.
- `pros_init_load()` reads and admits `/init`, checks execution security, validates ELF, and calls `pros_elf_load()`. This is an init-image loading path, not a general public spawn/exec ABI.
- `thread_init()` allocates a supervisor kernel stack from the kernel heap, records ownership on the thread, and builds a kernel bootstrap context. The cooperative and interrupt-frame schedulers validate the selected thread's owned stack and publish its top as TSS `RSP0`; failed address-space switches restore the previous `RSP0`, and reaping refuses to free a stack still published there. The `INT 0x80` gate uses IST=0, so CPL3 syscall entry lands on the selected thread's TSS `RSP0` stack. The interrupt-frame ABI includes the CPL3-only user RSP/SS tail (20 qwords total). `thread_schedule_interrupt()` copies user-originated frames into per-thread storage and validates selectors, user RSP and restricted RFLAGS before restoring them. CPL3 timer preemption remains disabled. `enter_user_mode()` in `boot/entry.asm` is a one-off boot handoff with interrupts disabled, not a general process launcher. The current branch builds the initial CPL3 frame with thread_init_user() and only consumes a distinct one-shot application authorization while the process is in the hidden NEW/staged state. No end-to-end runtime launch test has passed yet. The cooperative `thread_schedule()` path uses kernel-context switching and must never invoke a user entry as a kernel C function; new user threads must be routed exclusively through a validated CPL3 IRET frame. The thread object itself remains caller-owned and must outlive reaping; kernel bootstrap entry is not a user ELF entry mechanism.
- The shared syscall ABI adds PROCESS_SPAWN=20, PROCESS_WAIT=21, PROCESS_TERMINATE=22, PROCESS_SPAWN_CLEANUP_RETRY=23, and PROCESS_EXIT=24. Spawn accepts a bounded pointer-free request structure in user memory; it does not accept kernel pointers.
- The loader uses the 192-byte execution-manifest v2 layout with `PROSINIT` magic and the `NATIVE_APP` purpose. Its Ed25519 signature domain is `ProsenjitOS:execution-manifest:v2:NATIVE_APP`; the header binds artifact identity, exact image length/SHA-256, ABI, release sequence, and requested capability/syscall masks. The application publisher keyring remains separate from `/init`, empty in production, and fail-closed.
- Executable images are opened root-confined with READ|EXEC, snapshotted through the provider immutable-exec callback, and verified against a separately opened READ-only manifest sidecar. The two opens deliberately use different VFS access modes.
- The process/thread lifecycle has explicit cleanup constraints: a process cannot be finally unregistered while its address-space root remains, its object has extra references, or it owns live/current threads. Process exit publishes its exit code only after thread termination succeeds.

These facts are prerequisites and constraints, not proof of a working native application launcher.

## Required spawn contract

### Inputs

A future versioned spawn interface must accept only bounded, validated user inputs:
- executable path or an already-authorized executable handle;
- bounded argument and environment vectors with explicit total byte/count limits;
- requested working directory only if VFS support and permissions are defined;
- a documented inheritance policy for handles/capabilities;
- explicit launch flags with unknown bits rejected.

Do not accept kernel pointers from userspace. Copy and validate all user memory through the existing user-copy boundary before using it; reject invalid pointers, unterminated strings, overflow, excessive counts, and aggregate-size overflow.

### Admission and construction order

1. Validate syscall version/flags, caller state, argument bounds, and authorization.
2. Resolve the executable through VFS; require a regular file and retain a stable reference while reading.
3. Run the existing executable-admission/security policy before loading. A filesystem read alone must never authorize execution.
4. Validate ELF format, machine/class, segment ranges, alignment, permissions, entry point, and unsupported features using the existing loader's supported contract. Do not claim dynamic linking/relocations unless implemented.
5. Create a child process in a non-runnable construction state. Do not expose it as READY before its image, user stack, and initial thread are fully valid.
6. Build the address space and map only validated loadable segments with appropriate permissions. Reject overflow, overlap/invalid ranges, W+X policy violations where enforced, and user/kernel address-boundary violations.
7. Build a bounded user stack containing argument/environment data and the ABI-defined initial stack layout; record the validated user entry and stack pointer.
8. Allocate and own a distinct kernel stack for the initial thread. The scheduler publishes the selected owned stack top as TSS `RSP0`, and the CPL3 `INT 0x80` gate now uses IST=0 so syscall entry lands on that per-thread stack. The syscall entry regression validates the active stack ownership and the hardware five-word CPL3 IRET tail (`RIP/CS/RFLAGS/RSP/SS`). The branch uses the existing CPL3 interrupt-frame ABI and TSS RSP0 ownership checks for the first user frame. Timer preemption and general runtime scheduling guarantees remain outside this loader implementation. The current boot-time CPL3 test is not a general user-thread launch path.
9. Apply the child syscall/capability policy and a documented handle-inheritance policy. Default to least privilege; never inherit privileged handles implicitly.
10. Register/publish the child and enqueue its initial thread only after every previous step succeeds. Publication must be the final commit point; no partially initialized process may become runnable.

### Success result

Return a child PID/handle only after successful publication. The ABI must define whether the parent receives a PID, a process handle, or both; raw kernel pointers are never returned. The initial thread must begin at the validated ELF entry in user mode, not by calling the entry as a kernel function.

### Failure and rollback invariants

Any failure before publication must leave no externally visible child and no runnable thread. Rollback must be idempotent or guarded by explicit ownership flags and must release, in reverse dependency order:
- queued/runnable state (if publication was attempted);
- registered thread objects and their owned kernel stacks;
- mapped ELF pages and page-table/address-space resources;
- inherited/created handles and references;
- executable file/VFS references and temporary image/argument buffers;
- process registry membership, parent-child linkage, and process object ownership.

Do not call final process unregister while the address-space root exists, a thread is live/current, or object references remain. Do not publish a PID/exit result before the corresponding lifecycle transition succeeds. A rollback error must be surfaced and diagnosed; it must not be hidden by returning a generic success.

## Additional current-main lifecycle hardening gate

The earlier description in this section is stale for main `c8df220a8652356612c3ff6fe4fa100db6c67117`: current `process_wait()` calls `thread_reap_process()` before `process_release_resources()`. The thread reaper performs the per-thread stack/TSS/current-RSP checks before releasing owned stacks. The remaining ordering hazard is narrower: handles and VFS references are released before the address-space destroy gate is acquired. Draft PR #1012 stages that gate before handle/VFS release and records retry progress. This work remains unvalidated until exact-head Build/Boot, host regression, and QEMU checks complete.

### Expanded wait/reap preflight and partial-release hazards

The current ordering has more than one destructive boundary that must be covered by a single read-only preflight or an explicitly retryable staged teardown:

- `thread_process_reapable()` is a read-only first pass: it rejects a current process, live/waiting/queued threads, blocked objects, and stacks active on any CPU.
- `process_wait()` then calls `thread_reap_process()` **before** `process_release_resources()`. The reaper revalidates under the thread registry/run-queue locks and checks stack-range overflow, active TSS `RSP0`, current kernel `RSP`, and `thread_kernel_stack_valid()` before removing thread records and releasing their stacks. The old claim that this stronger validation happens only after handle/address-space teardown was stale.
- `handle_table_close_all()` validates the table before closing entries; the old claim that it blindly continues after an individual close error was not supported by the current implementation.
- `process_release_resources()` closes handles, then releases cwd/root vnode references, then destroys the address space. Vnode pointers are cleared only after each successful put, which gives those two releases retry progress. Address-space destruction, however, previously acquired its `destroying` gate only after these earlier resources had already been released.

Required correction before relying on wait/reap as a transactional primitive:

1. Keep the full thread-stack/TSS/RSP preflight and thread-stack teardown before the address-space destroy gate, because stack release itself must unmap stack pages.
2. Add a read-only address-space reservation preflight that checks root existence, no active CPU, no user-range pins, and no local active CR3 while allowing already-pending TLB unmaps to be drained.
3. Atomically reserve address-space destruction under the address-space lock before the first handle/VFS release. The reservation must block new map/pin/CPU-entry operations and remain held across retryable cleanup failures.
4. Track reservation ownership/progress in the process so a subsequent `wait` can resume after a partial handle or vnode release without attempting a second reservation or rejecting the intentionally partial vnode state.
5. The reserved commit must drain pending TLB work and retain the gate on transient failure; explicit abort is permitted only while the address-space root remains live and the process still owns the reservation.
6. Add fault-injection tests at each preflight and teardown boundary. For every rejected preflight, assert the process remains ZOMBIE and resources remain intact. For staged teardown, assert retry resumes without double-free, lost references, or stale PID visibility.
7. Do not claim SMP safety for process lifecycle until concurrent lifecycle admission and ownership are independently synchronized.

The staged reservation/process-progress implementation is implemented in Draft PR #1012 on `feat/address-space-destroy-reservation-clean-20261231`; exact-head validation is pending and it is not merged. These are source-confirmed requirements, not proof that a normal execution currently fails.

## Required lifecycle semantics

- Implemented: parent exit is rejected while a live/zombie child or owned spawn/cleanup slot remains. Reparenting is not implemented.
- Implemented: wait validates direct parent-child ownership and returns the exit status in RDX, avoiding a user output pointer that could become invalid while the caller sleeps. A single waiter owns a child wait at a time; the parent is resumed by a retry of the wait syscall after child exit.
- Exit, wait, and spawn must define behavior for duplicate requests, PID exhaustion/reuse, quarantined callers, and concurrent lifecycle operations.
- Implemented in the branch: staged process publication, child waiter registration, exit wakeup, registry/thread lock ordering, and cleanup ownership are synchronized with the existing process/thread locks. This is not proof of race freedom; SMP stress/runtime validation remains a merge gate.
- The public syscall number, register convention, errors, and ABI version change must be added deliberately with compatibility tests; do not reuse existing syscall numbers.

## Focused verification gates

Before marking spawn implemented:
1. Source-level tests for each failure point and rollback ownership.
2. Tests proving failed spawn leaves no PID-visible child, runnable thread, leaked address space, kernel stack, handle, or VFS reference.
3. Tests for malformed ELF, invalid user buffers, oversized arguments, permission/admission denial, allocation failure, and PID collision/exhaustion.
4. A real user-mode launch test proving CPL3 entry and correct initial stack/argument ABI.
5. Exit/wait/reap tests including live-thread refusal, child ownership, failed user copy-out, and repeated cleanup.
6. Warnings-as-errors build and focused kernel regressions.
7. QEMU boot/serial evidence for the exact tested commit, plus security checks. Do not count queued or still-running jobs as passes.

Do not run broad smoke-test matrices for every documentation change. Run only the checks justified by changed source; run full build/QEMU and security gates when executable kernel code or ABI behavior changes.

## Explicit non-goals

This contract does not implement a dynamic linker, display server, input service, compositor, XFCE session, or general package manager. Those depend on the native launch contract and separate subsystem interfaces.


## Implemented application spawn ABI in Draft PR #1039

The v1 request is a 48-byte pointer-free header followed by request-owned data. Every offset is relative to the copied request base. The kernel validates the request size (maximum 16 KiB), version, flags/reserved fields, path lengths, argv/envp counts, offset spans, NUL termination, and per-string limits before passing kernel-owned copies to the loader.

The register convention is:
- SPAWN: RDI=request address; RAX=PID on success; R8=cleanup token when EAGAIN means cleanup must be retried.
- WAIT: RDI=direct-child PID; RAX=0 on success and RDX=32-bit child exit status. A pending wait blocks and is retried after wake.
- TERMINATE: RDI=direct-child PID; RSI=exit status.
- SPAWN_CLEANUP_RETRY: RDI=owner-bound cleanup token.
- EXIT: RDI=exit status; successful exit switches away from the current user thread into the kernel reaper.

Native application manifests use the shared 192-byte execution-manifest v2 wire layout (`PROSINIT`, version 2, purpose `NATIVE_APP`), including a 16-byte artifact ID, requested held-capability and syscall masks, and a 64-byte Ed25519 signature at offset 128. The signature domain is `ProsenjitOS:execution-manifest:v2:NATIVE_APP`, cryptographically distinct from `INIT_IMAGE`. The legacy 160-byte `PROSAPP` v1 format is rejected. The NATIVE_APP publisher keyring is separate from the `/init` trust store and remains empty in production; unknown publishers are rejected, so no production app launch is authorized until a dedicated publisher key and artifact policy are independently reviewed and provisioned. After verification, staged spawn now issues a process-bound one-shot authorization holding a private immutable image snapshot; the ELF loader consumes it exactly once and maps only that snapshot. Rollback retires any unconsumed token and releases its retained process reference.

## Remaining completion gates

1. Exact-head Build/Boot CI must pass on the final PR SHA; this document does not count queued jobs as successful.
2. Add/verify host tests for spawn-request parsing, malformed offset/length combinations, PID/slot exhaustion, failed file-close cleanup retries, failed child-reap retries, and staged child invisibility. Current host coverage includes app-manifest parse/digest/unknown-key rejection and process teardown reservation regressions; it does not yet exercise the full VFS-to-CPL3 spawn path.
3. Run a QEMU/native boot showing an authenticated application launch only after a separate app publisher key is provisioned; capture serial evidence for CPL3 entry, wait/exit, and teardown.
4. Add SMP stress for concurrent spawn, wait, child exit, terminate, and remote-CPU TLB/process teardown.
5. Provision an application publisher public key through a reviewed trust-store change and provide a matching offline signing tool/key custody process. Do not populate the application keyring with the /init key.
