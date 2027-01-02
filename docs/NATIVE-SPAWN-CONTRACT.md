# Native Spawn Contract

## Status and scope

This document records the native ELF process-launch contract. The v1 pointer-free SPAWN request ABI and SPAWN/WAIT/TERMINATE/cleanup-retry/EXIT handlers are implemented. `thread_init_user()` builds and validates the first CPL3 IRET frame; `process_spawn_path()` loads and admits the child ELF, creates that user thread, publishes the process, and enqueues it; `pros_init_start()` uses the same user-thread setup for signed `/init`. The remaining acceptance gap is a real QEMU runtime test of the general SPAWN syscall creating and running a child, not construction of the initial CPL3 frame. Production `/init` userspace and service supervision remain separate gates. It is based on the current process, thread, address-space, ELF/init, syscall, and security interfaces. Treat every item marked **required** as a remaining implementation or verification gate.

Architecture boundary: native ELF applications use the Native Subsystem; Windows executables use the separate Windows Subsystem. Both may later integrate with the Shared Desktop Integration Layer. This contract does not put desktop/session logic in kernel-core.

## Current source facts

- `struct pros_process` owns an address space, process state, user entry/stack fields, handle table, parent relationship, and security policies (`kernel/include/process.h`).
- `process_create()` initializes an address space, sets parent and security defaults, publishes the process as READY, and registers it. It does not itself load an ELF image or create a runnable thread.
- `pros_init_load()` reads and admits signed `/init`, validates its manifest and ELF, and calls the authorized loader. General applications use the separate `process_spawn_path()` path, exposed through the v1 public SPAWN syscall.
- `thread_init()` allocates a supervisor kernel stack from the kernel heap, records ownership on the thread, and builds a kernel bootstrap context. The cooperative and interrupt-frame schedulers validate the selected thread's owned stack and publish its top as TSS `RSP0`; failed address-space switches restore the previous `RSP0`, and reaping refuses to free a stack still published there. The `INT 0x80` gate uses IST=0, so CPL3 syscall entry lands on the selected thread's TSS `RSP0` stack. The interrupt-frame ABI includes the CPL3-only user RSP/SS tail (20 qwords total). `thread_schedule_interrupt()` copies user-originated frames into per-thread storage and validates selectors, user RSP and restricted RFLAGS before restoring them. CPL3 timer preemption is covered by the separate QEMU acceptance path and must not be inferred from spawn coverage. `enter_user_mode()` in `boot/entry.asm` is a one-off boot handoff with interrupts disabled, not the general child-process launcher. General child launch already uses `thread_init_user()` to build a validated CPL3 IRET frame and `process_spawn_path()` to publish and enqueue that thread. The cooperative `thread_schedule()` path uses kernel-context switching and must never invoke a user entry as a kernel C function; user threads must be routed exclusively through the validated CPL3 IRET frame. The thread object itself remains caller-owned and must outlive reaping; kernel bootstrap entry is not a user ELF entry mechanism. The remaining test gate is end-to-end QEMU execution of a child launched through the public SPAWN syscall.
- The public syscall ABI in `include/abi/syscall.h` now assigns syscall numbers for PROCESS_SPAWN, PROCESS_WAIT, PROCESS_TERMINATE, PROCESS_SPAWN_CLEANUP_RETRY, and PROCESS_EXIT. `include/abi/process.h` defines the 48-byte pointer-free v1 SPAWN request. Kernel handlers and host/source regressions exist. The kernel launch path calls `process_spawn_path()`, which loads and verifies the app manifest and ELF, invokes `thread_init_user()`, clears staged visibility under process publication admission, and enqueues the runnable child. This is code-level implementation, not yet a QEMU proof that the public SPAWN syscall launches a child through its first CPL3 instruction and that WAIT observes its exit. Do not describe the current host/source tests as end-to-end runtime acceptance.
- The application publisher trust store now contains exactly one owner-supplied Ed25519 public key (key ID `949ecf909f6c486479ec9f3bc10658d2`), independent of the `/init` trust anchor. No host fixture key is included in the application trust table. A host regression checks the exact 32-byte key, derived key ID, and single-entry policy. Positive production SPAWN runtime acceptance still requires a signed ELF/manifest produced with the matching private key, which must remain outside the repository. Never generate or substitute another key.
- The process/thread lifecycle has explicit cleanup constraints: a process cannot be finally unregistered while its address-space root remains, its object has extra references, or it owns live/current threads. Process exit publishes its exit code only after thread termination succeeds.

These facts are prerequisites and constraints, not proof of a working native application launcher.

## Required spawn contract

### Inputs

The implemented v1 versioned spawn interface accepts only bounded, validated user inputs:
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
8. Allocate and own a distinct kernel stack for the initial thread. The scheduler publishes the selected owned stack top as TSS `RSP0`, and the CPL3 `INT 0x80` gate now uses IST=0 so syscall entry lands on that per-thread stack. The syscall entry regression validates the active stack ownership and the hardware five-word CPL3 IRET tail (`RIP/CS/RFLAGS/RSP/SS`). The first-user-entry frame is implemented by `thread_init_user()` and is consumed by the interrupt-frame scheduler path. This does not by itself prove general child-process launch: a QEMU test must exercise SPAWN from a CPL3 parent, observe the child execute in CPL3, and reap it with WAIT. Timer preemption has separate existing acceptance gates and must not be inferred from this spawn test.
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

## Current WAIT/reap hardening status

The WAIT/reap path now has a retryable resource-release commit with explicit ownership invariants:

- `process_wait()` claims exclusive reap ownership, validates the handle table and each remaining vnode independently, and calls `process_address_space_reapable()` before teardown. It accepts a one-sided root/cwd pointer only when the remaining vnode still belongs to the recorded mount; this is the valid retry state after one vnode put succeeded and the next failed.
- Child WAIT uses an explicit wait-kind tag. Cancellation detaches the child's waiter registration and clears the process pointer from the thread's generic wait channel, so an invalid/dead waiter cannot be mistaken for an IPC channel or permanently block thread-stack reap.
- `thread_process_reapable()` rejects current/live/waiting/queued/active threads. `thread_reap_process()` repeats its checks while holding the thread registry and run-queue locks. Before releasing any stack it validates checked base+size arithmetic, active TSS `RSP0`, current kernel `RSP`, CPU activity/pending transitions, stack-slot ownership, guard mappings, mapped physical pages and physical-page allocation identity.
- `handle_table_close_all()` validates the complete table before detaching entries. Under the process reaping gate, the table cannot gain new process-owned handles; the table-owned object references remain sufficient for each atomic `object_release()`. A validation failure occurs before any entry is detached.
- `vfs_vnode_put()` either decrements the process-owned reference or returns before changing it. The corresponding process pointer is cleared only after a successful put. If cwd release succeeds and root release fails, WAIT preserves the remaining root pointer/mount and retries only that reference; the preflight no longer rejects this legitimate partial state.
- `process_address_space_reapable()` uses `address_space_can_reap()`: it rejects a missing root, active destroy, user-range pins, active CPU residency and a root still loaded in local CR3, but deliberately allows quarantined pending unmaps. `address_space_destroy()` owns their remote TLB-ACK drain; if an ACK is still pending it leaves the root and pending records intact for a later WAIT retry. On success it clears the root and owned/pending lists. A later WAIT also accepts an already-destroyed address space only when every ownership/residency/pin field is empty.
- These owned fields are the teardown progress record: handle-table entries, vnode pointers/mount, and address-space root/list state record which stages have completed. A separate journal would duplicate this authoritative state.
- If the final registry unlink fails after resources have been released, WAIT restores ZOMBIE state. A subsequent WAIT recognizes the already-destroyed address space and completes without a second vnode put or page-table free.

The host process-reap regression now injects one failure at each of three destructive boundaries: vnode put, address-space destroy, and final registry unlink after resource release. It checks the child remains retryable ZOMBIE, reference counts and ownership fields reflect only completed stages, and subsequent retries do not double-release resources.

The kernel QEMU test path also exercises the real thread-stack/TSS teardown: it creates a process-owned thread with a real guarded kernel stack, deliberately points TSS `RSP0` at that stack and proves `thread_reap_process()` refuses the unsafe release, restores the real active stack, then calls public process WAIT/reap and verifies the thread stack and address-space root are reclaimed. A second QEMU path reaps a process thread that was blocked on an IPC channel and verifies its waiter pin is detached. This is stronger than the host test stubs; retain these runtime checks.

### Remaining process-management acceptance gates

1. Add a real QEMU test invoking public SPAWN from a CPL3 parent, proving the child reaches CPL3 at its ELF entry with the expected argument/environment stack, exits, and is reaped by WAIT. The current CPL3 probe proves only that an unmapped SPAWN request is rejected with EACCES.
2. The sole owner-supplied application publisher public key is provisioned in the separate production trust store and is covered by a host regression. Positive production SPAWN still requires a matching owner-signed ELF/manifest fixture; the private key must stay outside the repository. Do not generate or substitute another key, and do not reuse the separate `/init` trust anchor.
3. A production `/init` ELF, owner-signed release-manifest provisioning, and a userspace init/service supervisor remain separate deliverables. The signed installer and kernel startup path do not constitute those userspace artifacts.

These are explicit remaining acceptance/deployment gates; do not label the full Process Management scope complete or release-ready until they are satisfied.
## Required lifecycle semantics

- Parent exit policy must be explicit: reject exit while live children exist, or implement reparenting before permitting exit. Do not leave dangling parent pointers.
- Wait/reap must validate parent-child ownership and user output pointers before mutating state. A failed copy-out must not silently reap a child or lose its exit status.
- Exit, wait, and spawn must define behavior for duplicate requests, PID exhaustion/reuse, quarantined callers, and concurrent lifecycle operations.
- Scheduler/run-queue and process registry operations need a synchronization strategy before SMP or concurrent spawn/exit is supported. Existing single-path tests do not prove race freedom.
- The public syscall number, register convention, errors, and ABI version change must be added deliberately with compatibility tests; do not reuse existing syscall numbers.

## Focused verification gates

Before marking spawn implemented:
1. Source-level tests for each failure point and rollback ownership.
2. Tests proving failed spawn leaves no PID-visible child, runnable thread, leaked address space, kernel stack, handle, or VFS reference.
3. Tests for malformed ELF, invalid user buffers, oversized arguments, permission/admission denial, allocation failure, and PID collision/exhaustion.
4. A real QEMU test invoking public SPAWN from a CPL3 parent, proving the child reaches CPL3 at its ELF entry with the expected argument/environment stack, exits, and is reaped by WAIT. A test-only CPL3 QEMU probe now covers the negative boundary case (an unmapped request pointer is rejected with EACCES); this is not positive child-launch acceptance.
5. Exit/wait/reap tests including live-thread refusal, child ownership, failed user copy-out, and repeated cleanup.
6. Warnings-as-errors build and focused kernel regressions.
7. QEMU boot/serial evidence for the exact tested commit, plus security checks. Do not count queued or still-running jobs as passes.

Do not run broad smoke-test matrices for every documentation change. Run only the checks justified by changed source; run full build/QEMU and security gates when executable kernel code or ABI behavior changes.

## Explicit non-goals

This contract does not implement a Windows PE/.exe runtime, MSI installation, dynamic linker, display server, input service, compositor, XFCE session, or general package manager. Those depend on the native launch contract and separate subsystem interfaces.
