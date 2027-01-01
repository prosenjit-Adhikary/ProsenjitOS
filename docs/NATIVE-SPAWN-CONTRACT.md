# Native Spawn Contract

## Status and scope

This document freezes the proposed contract for launching a native ELF process without claiming that a public spawn/exec syscall or complete userspace launch path already exists. It is based on the current process, thread, address-space, ELF/init, syscall, and security interfaces. Treat every item marked **required** as a gate for implementation.

Architecture boundary: native ELF applications use the Native Subsystem; Windows executables use the separate Windows Subsystem. Both may later integrate with the Shared Desktop Integration Layer. This contract does not put desktop/session logic in kernel-core.

## Current source facts

- `struct pros_process` owns an address space, process state, user entry/stack fields, handle table, parent relationship, and security policies (`kernel/include/process.h`).
- `process_create()` initializes an address space, sets parent and security defaults, publishes the process as READY, and registers it. It does not itself load an ELF image or create a runnable thread.
- `pros_init_load()` reads and admits `/init`, checks execution security, validates ELF, and calls `pros_elf_load()`. This is an init-image loading path, not a general public spawn/exec ABI.
- `thread_init()` allocates a supervisor kernel stack from the kernel heap, records ownership on the thread, and builds a kernel bootstrap context. The cooperative and interrupt-frame schedulers validate the selected thread's owned stack and publish its top as TSS `RSP0`; failed address-space switches restore the previous `RSP0`, and reaping refuses to free a stack still published there. The `INT 0x80` gate uses IST=0, so CPL3 syscall entry lands on the selected thread's TSS `RSP0` stack. The interrupt-frame ABI includes the CPL3-only user RSP/SS tail (20 qwords total). `thread_schedule_interrupt()` copies user-originated frames into per-thread storage and validates selectors, user RSP and restricted RFLAGS before restoring them. CPL3 timer preemption remains disabled. `enter_user_mode()` in `boot/entry.asm` is a one-off boot handoff with interrupts disabled, not a general process launcher. **Still missing for native spawn:** construction of the first CPL3 frame for a newly created thread, a production launch/publication transaction, and an end-to-end scheduler-created user-thread launch test. The cooperative `thread_schedule()` path uses kernel-context switching and must never invoke a user entry as a kernel C function; new user threads must be routed exclusively through a validated CPL3 IRET frame. The thread object itself remains caller-owned and must outlive reaping; kernel bootstrap entry is not a user ELF entry mechanism.
- The public syscall ABI currently exposes version, test completion, handle close/duplicate, IPC send/receive, and handle transfer. It has no spawn/exec syscall.
- The process/thread lifecycle has explicit cleanup constraints: a process cannot be finally unregistered while its address-space root remains, its object has extra references, or it owns live/current threads. Process exit publishes its exit code only after thread termination succeeds.

These facts are prerequisites and constraints, not proof of a working native application launcher.

## Frozen v1 execution-authority derivation

The root supervisor `/init` is the only v1 process that receives the
**Parent Held** and **Parent Delegable** authority calculated from its own
verified `INIT_IMAGE` manifest and the independent artifact/system ceilings.
Those two masks are distinct: held rights are usable by `/init`; only the
delegable mask may contribute to a child.

For a child, derive **Child Held** as the intersection of the parent's
delegable capabilities/syscalls with the child's own artifact-held ceiling
and system-held ceiling, then narrow it to the child's requested held rights.
The parent's held mask is never an input to this calculation. In v1 every
child's delegable capability and syscall masks are empty, even when its
artifact policy describes a nonzero delegable ceiling. Consequently only
`/init` can spawn v1 children; a child cannot onward-delegate or spawn a
grandchild.

The current `pros_init_artifact_derive_child_authority()` helper implements
the held intersection and empty child-delegable result as a pure policy
operation. It is not a public spawn path: general native-app/driver/package
purpose-specific trust entries, a spawn syscall, staged child construction,
and end-to-end CPL3 child launch remain unimplemented. Unsupported purposes
must continue to fail closed. This section clarifies the frozen v1 policy; it
does not widen authority or change the spawn design.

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
8. Allocate and own a distinct kernel stack for the initial thread. The scheduler publishes the selected owned stack top as TSS `RSP0`, and the CPL3 `INT 0x80` gate now uses IST=0 so syscall entry lands on that per-thread stack. The syscall entry regression validates the active stack ownership and the hardware five-word CPL3 IRET tail (`RIP/CS/RFLAGS/RSP/SS`). **Still not implemented for native user launch:** a scheduler-owned first-user-entry frame, an explicit CPL3-aware saved-frame ABI for all scheduler paths, and safe timer preemption. The current boot-time CPL3 test is not a general user-thread launch path.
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

## Current execution-trust branch lifecycle status — 2027-01-01

PR #1015 updates the wait/reap ordering and kernel-stack reclamation protocol. These changes are on the execution-trust feature branch and remain subject to exact-head Build/Boot, Security Architecture, and real multi-vCPU acceptance; they are not yet a claim about `main`.

- `process_wait()` claims exclusive zombie reaping before teardown, validates the handle table and address-space destroy preconditions, and reaps dead thread records **before** releasing process handles/VFS/address-space resources. A stack/TSS/RSP failure therefore returns before the process's address space or handles are destroyed.
- `thread_reap_process()` now obtains a separate one-shot `thread_reap_claim` under `process_registry_lock`. When no outer reaping owner exists (for example, the early `/init` rollback path or TSS-reap regression), it temporarily closes process admission and restores the previous reap state on completion/failure. Concurrent stack reapers cannot own the same process at once.
- Under the established `process_registry_lock -> thread_registry_lock -> thread_runq_lock` admission ordering, the reaper validates every dead thread, queued/wait/pending/current CPU reference, stack-slot identity, guard pages, mapped physical frames, active TSS `RSP0`, and current `RSP` exclusion. It then detaches the dead registry records.
- All kernel-stack page-table and PMM work runs **after releasing** process/thread registry and run-queue locks. Each page is detached with `paging_unmap_page_checked()`; the per-thread shootdown ticket invalidates the address on every online IPI-ready CPU and retains its exact generation on timeout/transport ambiguity. Physical frames are released only after all matching TLB ACKs. `physical_page_free_checked()` must succeed before the per-page ownership entry is cleared.
- Per-thread unmapped-page bits and the persistent shootdown ticket record partial progress. On any unmap, shootdown, or PMM failure, remaining ownership stays in the thread record, the record is reinserted into the registry, and a later reap can resume without freeing an unacknowledged frame.
- The kernel self-test injects a failure at the second stack-page unmap after the first page has been invalidated/freed. It checks that the first page is not double-freed, later frames remain allocated/mapped, the thread record remains registered, and a retry completes cleanup.

### Process resource-release retry semantics

- `process_wait()` performs the complete thread-stack/TSS/RSP preflight and stack reap before it starts releasing process handles, VFS references or the address space. A thread-reap failure therefore occurs before any process resource release.
- `handle_table_close_all()` validates all entries and their per-slot object-reference accounting under the table lock before it detaches any slot. An invalid/corrupt table is rejected without detaching entries. After successful validation, each detached slot owns a reference, so closing the table releases exactly those references; its destructor callback is void/non-failing by contract.
- Process cleanup records monotonic per-resource completion bits in `pros_process.resource_cleanup_state` for the handle table, cwd vnode, root vnode, root mount and address space. Each bit is published only after the corresponding release succeeds. The vnode pointers, empty handle table and address-space root/list invariants are cross-checked against those bits before a retry continues.
- Final registry unlink validates `PROS_PROCESS_RESOURCE_ALL_RELEASED` both before stack-reap and again under the registry lock immediately before removal. A null address-space root or cleared vnode pointers alone cannot bypass the owner cleanup transaction; the host regression exercises that direct-destroy/incomplete-ledger rejection.
- Root and cwd vnode pointers are cleared only after their corresponding `vfs_vnode_put()` succeeds. The two pointers are validated independently, so after one put succeeds and a later put fails, the remaining owned pointer and completion bits identify exactly what a later wait must release.
- `address_space_destroy()` closes new admission, drains pending unmap tickets, and keeps the root reachable when a pending TLB operation fails. Once destruction succeeds, the root and all subordinate ownership/pin fields must be empty before the address-space completion bit is published. A later wait skips an already-completed destroy rather than attempting to destroy a null root again.
- The kernel self-test injects a root-vnode put failure after cwd release, verifies the ZOMBIE retains its root and address-space ownership, retries and then injects an address-space destroy failure after VFS ownership has been released, and finally retries to a fully reaped child. The host process-reap test additionally injects a failure at final registry unlink after every resource has been released; a second wait must complete without a second address-space destruction. These source tests are not pass claims until exact-head CI runs them. The tests also corrupt one handle object's reference count, verify `process_wait()` rejects teardown without detaching the handle or destroying the address space, restore the reference accounting, and retries successfully.

**Implementation present; runtime acceptance pending:** the kernel now contains a real AP/BSP N-17 late-ACK test on the production TLB IPI receive path. It holds the AP after INVLPG and LAPIC EOI but before ACK, proves the BSP timed out with the same generation/frame quarantined, then releases the late ACK and retries the same process wait/ticket. The kernel also contains real multi-CPU N-18b/N-18c winner-order tests for first-user-thread construction versus ELF unload and process exit/reap. The UEFI/OVMF 2-vCPU, 4-vCPU and supplemental 8-vCPU workflows require both runtime markers. The generic `tlb_shootdown_test` and host barrier tests remain supplemental, not substitutes for these real kernel/QEMU gates. Do not call process wait/reap fully complete until the current exact-head Build/Boot matrix passes.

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
4. A real user-mode launch test proving CPL3 entry and correct initial stack/argument ABI.
5. Exit/wait/reap tests including live-thread refusal, child ownership, failed user copy-out, and repeated cleanup.
6. Warnings-as-errors build and focused kernel regressions.
7. QEMU boot/serial evidence for the exact tested commit, plus security checks. Do not count queued or still-running jobs as passes.

Do not run broad smoke-test matrices for every documentation change. Run only the checks justified by changed source; run full build/QEMU and security gates when executable kernel code or ABI behavior changes.

## Explicit non-goals

This contract does not implement a Windows PE/.exe runtime, MSI installation, dynamic linker, display server, input service, compositor, XFCE session, or general package manager. Those depend on the native launch contract and separate subsystem interfaces.
