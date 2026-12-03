# Native Spawn Contract

## Status and scope

**Kernel-internal implementation in progress (PR #719; not merged or runtime-verified).** The current feature branch now contains:
- `thread_init_user()`, which validates an ELF entry and initial user stack and builds a stable per-thread 20-qword CPL3 IRET frame (`CS=0x1B`, `SS=0x23`, reserved RFLAGS bit 1 set, IF enabled (0x202)).
- `process_spawn()`, which creates a NEW process, loads ELF plus argv/envp, prepares the initial user thread, queues it while local interrupts are disabled, and publishes the process registry entry as the final commit point.
- `process_spawn_abort()`, which retries cleanup of an unpublished process and places it in a non-runnable quarantined state if a cleanup preflight rejects.

Boot regression source has been added for successful prepare/publish, CPL3 frame storage/selectors, exit/wait/reap, duplicate-TID rollback, invalid ELF rollback, invalid initial-RSP rejection, and complete argv/envp pointer/string verification. Exact-head build, QEMU execution and Security Architecture checks have **not** yet been observed for PR #719. Therefore this is not yet a verified general launcher.

The API is kernel-internal. There is still no public userspace spawn/exec syscall, VFS path-resolution/admission interface, handle-inheritance contract, or verified scheduler-driven first execution of a process created by `process_spawn()`. The current transaction relies on the documented single-CPU interrupt-exclusion model; it is not SMP-safe. Cleanup corruption/failpoint coverage and exact-head CI remain mandatory before this slice can be called complete.

Architecture boundary: native ELF applications use the Native Subsystem; Windows executables use the separate Windows Subsystem. Both may later integrate with the Shared Desktop Integration Layer. This contract does not put desktop/session logic in kernel-core.

## Current source facts

- `struct pros_process` owns an address space, process state, user entry/stack fields, handle table, parent relationship, and security policies (`kernel/include/process.h`).
- `process_create()` remains a metadata-only helper: it initializes an address space, sets parent and security defaults, publishes the process as READY, and registers it. It does not load an ELF image or create a runnable thread. The new `process_spawn()` is the separate kernel-internal ELF launch path.
- `pros_init_load()` reads and admits `/init`, checks execution security, validates ELF, and calls `pros_elf_load()`. This is an init-image loading path, not a general public spawn/exec ABI.
- `thread_init()` allocates a supervisor kernel stack from the kernel heap, records ownership on the thread, and builds a kernel bootstrap context. The cooperative and interrupt-frame schedulers validate the selected thread's owned stack and publish its top as TSS `RSP0`; failed address-space switches restore the previous `RSP0`, and reaping refuses to free a stack still published there. The `INT 0x80` gate uses IST=0, so CPL3 syscall entry lands on the selected thread's TSS `RSP0` stack. The interrupt-frame ABI includes the CPL3-only user RSP/SS tail (20 qwords total). `thread_schedule_interrupt()` copies user-originated frames into per-thread storage and validates selectors, user RSP and restricted RFLAGS before restoring them. CPL3 timer preemption remains disabled. `enter_user_mode()` in `boot/entry.asm` is a one-off boot handoff with interrupts disabled, not a general process launcher. The current branch adds `thread_init_user()` and `process_spawn()`; however, exact-head runtime verification and a scheduler-driven first execution of a child created by this API remain outstanding. The cooperative `thread_schedule()` path uses kernel-context switching and must never invoke a user entry as a kernel C function; new user threads must be routed exclusively through a validated CPL3 IRET frame. The thread object itself remains caller-owned and must outlive reaping; kernel bootstrap entry is not a user ELF entry mechanism.
- The public syscall ABI currently exposes version, test completion, handle close/duplicate, IPC send/receive, and handle transfer. It has no spawn/exec syscall.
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
8. Allocate and own a distinct kernel stack for the initial thread. The scheduler publishes the selected owned stack top as TSS `RSP0`, and the CPL3 `INT 0x80` gate now uses IST=0 so syscall entry lands on that per-thread stack. The syscall entry regression validates the active stack ownership and the hardware five-word CPL3 IRET tail (`RIP/CS/RFLAGS/RSP/SS`). **Still not implemented for native user launch:** a scheduler-owned first-user-entry frame, an explicit CPL3-aware saved-frame ABI for all scheduler paths, and safe timer preemption. The current boot-time CPL3 test is not a general user-thread launch path.
9. Apply the child syscall/capability policy and a documented handle-inheritance policy. Default to least privilege; never inherit privileged handles implicitly.
10. Prepare the run-queue entry while local interrupts are disabled, then publish the process registry entry as the final commit point. The scheduler cannot observe the prepared queue entry until interrupt state is restored. This is a UP-only transaction, not an SMP publication protocol.

### Success result

Return a child PID/handle only after successful publication. The ABI must define whether the parent receives a PID, a process handle, or both; raw kernel pointers are never returned. The initial thread must begin at the validated ELF entry in user mode, not by calling the entry as a kernel function.

### Failure and rollback invariants

Any failure before publication must leave no externally visible child and no executable thread. The current branch adds retryable `process_spawn_abort()`; if cleanup preflight rejects, it quarantines the unpublished process so the scheduler will not run it. The complete corruption/failpoint matrix and retry-after-each-cleanup-stage tests remain required. Rollback must be idempotent or guarded by explicit ownership flags and must release, in reverse dependency order:
- queued/runnable state (if publication was attempted);
- registered thread objects and their owned kernel stacks;
- mapped ELF pages and page-table/address-space resources;
- inherited/created handles and references;
- executable file/VFS references and temporary image/argument buffers;
- process registry membership, parent-child linkage, and process object ownership.

Do not call final process unregister while the address-space root exists, a thread is live/current, or object references remain. Do not publish a PID/exit result before the corresponding lifecycle transition succeeds. A rollback error must be surfaced and diagnosed; it must not be hidden by returning a generic success.

## Additional current-main lifecycle hardening gate

`process_wait()` currently performs a read-only `thread_process_reapable()` check, releases the process handles/address space, then reaches `thread_reap_process()` through `process_unregister()`. The latter performs additional kernel-stack/TSS/RSP validation not included in the earlier read-only check. Move the complete stack/TSS validation into a non-mutating preflight before irreversible address-space teardown, and test that a failed preflight leaves a retryable ZOMBIE with all resources intact.

### Expanded wait/reap preflight and partial-release hazards

The current ordering has more than one destructive boundary that must be covered by a single read-only preflight or an explicitly retryable staged teardown:

- `thread_process_reapable()` checks that the process is not current, has no live threads, and has no matching non-dead, waiting, or queued thread. It does **not** validate each owned kernel stack's slot/mapping/physical-page ownership, stack-range arithmetic, the active TSS `RSP0`, or whether the current kernel `RSP` lies inside a stack scheduled for release.
- `thread_reap_process()` performs those stack/TSS/RSP checks only after `process_wait()` has already called `process_release_resources()`. A late failure therefore can leave a visible ZOMBIE whose handles and address space have already been destroyed.
- `process_release_resources()` calls `handle_table_close_all()` before `address_space_destroy()`. The close-all loop continues after an individual close error and can leave a partially drained handle table. In addition, address-space destruction can reject the active CR3 after handles have already been closed. Neither path currently supplies rollback of the earlier releases.

Required correction before relying on wait/reap as a transactional primitive:

1. Add a non-mutating, complete reap preflight that validates every matching thread record and owned stack, including checked base+size arithmetic, stack-slot ownership, all guard/stack mappings, physical-page allocation/identity, active TSS `RSP0`, and current `RSP` exclusion.
2. Preflight address-space destruction, including proving that the target root is not the active CR3, before closing any handle or freeing any resource.
3. Validate every handle-table entry and referenced object's type/refcount/generation invariants before the first close. Define how corrupted entries are quarantined or repaired; do not silently drop a reference.
4. Make the destructive commit phase non-failing after preflight under the current single-CPU execution model, or introduce explicit per-resource teardown progress so every failure remains safely retryable. Do not claim SMP safety; add synchronization before concurrent lifecycle operations are enabled.
5. Add fault-injection tests at each preflight and teardown boundary. For every rejected preflight, assert the process remains ZOMBIE and all handles, address-space mappings, thread registry entries, kernel stacks, TSS state, and exit status remain intact. For staged teardown, assert a retry resumes from recorded progress without double-free, lost references, or stale PID visibility.

These are source-confirmed ordering hazards, not evidence that a particular normal execution currently fails. The implementation PR must reproduce the rejection paths with deterministic tests before changing the lifecycle code.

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


## PR #719 source-audit checkpoint — 2026-12-02

- Exact feature revision: use the live head SHA of PR #719; this document is updated with each source-audit checkpoint and must not be treated as a substitute for exact-head CI.
- Source-level assertions passed for the `process_spawn()` declaration/definition, NEW-state CPL3 constructor admission, stable frame installation before thread-registry insertion, selector/RFLAGS values (including CPL3 IF enablement), W^X executable-entry and writable/aligned-stack validation, queue-before-final-registry-publication ordering, fail-closed unpublished-process quarantine, and boot regression source for duplicate TID, invalid ELF/RSP, registered-thread rollback isolation, argv/envp contents.
- These assertions are source inspection only. No compiler, Build/Boot workflow, QEMU, or Security Architecture PASS is claimed. Current-head exact validation remains mandatory.
- Remaining implementation/acceptance gates: aggregate rollback preflight and corruption-injection matrix, a scheduler-driven first execution of a child created by `process_spawn()`, VFS-backed executable admission and handle inheritance, public spawn/exec ABI design, and SMP synchronization.


## CPL3 initial-frame hardening — 2026-12-02

- The initial CPL3 frame now sets `RFLAGS=0x202`: reserved bit 1 plus IF enabled. Leaving IF clear across IRET would prevent maskable hardware interrupts from being serviced by the first user thread; ring-3 code cannot execute `STI` with IOPL=0 to repair that state.
- The frame constructor now rejects writable executable entry pages (W^X) and delegates stack validation to `address_space_validate_user_stack()` so effective user/write/NX permissions and 16-byte alignment are checked consistently.
- The boot regression asserts the exact initial RFLAGS value. Exact-head build and QEMU verification remain pending.


## Registry-authoritative rollback — 2026-12-02

- `process_spawn_abort()` now treats the thread registry as the authoritative ownership set instead of trusting the caller-supplied thread pointer. It terminates and reaps every child-owned thread even if that pointer is NULL, stale, or belongs to a different process; unrelated caller-owned threads are left untouched.
- Boot regression source covers both a NULL thread-pointer abort with a registered child thread and a failed spawn that reuses a thread object already registered to another process. Both cases assert the failed child has no visible PID, address-space root, or object reference while the original thread remains intact.
- Exact-head compiler, QEMU and Security Architecture results are still unavailable; these regressions are source additions, not runtime PASS claims.


## Invalid initial-RSP regression correction — 2026-12-02

- The invalid-RSP boot test now first loads a valid ELF image into the unpublished process and then passes an out-of-range initial RSP to `thread_init_user()`. This isolates the stack-boundary rejection from the independent executable-entry validation.


## Current source-audit result — 2026-12-02

- Rechecked the GitHub feature branch: exactly one `process_spawn()` and one `process_spawn_abort()` definition, one `thread_init_user()` definition, queue admission precedes final process registration, the user frame is copied into stable thread storage before registry insertion, and rollback enumerates all child-owned thread records.
- Rechecked boot regression source for exact RFLAGS `0x202`, invalid ELF, valid-ELF/out-of-range-RSP rejection, duplicate TID, NULL-thread-pointer rollback, and foreign-thread-object isolation.
- These are source-structure assertions only. The exact PR #719 head still has no Actions check runs or workflow runs; do not mark implementation runtime-verified until Build/Boot, QEMU and Security Architecture checks complete.


## Spawn rollback preflight hardening — 2026-12-03

- `process_spawn_abort()` now checks the process object's type and requires exactly the creator reference before terminating threads or releasing handles/address-space pages. An unexpected extra reference leaves the unpublished process quarantined and BLOCKED, rather than partially tearing down resources and discovering the reference mismatch afterward.
- The boot IPC regression fixtures now route CPL3 waiter recovery through the interrupt-frame scheduler. Synthetic kernel frames carry the bootstrap trampoline RIP, and the cancellation fixture restores the worker's original saved frame after the handoff.
- Exact-head Build/Boot and QEMU must still pass before this contract can be marked runtime-verified. The spawn API remains kernel-internal and UP-only; it is not a public syscall or SMP-safe transaction.


## Boot-regression closure — 2026-12-03

- `process_selftest()` now snapshots and restores the live process registry, current-process pointer, and PID allocator around its isolated lifecycle test. Its temporary `process_manager_init()` no longer erases the boot `init_process` entry or leaves a dangling test registry.
- The invalid initial-RSP regression now tests an address beyond `PROSENJIT_USER_STACK_TOP`; `loaded.stack_top + 16` may still be inside the mapped stack page and is not intrinsically invalid.
- Exact-head GitHub Actions build, ISO QEMU boot, native BIOS QEMU boot, and security-architecture checks passed on the preceding implementation commit. The final diagnostics-cleanup commit must be revalidated before merge.
