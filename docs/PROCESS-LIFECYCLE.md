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
- Reaping first validates thread-stack/TSS/RSP ownership, handle-table integrity and address-space teardown safety before releasing any child resource.
- A child's own handles to its process object may be closed by its reap transaction; external process-object references must be released by their owners first.
- A second wait after successful reaping fails because the child is no longer present in the live PID registry.

## Resource lifetime

Process address spaces are switched with the process context. A process cannot be reaped while one of its threads is still current, and process exit first terminates all non-dead threads and removes them from runnable queues. The kernel CR3 is restored when the current process exits.

Process destruction is deliberately transactional:

1. `process_exit()` disables local interrupts, switches away from the exiting address space when necessary, terminates its threads and only then publishes ZOMBIE plus the exit code.
2. `process_wait()` disables local interrupts and validates the child's process-object reference count, every dead thread's queue/wait state and owned kernel stack, TSS RSP0 and current RSP, the complete handle table, and the address-space page-table/ownership graph.
3. Only after all preflight checks pass does it close the child's handles and destroy its inactive address space. It then marks the child DEAD; `process_unregister()` releases the dead thread stacks and registry records before dropping the final process-object reference and unlinking the PID.
4. The parent receives the exit code only after successful unregister. A failed preflight leaves the ZOMBIE, handles, address space, thread records and caller output unchanged.

The address-space preflight detects invalid/cyclic page-table trees, page-table aliases across branches, duplicate mapped user physical pages, duplicate owned-page records and stale/mismatched ownership metadata before destruction. The handle-table preflight validates entry metadata, object lifetime and per-table reference counts before close-all begins.

The serialization uses local interrupt exclusion under the current single-CPU model. It is not an SMP locking design and must not be described as SMP-safe.

This keeps exit status observable while preventing the PID registry from exposing a partially reaped process.

## Saved interrupt-frame and IPC waiter lifecycle

A scheduler candidate is removed from the run queue before its saved interrupt
frame is validated. If a READY IPC receiver has an invalid frame, the scheduler
must use the common invalid-frame cleanup path: cancel the exact channel waiter
before marking the thread DEAD. If channel integrity cannot prove safe
cancellation, retain the waiter ownership link and park the thread BLOCKED
without a resumable frame. A DEAD thread must never remain linked in a channel's
waiter array, because later channel operations authenticate every linked waiter.

## Process-object storage and registry identity

Process storage for `struct pros_process` remains caller-owned; it may be static or stack-backed, but its address and complete contents must remain mapped and stable until successful `process_unregister()`. `process_init()` requires a nonzero kernel-assigned PID, initializes an object but does not publish it or grant it registry identity.

`process_register()` is the trusted kernel publication boundary. Before publishing the process-list node, it allocates a private kernel-heap sidecar record that binds the exact caller-owned address. The process registry and identity sidecar are published and removed in the same interrupt-excluded transaction. Registry validation checks both bounded chains and requires exact lockstep pointer correspondence before reading a process node's lifecycle fields. Copying a registered process structure into another supervisor-mapped address therefore does not copy its registry identity.

If sidecar allocation fails, registration fails before publication. `process_create()` must then release the newly created address space and initial object reference; the PID remains unavailable to lookup because no registry entry was committed. The boot regressions cover copied-object substitution, a cyclic sidecar chain, and allocation failure with no published PID or retained address-space root.

The sidecar is a kernel-private exact-address publication record, not a cryptographic attestation mechanism against arbitrary corruption of privileged kernel memory. The storage lifetime remains the caller's responsibility, and interrupt exclusion is still limited to the supported single-CPU model.

## Registry publication state gate

The trusted `process_register()` boundary accepts only `NEW` objects created by
`process_init()` and fully prepared `READY` objects. It rejects
`RUNNING`, `BLOCKED`, `ZOMBIE`, `DEAD`, and out-of-range states before
allocating or publishing the private identity record, and before changing the
PID allocator. A child publication also requires its exact registered parent
to remain nonterminal; a `ZOMBIE` or `DEAD` parent cannot acquire new children.
The startup lifecycle regression checks these rejections and verifies that
registry cardinality, next PID, object reference count, and address-space root
remain unchanged.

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



## Cross-thread stack-alias wait/reap rejection — zero-mutation evidence

The process wait/reap corruption fixture now snapshots the complete fixed 64-slot stack allocator bitmap and quarantine bitmap, the physical allocator free-page count, each of the eight stack-page ownership records across the two process threads, every corresponding VA-to-PA mapping, and each physical page's allocated/free state before invoking the real `process_wait()` and `thread_reap_process()` paths against a deliberate cross-thread physical-page alias.

Both operations must reject the corrupted ownership graph. The test then requires all snapshots and mappings to remain unchanged, confirms the deliberately freed displaced page remains free, restores a unique physical page, and proves the process becomes reapable again. The snapshot helper is deliberately read-only and does not call the global registry validator, because this regression must observe allocator state while the registry is intentionally invalid.

Exact tested source head: `0168b8bed009efdb824762f5b8b21b8ea97a8397`. Build/boot workflow run [44303434840](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44303434840) and Security architecture run [44303434802](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44303434802) both succeeded. The Build job verified its PR merge checkout included this exact head and passed warnings-as-errors compilation, ISO QEMU, and Native BIOS QEMU. Native BIOS QEMU returned the configured bounded timeout 124 after required markers; this is not a natural shutdown claim.

This closes the **specific cross-thread alias zero-mutation snapshot gap**. It does not close the full wait/reap failure-injection matrix, prove arbitrary memory-corruption safety, or imply SMP safety.


## Late-target thread-stack corruption — zero-mutation regression

The multi-thread process wait/reap fixture now snapshots the stack allocation bitmap, quarantine bitmap, physical allocator free-page count, all eight physical stack-page records and their allocated/free states, and every corresponding stack VA-to-PA mapping **before** corrupting the second thread's stack-page metadata. It then requires both `process_wait()` and direct `thread_reap_process()` to reject the late-target corruption while preserving all snapshots, the first and second stack records, TSS RSP0, process ZOMBIE state, PID registration, address-space root, handle, and caller exit-code sentinel. The corrupted metadata is restored before checking the normal retry path.

This specifically demonstrates that a malformed later stack cannot cause an earlier valid stack to be released before the aggregate preflight rejects the process reap. It complements the separate cross-thread physical-page alias fixture; it does not establish the complete wait/reap matrix or SMP safety.

Exact tested source head: `cf7a567fe0eb37ea9fee524e82236e9b6a9a58c3`. Build/boot run [44305026983](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44305026983) and Security architecture run [44305026995](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44305026995) both succeeded. Build merge checkout `7488b105` matched the exact head; warnings-as-errors compilation, ISO QEMU, and Native BIOS QEMU passed. Native BIOS QEMU returned the configured bounded timeout 124 after required markers.


## Process-manager reinitialization guard

`process_manager_init()` is an initialization operation, not a registry-reset API. It now rejects reinitialization while any process remains registered or a current-process reference exists. The rejection preserves the process list, current-process pointer, and PID allocation state. Reinitialization is permitted only after the registry is empty and no process is current.

The process lifecycle boot self-test runs inside the already initialized kernel process manager. It must not reset the manager and silently discard PID 1. The regression attempts manager reinitialization while its parent and child test processes are registered, requires rejection, and verifies both PIDs remain discoverable before continuing the wait/reap tests.

Source commit: `196bedd27a094c16e84e3ac957f2e89c868fb35b`. Its exact-head Build/QEMU and Security workflows both passed (runs [44370517124](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44370517124) and [44370517066](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44370517066)). This is a lifecycle hardening slice only; Phase 1 remains open.


## Thread-stack allocator type integrity

A thread kernel stack may own only ordinary physical data pages. Page-table-typed pages are reserved for paging structures and cannot be returned through the normal non-contiguous stack-page free batch. The thread-stack validator and global registry validator now reject a page-table-typed physical page before any process or kernel-thread reap begins.

The registry integrity self-test temporarily substitutes a page-table-typed page into a non-current thread stack mapping, requires the read-only registry validation to reject it, restores the original mapping and ownership record, and verifies the registry validates again. This prevents a late stack-release rejection from occurring after an earlier stack in a multi-thread reap has already been released.

Exact tested head: `78ccca5380a1e959e3077c0f7a4f53d161e61c8d`. Build/QEMU and Security workflows both passed (runs [44371510064](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44371510064) and [44371509844](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44371509844)). This regression covers allocator page-type integrity; it does not imply arbitrary memory-corruption safety or SMP support.


## 2026-11-29 — aggregate lifecycle rejection snapshots and exact-head verification

This addendum supersedes earlier historical statements above that the complete wait/reap rejection matrix or process/thread graph-snapshot coverage remained open.

At PR #642 source head `ad8b468f031fde475103b63c8e8f3f4ee8137578`, the deterministic boot self-tests now compare exact process/thread graph snapshots around the covered rollback and lifecycle rejection paths.

- Process snapshot: every registered process descriptor byte, process identity-record contents/links, target child owned-page node address/VA/PA/next and allocator ownership state, process registry links/count, heap accounting, target process descriptor, and the complete target user page-table graph including table identities and non-zero entries.
- Thread snapshot: every registered thread descriptor byte (including registry and run-queue links), every trusted thread identity slot, registry/run-queue roots and endpoints, current thread, TSS RSP0, stack reservation/quarantine bitmaps, per-thread stack physical-page allocation state, all 384 leaves in the complete 64-slot stack arena (PA/effective permissions/PMM allocation), and the exact kernel-root-to-PT parent-entry path.
- Spawn rollback rejection snapshots cover unregistered and registered peer-thread rejection, registered-descendant rejection, and preflight failpoints for wait-channel, handle metadata and owned-page/address-space integrity. Each rejection restores injected corruption and compares the original graph before the successful retry.
- Wait/reap snapshots cover zombie-with-descendant, run-queue endpoint corruption, reserved handle slot, missing address-space root, invalid/cyclic process-list links, process object header, handle generation/reserved/rights, external-object reference underflow, invalid stack slot/page, duplicate stack-page ownership, invalid stack size, RSP/RSP0 aliases, and IPC waiter mismatch. The IPC channel structure is byte-compared in addition to process/thread graph state.
- Exact-head Build/boot run [46223016123](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46223016123) and Security architecture run [46223016152](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46223016152) both **SUCCESS**. Build/QEMU logs explicitly contain process lifecycle self-test PASS, scheduler-created CPL3 native process launch PASS, native SYS_EXIT + spawn exit/wait/reap PASS, CPL3 user-fault isolation/exit/wait/reap PASS, and production crash-record write/flush plus two-boot recovery PASS.
- Destructive teardown remains a single-CPU transaction with interrupts excluded. The complete read-only preflight precedes handle close/address-space destruction; thread reap preflights and commits one expected-VA/PA paging+PMM batch, after which only bounded metadata writes/unlinks remain. Object release is a checked refcount decrement with no destructor callback. There is deliberately no injected failure after irreversible commit begins; adding such an injection without a rollback-capable transaction would create an artificial unsupported failure mode.
- SMP remains unsupported. These tests prove the documented single-CPU path and covered injected rejection cases; they do not claim arbitrary memory-corruption immunity or concurrent lifecycle safety.

The Phase 1 native process-execution exit gate in `docs/COMPATIBILITY-FIRST-IMPLEMENTATION-MODEL.md` is now evidenced as met on PR #642's branch. PR #642 remains Draft/Open/Unmerged; no merge is authorized.


## 2026-11-29 — exact-head verification refresh

The process-execution source checkpoint remains `c4529dcfb74527650df3b9a51db24914197cbe4b`; following commits in this documentation sequence do not alter the tested source.

- Build/Boot run [46225338279](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46225338279): **SUCCESS**.
- Security Architecture run [46225338313](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46225338313): **SUCCESS**.
- The Build/Boot workflow completed the warnings-as-errors build, ProsenjitFS block-init diagnosis, ISO QEMU, native BIOS QEMU and production crash-record write/flush with second-process recovery.
- PR #642 remains Draft/Open/Unmerged. The scoped Phase 1 native process-execution exit gate is evidenced as met on the branch; broader OS/microkernel work remains separate. No merge is performed or implied.
