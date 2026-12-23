# Process-root and SMP lifetime reconciliation

**Status:** global VFS root publication is implemented for the native BIOS root; process-root attachment and SMP lifetime integration remain blocked pending the unified ownership protocol.
**Baseline:** native EDD/PCI/ATA integration at `e8b9a745ac4d4f5383a86e1ba6af7bb7f8372f68`.
**Compared work:** PR #790 head `e8f695c792ab716be5346b7ae399214bda1dce37`; PR #794 head `4e8b862077462f4f5b2c1988858c6e7580ce6b60`.

## Findings

### PR #790 is the stronger SMP lifetime foundation, not a ready-to-merge root implementation

Its process registry uses `process_registry_lock`, retained lookup/current-process APIs, and CPU-local current-process ownership. Thread/process lifecycle and address-space state are being moved toward ticket-lock and reference ownership. The address-space implementation tracks active CPU residency and fails remote mutation closed because remote TLB shootdown/acknowledgement is not implemented. AP startup artifacts and QEMU startup exercise exist, but ordinary boot explicitly does not start APs or enable AP scheduling.

Important remaining constraints recorded by the source:
- Global scheduler run queue and thread registry need a single cross-CPU synchronization/ownership protocol.
- IPC waiter registration, block, wake, cancellation, and continuation pins must be one atomic lifetime protocol.
- Address-space active CPU tracking is not a substitute for remote TLB shootdown/acknowledgement and deferred reclamation.
- No AP scheduling until scheduler, process ownership, PMM/VMM, and remote TLB rules are complete.

### PR #794 adds a process root pointer but uses a second lifetime protocol

PR #794 adds `root_vnode`, `process_set_root()`, `process_root_mount()`, and a process-root lifetime self-test. It also adds a standalone `process_lifetime_lock` and `reaping` claim.

The root API's pointer publication/read and process resource release are not consistently serialized by the PR #790 process-registry/lifetime protocol. In particular:
- Root replacement can race with exit/reap unless both participate in the same process lifetime guard.
- A raw `process_root_mount()` return does not itself pin the vnode, mount, provider, filesystem-private state, or block-device/partition view for the caller's entire operation.
- Teardown preflight and subsequent vnode put must be protected against concurrent root replacement; a preliminary refcount read is not an ownership pin.
- A process root must remain stable while path lookup/file operations are admitted, and mount deactivation must drain all process and lookup pins before provider/device reclamation.

Therefore PR #794's process-root code must not be cherry-picked or merged independently into #790. Conversely, #790's current process structure must not be modified with a bare root pointer.

## Implemented global VFS root publication (partial milestone)

The native boot path now has a global root publication layer, without adding an unsafe raw root pointer to `struct pros_process`:

- `kernel/rootfs.c` publishes only an active mount with a live directory root. Publication takes its own vnode reference while holding a VFS mount-operation pin.
- `pros_rootfs_snapshot_acquire()` returns an owned token containing the mount and retained root vnode. `pros_rootfs_snapshot_release()` releases that exact reference.
- `pros_rootfs_unpublish()` blocks new snapshots, drops the publication reference, and leaves a draining-mount barrier. `pros_rootfs_complete_unmount()` clears that barrier only after the filesystem has deactivated and removed its mount root.
- `vfs_mount_pin()/vfs_mount_unpin()` expose the existing ACTIVE-bit/in-flight-operation protocol to external lifetime owners; unmount cannot pass while publication is acquiring its initial reference.
- `pros_storage_mount_native_root()` uses stable static ProsenjitFS and partition-view storage, mounts the uniquely selected native partition, publishes it, then proves an owned snapshot can resolve `/`. Boot halts on failure rather than continuing with a partially published root.
- `pros_storage_unmount_native_root()` serializes teardown and preserves retryable draining/rollback states when outstanding snapshots or I/O failures prevent completion.
- `tests/rootfs_lifecycle_test.c` exercises publication ownership, concurrent snapshot acquisition versus unpublish, no-republish during drain, and successful completion after references are released.

This milestone does **not** attach the root to a process, make process exit/reap root-aware, authorize or launch `/init`, or claim full SMP safety. The process-root design below still requires the #790 lifetime foundation to be reconciled onto the active EDD branch.

## SMP foundation audit and integration boundary

A fresh source audit compared the active native-root branch at `87a17cfe4cf3dd11caf256a33e74dd89299e9f44` with PR #790 head `e8f695c792ab716be5346b7ae399214bda1dce37`. Their common merge base is `495291ecf1f2eda34d507e1c8ed09af641e9bb86`. The active branch changes 53 paths from that base; the SMP branch changes 98, with 14 overlapping paths. A wholesale merge would therefore overwrite or conflict with native EDD, storage, root-publication, VFS, and CI changes; integrate by subsystem and reconcile each overlap.

Important #790 findings:

- It supplies fair ticket locks and local interrupt-state helpers, a bounded CPU-local registry, and per-CPU current-thread/current-process ownership foundations.
- AP CPU-local records are intentionally offline until private GDT/TSS/IDT state is prepared. This is not proof that AP scheduling or cross-CPU run-queue ownership is safe.
- Address-space active-CPU residency is tracked, but remote mutation fails closed; an acknowledged IPI/TLB-shootdown protocol and deferred reclamation are still required.
- `gs_transition_policy.h` is explicitly a pure host-side policy oracle. It performs no MSR access and no SWAPGS. Its own contract says FSGSBASE writes are not yet controlled.
- `user_segment_state.h` only stores and validates FS/GS values. It does not execute RDMSR/WRMSR/SWAPGS or restore segment bases on context switch.
- Consequently, the mandatory GS_BASE/KERNEL_GS_BASE ownership, SWAPGS entry/exit, FS/GS context restore, syscall/timer/exception/NMI integration, two live CPL3 threads, and timer-driven QEMU preemption gates remain **not implemented**, despite the presence of policy headers and host tests in #790.

The follow-on implementation is staged. PR #836 ports independently auditable primitives: ticket lock + IRQ-state contracts, a validated CPU-local registry, bounded per-CPU GDT/TSS descriptor preparation, and pure kernel/user IRETQ frame validation. PR #837 then wires the BSP's CPU-local GS base, kernel-owned FSGSBASE policy, SWAPGS entry/exit, paranoid exception/NMI entry, and per-thread FS/GS MSR save/restore. The GDT/TSS code still prepares memory-resident descriptors only; it does not execute LGDT/LTR or publish APs online. The 14 overlapping paths remain subject to explicit source reconciliation before those larger components are integrated.

## Required unified design

Use the #790 process registry/lifetime ownership as the only process-level serialization authority. Do not introduce a second process lifetime lock.

1. **Process object lifetime:** every operation that accesses process-owned root state holds a retained process reference obtained through the registry/current-owner protocol. Exit/reap first claims the process under the same lifetime guard and prevents new root operations.
2. **Root attach:** acquire a live vnode reference from a mount that is still active; validate that vnode belongs to that mount and is a directory; then, under the process lifetime guard, recheck process is live/not reaping and atomically swap the root pointer. Release the displaced vnode reference only after the pointer swap is complete and no snapshot can still be using it.
3. **Root snapshot:** under the same guard, retain the current root vnode and its mount lifetime; return an owned snapshot token. Callers must release the token. Never return an unpinned raw mount pointer.
4. **Root detach/reap:** under the guard, claim reaping and detach the root pointer exactly once. Release vnode and mount references outside the guard after the detached ownership is exclusive. If any release fails, preserve a retryable, explicit teardown state rather than clearing ownership.
5. **Mount lifetime:** mount ACTIVE admission and in-flight lookup pins must be extended to root/process pins. Unmount atomically closes new admissions, waits for all lookup/root/process pins to drain, then releases provider, filesystem-private storage, partition view, and block device in reverse construction order.
6. **Root publication:** only after native ProsenjitFS mount succeeds, its root vnode is validated and retained, and mount activation succeeds may the global VFS root be published. Publication needs acquire/snapshot and unpublish APIs with refcounted ownership and rollback.
7. **Boot failure rollback:** unwind in strict reverse order: unpublish global root; detach any process roots; deactivate mount/drain pins; destroy filesystem state; release partition view; release stable boot-device reference. No partial root remains visible.
8. **Trusted init:** resolve `/init` through a pinned snapshot of the published native root; require a regular file, enforce executable metadata and security-admission policy, verify signed/authorized image manifest, load into a new address space, then consume a one-shot exec authorization token to create the initial CPL3 thread. Never trust the BIOS EDD hint as authorization.
9. **SMP safety:** no process root pointer access outside the shared lifetime guard; no provider/device reclamation before pins drain; no remote address-space page reclamation before TLB shootdown acknowledgements exist.

## Required deterministic tests

- Root attach versus process exit/reap, with forced interleaving before and after vnode retain.
- Repeated root replacement while a concurrent snapshot holds the old root.
- Snapshot release versus unmount admission closure.
- Failed vnode retain, failed mount activation, failed global publication, and failed process attachment; verify reverse rollback and unchanged prior root.
- Exit/reap retry after injected vnode-put or provider-deactivation failure; verify no double put and no leaked ownership.
- Concurrent lookup and unmount; prove unmount waits or returns busy while a snapshot is pinned.
- Corrupt/missing/non-directory/non-executable `/init`, failed manifest verification, failed admission, failed ELF load, and successful authorized launch.
- Multi-vCPU stress only after remote TLB shootdown and scheduler/lifetime prerequisites are implemented; until then AP scheduling remains disabled.

## Merge/release gate

This audit is not an implementation or runtime PASS. Keep PR #790 and #794 Draft/unmerged until the unified protocol is implemented on one dependency chain, tests exercise the races above, and exact-head Build/Boot + Security + QEMU tests pass. PR #829 remains a candidate-discovery milestone only; it does not publish a production root or launch trusted init.


## BSP GS/FS transition implementation slice (PR #837)

- The bootstrap CPU-local registry is initialized from the BSP APIC identity. `IA32_GS_BASE` points at the BSP's CPU-local record; `IA32_KERNEL_GS_BASE` initially holds the default user GS base (zero).
- CR4.FSGSBASE is cleared and verified. Userspace cannot use FSGSBASE instructions to bypass kernel validation.
- User FS/GS bases are restricted to zero or the lower canonical user interval beginning at 1 GiB. The kernel image and CPU-local records remain in the supervisor-reserved lower 1 GiB; the paranoid entry path can therefore distinguish kernel GS from user GS without dereferencing an untrusted base.
- Initial CPL3 entry, syscall entry/return, and timer IRQ entry/return use SWAPGS based on the actual target frame. Exception entry uses a paranoid IA32_GS_BASE check so an exception/NMI during either side of the SWAPGS transition is handled safely. Invalid GS-base ranges fail closed.
- Vector 2 dispatch is lock-free and non-blocking. The runtime self-test invokes the same vector-2 entry stub with a software `int 2` while the GS bases are deliberately in the user/kernel transition arrangement. This exercises the paranoid SWAPGS stub; it is **not** evidence of an asynchronously injected hardware NMI.
- The scheduler saves outgoing `FS_BASE` and user `GS_BASE` (held in `KERNEL_GS_BASE` while in the kernel) into the thread object, restores the incoming thread's bases, and clears both bases when detaching to a kernel/bootstrap context. CPL3 syscall entry validates the active thread's bases before dispatch. The paired MSR transition and validation snapshots run under an IRQ-save/restore section; a failed scheduler transition never returns to an unverified frame. Exception return selects SWAPGS from the final IRET target and preserves an interrupted CPL0 transition only when the handler returns to the same instruction.
- Host tests cover base-range validation, independent thread state, MSR save/restore, invalid-switch rollback, kernel-thread clearing, and paranoid SWAPGS policy. QEMU also runs a real privileged-MSR switch sequence across two synthetic process-thread records and verifies both FS/GS pairs plus kernel-context restoration. This is not two live CPL3 threads. QEMU boot gates require BSP GS initialization, SWAPGS/vector-2 self-test, the real MSR switch self-test, and successful CPL3 syscall FS/GS validation.

This is a BSP transition slice, not complete SMP. AP startup and per-AP GS/GDT/TSS activation, scheduler run-queue/registry locking, two simultaneously live CPL3 threads, timer-driven CPL3 preemption, hardware NMI injection, remote TLB shootdown/acknowledgement, and safe deferred reclamation remain release gates.
