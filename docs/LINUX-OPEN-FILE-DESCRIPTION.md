# Linux VFS Open-File-Description Design

Status: Phase 2 runtime integration is in progress. Guest FD read/write, syscall fault handling, provider-write retry, descriptor-table exhaustion, and rollback tests are implemented; Phase 2 is not complete.

## Scope

This milestone connects the existing per-process Linux descriptor tables to the VFS without changing the guest descriptor ABI. A Linux descriptor remains a small integer in a process-local table. It must never expose a kernel pointer, VFS object address, or native capability token.

The shared open-file-description is the ownership boundary. A successful open creates one kernel-owned description and one VFS file handle. Every descriptor produced by dup, dup2, or process inheritance retains that same description. It must not create another VFS file handle.

## Required state

A typed Linux VFS open-file-description contains:

- The native reference-counted object header.
- Exactly one initialized `pros_vfs_file` whose lifetime is owned by the description.
- A stable type discriminator so generic `PROS_OBJECT_FILE` test objects cannot be mistaken for VFS descriptions.
- A lifecycle state distinguishing live, final-close-in-progress, and cleanup-pending states.

The VFS file's `position` is the shared offset. The existing VFS `operation_busy` gate serializes read, write, seek, and close operations on that one file object. Descriptor flags such as `FD_CLOEXEC` remain in each FD-table entry and are never stored in the shared description.

## Operations

1. Open: perform VFS path lookup/open using the current kernel-derived credentials. Publish the FD only after the VFS file is fully initialized. On FD allocation failure, close the unpublished VFS file; if provider close fails, retain a kernel-owned retry record rather than discarding the live handle.
2. Acquire: pin the native description while the descriptor table lock is held; validate descriptor-local state and required native rights; release the table lock before invoking VFS.
3. Read/write/seek: operate on the one embedded VFS file. VFS updates its position only after successful I/O. A failed operation must not publish a new offset. Read and write rights are checked on every call.
4. dup/dup2: retain the same description. dup clears CLOEXEC on the new descriptor. dup2 publishes the replacement atomically, then releases the replaced descriptor reference outside the namespace lock.
5. Inheritance: child entries retain the same description references; descriptor-local flags are copied. Parent and child therefore observe the same file offset.
6. Close: non-final descriptor close only drops that descriptor's reference. The final descriptor close must run the provider close before dropping the last description reference. A failed provider close leaves the descriptor installed and retryable.
7. Exec/exit: CLOEXEC and process teardown must use the same retryable close path. A failed final provider close must leave enough ownership state for a later retry; bulk table teardown must not silently free an open VFS file.

## Locking and concurrency

- Never invoke a filesystem/provider callback while holding the global object/FD namespace lock or with interrupts disabled.
- The namespace lock protects descriptor publication, reference acquisition, and descriptor-local flags only.
- The VFS file operation gate protects the shared file cursor and provider operation.
- Final-close admission must prevent new retains/duplications after the description has been designated as closing. Existing operation pins must drain before provider close.
- The current process lifecycle is UP-oriented. Do not label this implementation SMP-safe until process registry, FD table lifetime, object references, and close-vs-operation teardown have an SMP-safe lifetime protocol.

## Failure and test requirements

The boot-time regression must cover:

- Two descriptors created by dup share one offset: seek through one, read through the other, and verify the provider sees the expected offset.
- Inherited parent/child descriptors share the same offset.
- Successful read/write advances the offset by the provider-reported byte count; failed I/O and invalid arguments leave it unchanged.
- CLOEXEC is per descriptor; closing one duplicate does not close the shared VFS file while another descriptor remains.
- dup2 replacement is atomic and releases the old description exactly once.
- Access denial for read/write occurs before provider callbacks.
- Provider close failure leaves the final descriptor and VFS file live; a subsequent retry succeeds and releases the vnode/mount ownership exactly once.
- Allocation failure, FD-table exhaustion, reference overflow, malformed entry state, and process exit retry paths do not leak or double-release references.

Run the warnings-as-errors build, Security Architecture checks, ISO QEMU and native BIOS QEMU on the exact PR head. Physical hardware validation is a separate pending gate.


## Implementation boundary discovered by source audit

The generic object reference count currently conflates two different ownership classes:

- Descriptor references held by FD-table entries (including duplicates and inherited entries).
- Temporary references returned by pros_linux_fd_acquire() while an operation uses the object.

That distinction matters. If the final descriptor is closed while a temporary operation reference exists, the descriptor reference is not the object's final generic reference. A close hook tied only to object->refcount == 1 would therefore run too late, potentially from the temporary operation's release path, after the guest descriptor has already been removed. The existing void finalizer cannot report or retry a provider-close failure.

Consequently, do not bolt a fallible VFS close callback onto the generic finalizer or infer "last descriptor" from the generic object refcount. The typed description needs separate, synchronized counters/state for:

- Published descriptor references (dup and inheritance change this count).
- In-flight operation pins (read/write/seek acquire and release these).
- Final-close ownership/state (blocks new descriptor references and new operation pins once closing is admitted).

The final close transaction is:

1. Under the FD namespace lock, validate the entry and reserve final-close admission only if this is the last descriptor reference. Keep the entry installed while close is pending.
2. Prevent new dup, inheritance, and operation acquisition from the closing description. Existing operation pins must drain; if the current kernel cannot wait safely, return a retryable busy result without freeing anything.
3. Release all namespace/object locks and invoke vfs_file_close() with interrupts enabled.
4. On provider failure, restore the description to live state and leave the FD entry intact.
5. On provider success, reacquire the namespace lock, verify the reserved entry/transaction identity, detach it, and release the description's VFS/mount ownership exactly once.

For a non-final descriptor close, detach only that FD entry and decrement the descriptor-reference count; do not call VFS close. dup2 must reserve/close a final target description before publishing the replacement, or fail without changing the target. CLOEXEC and process-exit must iterate through this same close transaction rather than bulk-clearing entries first.

This is a correctness prerequisite, not a claim that the mechanism has been implemented. The current generic Linux FD API remains suitable for native shared-object tests but is not yet a safe backing layer for fallible VFS final-close semantics.

## Second source-audit findings: teardown lock context

The implementation audit also confirms that the existing generic FD table is not a suitable place to call a fallible VFS close callback directly:

- The FD implementation lives in `kernel/object.c`. Install, acquire, dup, dup2, close, CLOEXEC, close-all, and inheritance all manipulate generic `pros_object` references.
- `pros_linux_fd_close()` detaches the descriptor before calling `object_release()`; bulk CLOEXEC and close-all detach all selected entries before releasing references. This is acceptable for the existing generic-object contract, but cannot preserve a final VFS descriptor when provider close fails.
- `process_exit()` in `kernel/process.c` holds the process IRQ-exclusion region from preflight through `pros_linux_fd_table_close_all()`. A VFS/provider close must not be introduced into that path unchanged: it would execute under process IRQ exclusion, contrary to the VFS callback/locking contract.
- `process_inherit_guest_namespaces()` likewise wraps FD inheritance in process IRQ exclusion. The typed-description retain path must have a documented lock order and must not introduce callbacks there.
- `pros_vfs_file.operation_busy` is a fail-fast serialization gate, not a storage-lifetime pin. The VFS header explicitly disclaims close-vs-free SMP safety. A description-level operation pin must protect the containing allocation before entering any VFS API; the VFS gate alone is insufficient.

Therefore the integration needs a process-teardown redesign as well as a typed description. In particular, process exit must first stop guest execution and reserve a stable teardown state, then release process IRQ exclusion before invoking retryable descriptor close operations. The process/table storage must remain owned across a failed close so a later exit/reap retry can resume safely. Do not merely move the close call outside the critical section without adding a state/serialization protocol: concurrent process lifecycle operations must not race the unlocked teardown.

No runtime code was changed by this audit. The current PR remains a design checkpoint until the typed lifecycle and process teardown protocol are implemented and tested.

## Third source-audit findings: reap and allocation ownership

The process lifecycle audit extends the teardown constraint beyond `process_exit()`:

- `process_wait()` holds process IRQ exclusion while it validates the zombie, reaps threads, calls `process_release_resources()`, destroys the address space, and unregisters the child. `process_release_resources()` calls `pros_linux_fd_table_close_all()` and frees the FD table.
- A retryable VFS close therefore cannot simply be moved from `process_exit()` into the current `process_wait()` resource-release helper. The provider callback would still execute inside the IRQ-excluded reap transaction.
- The existing process teardown already supports retry after resource-release failure: the child remains a registered zombie and a later wait can retry. The typed FD close path should preserve this property, but the retry must occur outside IRQ exclusion while the process registry and child storage remain pinned.
- `process_inherit_guest_namespaces()` also holds process IRQ exclusion around descriptor inheritance. A typed description retain must be a bounded, non-callback operation compatible with that lock context, or inheritance must be moved to a separately serialized transaction.
- The kernel heap exposes `kmalloc()`/`kfree()`, so a description can own stable storage independent of an FD table slot. Allocation failure and unpublished-open rollback still need explicit ownership rules; a failed provider close during rollback must keep the description reachable from a kernel-owned cleanup record.

### Required process teardown state machine

The process-level protocol must distinguish at least:

- LIVE: guest execution and namespace operations are permitted.
- EXITING: new guest namespace operations/inheritance are rejected; threads are being stopped.
- ZOMBIE_CLEANUP_PENDING: guest threads are stopped; descriptor close may be retried; process, FD table, and descriptions remain allocated.
- REAPING: one serialized waiter owns resource teardown; competing waiters fail/retry without touching the same resources.
- DEAD: all descriptor/provider ownership and address-space resources are released; unregister is now safe.

The process registry transition and ownership of the teardown token are committed under the process IRQ-exclusion region. Provider closes, heap frees, and other potentially fallible callbacks run only after leaving that region. Before returning from a failed cleanup attempt, the process returns to a retryable zombie-cleanup state without freeing its FD table or process storage. The final DEAD/unregister commit is performed only after all fallible resource cleanup succeeds and the process teardown token is still owned.

This is a design requirement, not an implemented state machine. Do not add these states as enum values until all process-state readers, transitions, tests, and rollback paths are updated together.

### Concrete implementation boundary

The first runtime patch should be limited to the typed description object and its unit/boot self-tests, without routing process exit through it yet. It should establish and test:

- A stable heap-owned description with one `pros_vfs_file`.
- Separate descriptor-reference and operation-pin counters, protected by a single documented synchronization primitive.
- LIVE/CLOSING/CLOSE_FAILED/CLOSED transitions and overflow/underflow rejection.
- Operation admission that pins the description before dereferencing the embedded VFS file.
- A non-final descriptor release that never calls provider close.
- Final close that returns retryable busy while operation pins exist, invokes `vfs_file_close()` with interrupts enabled and no namespace lock held, preserves the description on provider failure, and frees it only after successful close and zero pins.
- No generic object finalizer is used to perform the fallible provider close.

Only after those tests pass should FD-table entries gain a typed-description discriminator and route dup/inherit/close through this lifecycle. Process exit/reap integration is a later patch with its own teardown-state tests. This sequencing avoids simultaneously changing the object namespace, VFS provider lifetime, and process registry in one unreviewable change.

## Fourth source-audit finding: heap allocation is not SMP-safe

A further prerequisite was found before implementing the planned heap-owned description:

- `kernel/heap.c` mutates `heap_head`, `heap_end`, `heap_used`, and the doubly linked block list in `kmalloc()`/`kfree()` without a heap lock or atomic ownership protocol.
- The allocation-failure test seam is atomic, but that does not serialize allocator metadata or make allocation/free SMP-safe.
- `kmalloc()` may call `heap_grow()`, which allocates physical pages and calls `paging_map_page()`. Adding a naive IRQ-disabling spin lock around the allocator without auditing paging/physical allocator lock order and interrupt-context callers could introduce lock inversion or deadlock.
- Consequently, a dynamically allocated typed description cannot honestly be advertised as SMP-safe while using this allocator. The description's own atomic reference counters would not repair allocator races.

Implementation decision: do not add heap-allocated VFS descriptions or claim SMP safety yet. Before choosing storage, audit every allocator caller/context and the physical allocator/paging lock order. Then either (a) make the heap allocator SMP-safe with a reviewed lock-order/IRQ contract and tests, or (b) introduce a bounded, explicitly capacity-limited static description pool whose slot reservation/release is atomic and whose capacity exhaustion fails cleanly. A static pool is not an excuse to hide a fixed resource limit: its capacity and exhaustion behavior must be part of the kernel contract.

This is a newly identified prerequisite, not a completed fix. No allocator or runtime code was changed in this audit.

### Allocator dependency widened by exact call-graph audit

The prerequisite is not limited to the general heap:

- `physical_page_alloc()`/`physical_page_free()` mutate the PMM bitmap, free-page count, allocation hint, and user bitmap without a lock/atomic reservation protocol.
- `paging_map_page()` and its page-table creation path also mutate shared page-table structures without an SMP serialization primitive in the inspected implementation.
- `heap_grow()` nests PMM allocation and paging map; therefore independently adding a heap lock, PMM lock, and paging lock without a global lock order would be unsafe.
- Current in-tree heap allocation call sites include init image loading, address-space ownership bookkeeping, and FAT provider vnode/data allocation. The allocator is a shared kernel primitive, not a private FD subsystem detail.

This establishes a broader prerequisite: do not claim SMP-safe dynamically allocated VFS descriptions until the allocator/PMM/paging mutation paths have a reviewed synchronization and lock-order contract. The existing source is currently UP-oriented in these paths. The Phase 2 FD work must not silently imply that SMP stress tests can validate an architecture whose shared memory allocators and page-table mutations are not yet SMP-safe.

For the first description lifecycle implementation, keep the API and tests separable from allocation policy. Storage selection (heap after allocator hardening versus bounded static pool) is an explicit design gate, not an implementation detail.


## Fifth source-audit finding: SMP is not an enabled execution mode

The exact PR-head source audit checked the paging, PMM, heap, and CPU-startup paths:

- The inspected tree contains no AP startup path or secondary-CPU initialization entry point; searches for lapic_start_ap, smp_init, and equivalent startup symbols found no implementation. The current boot path therefore provides no evidence that more than the boot CPU executes kernel code.
- kernel/usb_dma.c contains a private atomic spinlock for its DMA allocation registry. It is local to that subsystem and does not protect heap, PMM, or page-table metadata; it is not a reusable kernel-wide lock contract.
- kernel/heap.c has no lock around the allocator list/frontier/accounting.
- kernel/memory.c has no lock around PMM bitmaps, free-page accounting, allocation hint, or user-page bitmap.
- kernel/paging.c has no lock around page-table creation/publication, mapping, unmapping, or the MMIO virtual allocation cursor.
- Existing local cli/IRQ-exclusion regions elsewhere in the kernel cannot provide inter-CPU mutual exclusion. Conversely, a spinlock that leaves local interrupts enabled can deadlock on a same-CPU interrupt re-entering the protected allocator.

This changes the implementation boundary: Phase 2 must not add a misleading claim of SMP safety or attempt SMP stress tests as if AP execution were already supported. First define the actual supported concurrency contract for the current UP kernel (including interrupt-context allocation policy and IRQ-save lock semantics), then introduce a reusable lock primitive and a reviewed global lock order for heap -> PMM/page-table growth interactions. Keep callbacks and potentially blocking provider operations outside these locks. SMP support remains a separate architectural milestone requiring AP startup, per-CPU state, TLB shootdown/IPI rules, scheduler/process synchronization, and multi-CPU tests.

This audit does not establish that allocator code is safe under arbitrary interrupt re-entry; it establishes that no SMP startup path was found and that existing allocator metadata has no synchronization. No runtime code was changed by this audit.


## First allocator synchronization implementation

Runtime synchronization has now been introduced on the Phase 2 branch:

- `kernel/include/spinlock.h` defines an atomic IRQ-save spinlock. It saves the caller's interrupt-enable state, disables local interrupts before taking the lock, uses acquire/release atomics, and restores the original flags on unlock. Nested distinct locks preserve an already-disabled IF state.
- `kernel/memory.c` serializes runtime PMM allocation/free, contiguous allocation/free, user-page classification, managed-page queries, counters, high-allocation enablement, and the allocation-failure test seam. User-page allocation now marks the page as user-mappable in the same critical section as page allocation.
- `kernel/heap.c` serializes heap list/frontier/accounting mutations and the heap-used query. Heap growth is performed while the heap lock is held; PMM allocation completes and releases its lock before the page-table mapping call.
- `kernel/paging.c` serializes runtime map/unmap and page-table query/translation operations. MMIO virtual ranges are reserved under the paging lock before page mapping begins, so concurrent requests cannot receive overlapping ranges. Failed reservations may leave unused holes; the cursor is intentionally never rolled back.

### Lock order and boundaries

The nested lock order is **heap -> paging -> PMM**. Paging may allocate/free page-table pages while holding the paging lock, so it may acquire PMM. Heap growth may call PMM and paging, but it releases the PMM lock before entering paging. PMM code must not call heap or paging while holding the PMM lock. No filesystem/provider callback is invoked by these locks.

The boot-only initialization routines `physical_memory_init()`, `physical_memory_init_from_boot_v1()`, `paging_init()`, and `paging_set_physical_limit()` still require exclusive boot-time execution before runtime allocation/mapping begins. They are not general concurrent reinitialization APIs.

The current source scan found allocator calls in boot/self-test, init image loading, address-space and thread-stack lifecycle, ELF loading, and FAT provider paths; it found no direct allocator call in the hardware interrupt-handler paths inspected. Allocator use from hard IRQ context remains unsupported policy and must not be introduced without a separate bounded/nonblocking design.

### Validation limits

These locks serialize metadata and prevent same-CPU interrupt re-entry while a lock is held. Their atomic operations are suitable as a building block for future multi-CPU mutual exclusion, but this does **not** make ProsenjitOS SMP-ready or prove page-table correctness on multiple CPUs. AP startup, per-CPU state, remote TLB shootdowns, scheduler/process synchronization, lock contention tests on multiple CPUs, and physical hardware validation remain separate gates. No SMP stress-test pass is claimed.


## Sixth source-audit finding: syscall entry currently keeps IF clear

The callback execution-context audit found another prerequisite for VFS-backed FD close:

- `kernel/idt.asm:isr128` executes `cli` before calling `syscall_dispatch()`. The inspected syscall dispatcher does not establish an interrupt-enabled callback window; therefore its normal C dispatch path runs with IF clear.
- The process lifecycle has separate IRQ-excluded regions around exit/reap and resource cleanup. Moving a VFS close callback into those paths unchanged would also keep IF clear.
- The VFS file operation gate is deliberately fail-fast and does not itself enable interrupts. Calling `vfs_file_close()` after releasing the FD namespace lock is therefore not sufficient proof that the provider callback runs in a safe context.

Do not unconditionally execute `sti` inside a generic close helper: callers may still own a higher-level process/lifecycle critical section whose invariants depend on IF remaining clear. The final-close transaction needs an explicit interruptible execution contract (or a dedicated kernel cleanup worker) that proves no process/namespace critical section remains held, while retaining the description and FD entry across preemption and provider-close failure. Until that contract exists, a typed final close attempted from an IF-clear context must fail retryably without detaching the descriptor or releasing the VFS file.

This is a newly verified execution-context blocker. No syscall entry, process lifecycle, or VFS callback code was changed by this audit.


## Seventh source-audit finding: per-address-space and thread-stack metadata remain outside this lock layer

The allocator lock implementation protects the shared heap, PMM, and kernel-root paging APIs. It does not serialize every page-table or stack-allocation data structure in the kernel:

- `kernel/address_space.c` directly mutates each process address-space page-table hierarchy in `address_space_map_user_page()` and `address_space_unmap_user_page()`, and walks/frees that hierarchy in destroy/translation/range-validation paths. No per-address-space or global address-space lock is present in the inspected implementation.
- The owned-page linked list (`space->owned_pages`) is also mutated without a lock. A future lock must account for `address_space_map_user_page_owned()` allocating its tracking node from the heap and `address_space_destroy()` freeing tracking nodes; simply holding one address-space lock across those heap operations could invert the heap/address-space lock order.
- `kernel/thread.c` explicitly labels its stack-slot bitmap as a single-CPU allocator pending scheduler/run-queue locking. Slot reservation/release, stack registry traversal, and test counters are not protected by the new heap/PMM/paging locks.

These paths are not advertised as SMP-safe by this change. They remain separate synchronization work before AP startup or concurrent process/address-space mutation is enabled. The current Phase 2 typed-description work may use the hardened heap for storage, but it must not infer that process address-space page tables or thread-stack registry state are thereby protected.


## Callback-context groundwork implementation

The process lifecycle now tracks nesting depth for its IRQ-excluded registry/teardown critical sections:

- `process_irq_save()` increments the UP-only depth after disabling interrupts; `process_irq_restore()` decrements it before restoring the saved flags.
- `process_vfs_callback_context_safe()` briefly preserves/disables/restores the caller's IF state and reports whether the process critical-section depth is zero.
- `process_selftest()` verifies the helper rejects a nested process critical section and returns to safe after the matching restore.

This helper does not itself enable interrupts, pin a process, run a callback, or make the process lifecycle SMP-safe. The future typed final-close path must still establish a process/table lifetime pin, check this guard, open a bounded interruptible callback window while no lifecycle critical section is held, restore the caller's IF state, and preserve the descriptor on provider-close failure.

Validation on the exact head containing this groundwork: Security architecture checks PASS; warnings-as-errors build PASS; PMM host reservation test PASS; ISO QEMU boot-test PASS. Native BIOS QEMU was skipped by the changed-path policy for this process-only change. Physical hardware validation remains pending.


## Typed open-file-description lifecycle: first runtime implementation

The first isolated runtime module now exists in `kernel/linux_vfs_fd.c` with its contract in `kernel/include/linux_vfs_fd.h`:

- A typed description owns exactly one moved-in `pros_vfs_file`; creation validates the active mount, initialized file vnode, matching provider operations, idle VFS operation gate, and trusted open credentials before transferring ownership.
- The description tracks descriptor references separately from in-flight operation pins. Both counters are protected by its IRQ-save lock; generic object references are retained/dropped in the same critical transaction so the owner cannot be freed between a pin-count update and its object reference update.
- Read, write, and seek use the same embedded VFS file, preserving one shared 64-bit position. Read/write provider callbacks execute only after the process callback-context guard succeeds and with the caller's original IF state restored afterward.
- Non-final descriptor release only drops one descriptor reference. Final release is rejected while operation pins exist; otherwise it reserves CLOSING, invokes `vfs_file_close()` outside the description lock in an interruptible callback window, restores LIVE on provider failure, and releases descriptor/owner references only after provider close succeeds.
- The generic object finalizer only frees the description allocation; it never performs a fallible provider close.

A deterministic boot self-test now verifies duplicate descriptor references, shared offset behavior, callback IF enabled, close rejection while an operation pin is held, provider-close failure preserving the open file and final descriptor, and successful retry. The module is built and linked by `scripts/build.sh`.

### Integration boundary still pending

This is the typed description/lifecycle layer only. The existing `pros_linux_fd_entry` APIs have not yet been taught to identify this subtype or route install/dup/dup2/inherit/acquire/close/CLOEXEC through its descriptor/operation APIs. In particular, FD close must reserve the table entry while the provider callback runs and detach it only after successful close; freeing the description before the FD entry is detached would leave a stale kernel pointer. dup2 needs the same two-phase target reservation. Process exit/reap must also retry these closes outside process IRQ exclusion while pinning process/table storage. Do not claim Linux FD/VFS integration complete yet.

Exact-head validation for commit `eb6669d74b050851303c355e190ee430979ba2ba`: Security architecture checks PASS; warnings-as-errors kernel build PASS; PMM host test PASS; exFAT formatter PASS; ISO QEMU boot-test PASS. Native BIOS QEMU was skipped by changed-path policy. Physical hardware validation remains pending.


## Linux FD table and process teardown integration update

The typed description is now connected to the Linux FD-table API in `kernel/object.c`:

- FD installation reserves an EMPTY table slot before retaining the typed description, then publishes only after the retain succeeds. The RESERVED state is not acquirable or duplicable.
- `pros_linux_fd_acquire_vfs()` validates descriptor-local native rights and OPEN state, then obtains a description operation pin before releasing the namespace lock. The guest receives only an integer FD; no kernel pointer or native object token is exposed.
- dup and inheritance retain the same typed description; dup clears CLOEXEC on the new entry, while inheritance copies descriptor-local flags. All descriptors therefore share the embedded VFS cursor.
- Close keeps a final typed FD entry installed in CLOSING while the provider close runs. A provider failure restores both description and entry to LIVE/OPEN. Successful close detaches the entry and commits the final description release.
- dup2 reserves source and target entries during a fallible final target close. A failed provider close restores both entries without changing the source or target mapping. A successful close publishes the replacement and commits the old description release.
- CLOEXEC and close-all iterate through the same retryable close operation instead of clearing typed entries in bulk.

Process teardown was updated in `kernel/process.c`:

- `process_exit()` commits the stopped process as ZOMBIE under process IRQ exclusion, then releases that exclusion before closing Windows HANDLEs and Linux FDs. If a VFS provider close fails or is busy, the zombie and its FD table remain available; another `process_exit()` call can retry.
- `process_wait()` validates the zombie under IRQ exclusion, drops the exclusion for retryable guest namespace closure, then reacquires it and revalidates the parent/child registry relationship and zombie state before thread/resource reap.
- The resource-release phase sees already-closed guest namespaces; a failed provider close never causes the FD table or process storage to be freed.
- This lifecycle interval relies on the current UP-only execution model and stable registered-zombie ownership. It is **not** an SMP process-lifetime protocol. AP startup, per-CPU state, scheduler/process synchronization, address-space locking, TLB shootdowns, and multi-CPU stress remain separate gates.

The FD integration self-test covers duplicate/inherited shared descriptions, descriptor-local CLOEXEC, 64-bit shared offset, operation-pin close rejection, provider callback IF, provider-close failure/retry preserving the final FD, and dup2 failure atomicity followed by successful replacement.

Exact-head validation for commit `fdc3c7590927f97aea77edd73a99ad1c41ea08a5`:
- Security architecture checks: PASS
- Warnings-as-errors kernel build: PASS
- PMM host reservation test: PASS
- exFAT formatter verification: PASS
- ISO QEMU boot-test: PASS
- Native BIOS QEMU: SKIPPED by changed-path policy (not a PASS)
- Physical hardware validation: pending

This is the current integration checkpoint, not Phase 2 completion. Physical hardware and SMP validation remain outstanding; no merge is performed.


## Guest syscall and path-open integration update

The Linux FD/VFS integration now extends through the guest ABI:

- Added stable syscall numbers for FD_OPEN, FD_CLOSE, FD_DUP, FD_DUP2, FD_READ, FD_WRITE, and FD_SEEK, and included them in the per-process syscall-policy mask.
- FD_OPEN copies a bounded NUL-terminated path from user memory one byte at a time through `copy_from_user`, maps only supported read/write/create/append/CLOEXEC flags, and opens relative to the process's retained root mount using kernel-derived VFS credentials.
- The FD table slot is reserved before VFS path lookup/open. The typed description allocation and first descriptor reference are established before invoking the provider, so a successful open can be published into its reserved slot without a post-open table-exhaustion rollback.
- FD_READ/FD_WRITE validate the complete user buffer range, use a bounded 64 KiB kernel staging buffer, and transfer bytes only through `copy_from_user`/`copy_to_user`. The description is pinned across the operation; descriptor rights are checked before provider I/O.
- FD_SEEK uses an absolute 64-bit position and requires a live VFS-backed descriptor but no read/write data right. FD_CLOSE/FD_DUP/FD_DUP2 preserve the FD-table lifecycle rules already covered by the typed-description integration tests.
- Syscall self-tests now check FD-number conversion bounds and ensure every new FD syscall is denied when its per-process policy bit is clear.

### Process teardown preemption hardening

The process lifecycle is UP-only, but interruptible provider callbacks can permit timer preemption and another thread on the same CPU to run. IRQ exclusion alone is therefore not enough to serialize the unlocked cleanup interval.

- Added a per-process `teardown_busy` token. Both process exit and parent wait claim it under process IRQ exclusion before running provider close with interrupts enabled.
- A second wait/exit/unregister attempt cannot enter while the token is held. On provider-close failure the token is released and the zombie/FD table remains retryable.
- Reap keeps the token through thread/resource cleanup. It is cleared only immediately before final unregister.
- `process_release_resources()` refuses to run a nonempty Linux FD table from a process IRQ critical section. Parent wait verifies both guest tables are empty before calling it under the lifecycle transaction.
- Empty Windows/Linux FD tables are retained until address-space destruction succeeds, so a later teardown failure does not leave a zombie with null namespace-table pointers that cannot be retried.

This token is an UP preemption/serialization mechanism only. It is not a multi-CPU process reference or an SMP registry lock.

Exact-head validation for commit `86a89b7d5087d10356a8f40a5c85fa135e64ee5d`:
- Security architecture checks: PASS
- Warnings-as-errors kernel build: PASS
- PMM host reservation test: PASS
- exFAT formatter verification: PASS
- ISO QEMU boot-test: PASS
- Native BIOS QEMU: SKIPPED by changed-path policy (not a PASS)
- Physical hardware validation: pending

Remaining tests: dedicated guest syscall VFS open/read/write/seek and usercopy/provider-failure tests; broader FD-table exhaustion/allocation/concurrent-preemption failure injection; AP/per-CPU/TLB/scheduler/address-space synchronization; multi-CPU stress; native BIOS validation when selected; and physical hardware validation. Phase 2 is not declared complete.

## Transactional syscall read and provider callback window

The latest runtime changes close a cursor-consistency gap at the syscall boundary:

- Added `vfs_file_read_commit()`. It holds the VFS file operation gate while reading into a kernel buffer and invoking a commit callback. If the callback rejects the bytes, the original 64-bit file position is restored and the reported byte count is cleared.
- Added `pros_linux_vfs_description_read_commit()` as the typed-description wrapper. The description operation pin remains held for the complete VFS operation.
- `FD_READ` now performs `copy_to_user()` inside that commit callback. A guest-memory copy fault therefore does not publish an advanced shared cursor to another duplicated/inherited descriptor.
- VFS read, write, and seek provider calls use the process callback-context guard and a bounded interruptible callback window. The caller's original IF state is restored afterward; no unconditional `sti` is introduced into generic VFS code.
- The VFS 64-bit self-test injects a rejecting commit callback and verifies that the callback is invoked once, the reported byte count is zero, and the original file position is preserved before a subsequent normal read.

This is a transactional cursor/usercopy improvement. It does not replace the outstanding syscall-level guest fixture: the current path-spawn CPL3 fixture executes process lifecycle tests, but does not yet issue the complete FD_OPEN/FD_WRITE/FD_SEEK/FD_READ sequence from guest mode. Provider/usercopy failure injection at the syscall boundary and broader FD-table failure/preemption tests remain required.

### Exact-head validation update

For PR head `fd077263ac2a07b27f9abe7e94751d1f1546ac8f`:

- Security architecture checks: PASS
- Warnings-as-errors kernel build: PASS
- Timer IRQ assembly invariants: PASS
- exFAT formatter verification: PASS
- ISO QEMU boot-test: PASS
- Native BIOS QEMU boot-test: PASS
- ProsenjitFS diagnostic step: SKIPPED by workflow selection (not a failure and not a PASS)
- Physical hardware validation: pending

The PR remains Draft and Unmerged. The result above is CI evidence for this exact commit, not a claim of physical-device validation, SMP readiness, or Phase 2 completion.


## Latest exact-head progress: guest FD I/O and failure-path coverage

PR #766 now carries the guest-facing Linux FD/VFS path through a CPL3 fixture. The writable test file is a separate bounded in-memory VFS vnode; the executable fixture remains read-only. The guest test performs:

- FD_OPEN on the read-only executable, FD_DUP, FD_SEEK, and reads through both descriptors to verify the duplicated descriptor shares the same cursor.
- FD_OPEN on the writable fixture with READ|WRITE, writes the four-byte marker `WXYZ`, seeks to offset zero, and reads it back.
- A missing-path FD_OPEN must fail, and the following valid open must receive FD 0, proving the failed syscall released its reservation.
- An invalid FD_WRITE source range and invalid FD_READ destination range; both must return EFAULT. The valid read after the rejected read confirms the shared cursor was not consumed.
- A deterministic one-shot provider write failure returning EIO. A retry must succeed at offset zero, proving the failed provider operation did not advance the file cursor.
- The child exits with status 37 only after every guest assertion succeeds. The exact-head QEMU log records CPL3 entry and exit status 37.

The typed-description lifecycle self-test in `kernel/linux_vfs_fd.c` additionally covers:

- A failed path open returning its reserved FD slot to EMPTY.
- Descriptor-reference overflow during install returning the reserved slot without leaking a reference.
- Filling all 256 FD slots; further install and dup fail closed.
- Closing the full table restores the source description's descriptor reference count to its original value.
- Existing dup/inheritance shared-description, descriptor-local CLOEXEC, operation-pin, close-failure/retry, and transactional dup2 checks continue to pass.

A subsequent inheritance-failure injection also sets the second source description's descriptor-reference counter to its overflow boundary. Child-table inheritance retains the first description, fails on the second, and must roll back the first retain and leave the child table empty. A heap one-shot failure injection now forces description allocation to fail; the API must return ENOSPC, leave the caller's VFS file open and owned, and allow a later successful create/close. The guest writable fixture also injects provider write and read failures: each syscall must return EIO, and retry must operate at the unchanged shared cursor. Both guest read/write provider callbacks assert IF is enabled, verifying the bounded interruptible callback window. The exact-head boot log confirms the Linux VFS open-file-description self-test and CPL3 guest fixture pass.

Exact-head validation for commit `32bee065e72363f0a8a775211d9bb2519b1ccef7`:

- Security architecture checks: PASS
- Warnings-as-errors kernel build: PASS
- Timer IRQ assembly invariants: PASS
- exFAT formatter verification: PASS
- ISO QEMU boot-test: PASS
- Native BIOS QEMU boot-test: PASS
- Linux VFS open-file-description lifecycle self-test: PASS in boot log
- CPL3 path-spawn fixture: PASS; child exit status 37
- ProsenjitFS diagnostic workflow step: SKIPPED by changed-path policy (not a failure and not a PASS)
- Physical hardware validation: pending

The PR remains Draft/Open/Unmerged. SMP readiness is not claimed: AP startup, per-CPU state, scheduler/process/address-space synchronization, remote TLB shootdowns, and multi-CPU stress testing remain separate architectural gates. Physical hardware validation also remains pending. Phase 2 is not declared complete.


## Follow-up exact-head teardown audit — process-level failure injection remains open

A source cross-check of the current PR head confirms the CPL3 fixture now exercises guest FD_OPEN/FD_DUP/FD_SEEK/FD_READ and FD_OPEN/FD_WRITE/FD_SEEK/FD_READ, including invalid user ranges and deterministic provider read/write EIO retries. The typed-description lifecycle test separately covers final provider-close failure and retry, FD-table exhaustion, reference overflow, allocation failure, and inheritance rollback.

One important coverage gap remains: these are separate layers. The current `process_selftest_run()` exercises process exit/reap using generic guest HANDLE/FD objects, while `pros_linux_vfs_description_selftest()` exercises provider-close failure/retry without routing that failure through `process_exit()` or `process_wait()`. Therefore the combined contract — process becomes a retryable zombie, failed final VFS close leaves its FD table and process storage intact, a later exit/wait retry closes it, and only then does reap release the table/mount exactly once — is not yet demonstrated by one end-to-end test.

The source audit of `process_exit()` and `process_wait()` found the intended UP serialization pattern: set `teardown_busy` under process IRQ exclusion, run close-all after releasing that exclusion, and retain the zombie/table on failure. This is a source-level observation, not a passing failure-injection test. Add a deterministic VFS provider-close failpoint to a process-owned test fixture and exercise both the first failed cleanup and successful retry before declaring process teardown retry coverage complete. Also test failure after Windows namespace cleanup but before Linux namespace cleanup, to prove the partially completed close-all sequence is idempotent. Do not claim SMP safety: process registry/table lifetime still lacks an AP/per-CPU synchronization protocol.

Exact-head CI observed during this audit: Security architecture workflow PASS and Build/boot-test workflow PASS for PR head `e74c2c6717ab1057f26d556734a0dc6dd138e280`. These CI results do not substitute for the missing combined process-level failure-injection test. PR remains Draft/Open/Unmerged; physical hardware validation remains pending.
