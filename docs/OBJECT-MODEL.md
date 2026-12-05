# Native Object and Capability Handle Model

## Authority and scope

This document records the native kernel object/reference/handle contract and owns the Phase 2 native-object lifecycle work. It does not define Windows HANDLE values or Linux file descriptors. Those are separate guest namespaces and must adapt to native kernel objects without exposing native pointers or capability tokens.

The authoritative phase order remains in `COMPATIBILITY-FIRST-IMPLEMENTATION-MODEL.md`. This document also records the initial kernel-side Windows HANDLE and Linux FD table primitives; it does not claim full Win32/POSIX file or wait semantics.

## Current native implementation

### Object identity and ownership

- `struct pros_object` contains a 16-bit type, a 16-bit flags field (currently only `PROS_OBJECT_FLAG_REVOKED` is defined), and a 32-bit reference count. Unknown flag bits fail closed.
- `object_init()` establishes the initial owner reference (count 1).
- `object_retain()` rejects a dead object, invalid reserved state, and reference-count overflow.
- `object_release()` rejects invalid/double release and changes the type to `PROS_OBJECT_NONE` when the count reaches zero.
- `object_release_owner()` permits the owner to relinquish its initial reference only when it is the final reference (count exactly 1). It returns busy without changing state while any handle/reference remains. Process unregister, spawn-abort cleanup, IPC teardown and test fixtures use this checked owner-release path.
- `PROS_OBJECT_FLAG_REVOKED` is an irreversible object-instance-wide revocation flag. Once set, retain/new-handle/lookup/duplicate/transfer operations fail for every existing copy or transfer. Existing handles remain closable, close-all remains valid, and the owner may release storage after all references drain. A new object instance is required to issue fresh authority.
- `process_revoke_handle()` requires both ADMIN in the caller's process policy and ADMIN on the invoking handle; it revokes every handle referring to that object, including copies/transfers in other process tables. For IPC objects it dispatches through `ipc_channel_revoke()` so registered waiters are woken and queued messages are discarded under the channel lock.
- The object layer does not allocate or free containing storage. `object_set_finalizer()` installs one type-specific callback exactly once while the object is live, unrevoked and still has only its unpublished owner reference. When the final reference drops, the object is marked dead and its callback/context are detached under the object lock; the callback runs exactly once after the lock is released, so it may safely acquire other kernel locks or free owner-managed storage. Callers must quiesce raw-pointer users before final release. The callback owns type-specific resource cleanup/reclamation; it must not assume the object remains live or attempt to resurrect it.
- Reference-count and handle-table APIs serialize through one global atomic spinlock while preserving/restoring the caller's interrupt-enable state. This provides cross-CPU mutual exclusion for object/refcount/handle-table mutations and lookups. Internal `_unlocked` helpers are called only while that lock is held; callers must not re-enter public object/handle APIs from those helpers. The lock is not NMI-safe. `object_init()` and `handle_table_init()` also acquire the lock but remain initialization-only: callers must initialize unpublished storage and must not reinitialize a live object/table. This lock does not make the process registry, scheduler, `process_exit()`/`process_wait()`, or thread teardown SMP-safe; those paths still explicitly rely on UP-only IRQ exclusion.
- `object_init()` and `handle_table_init()` are initialization-only operations: callers must initialize unpublished storage and must not reinitialize a live object/table.

### Native handle encoding

- A native handle is a canonical 24-bit integer: 8 low bits encode the slot and 16 following bits encode the generation. Bits 24–63 are reserved and must be zero.
- Slot 0 and generation 0 are invalid. The current table has 256 entries, so at most 255 slots are usable.
- Each slot starts at generation 1. Successful close increments its generation. A slot at generation `UINT16_MAX` is permanently retired rather than wrapping and revalidating an old stale token.
- Lookup checks canonical encoding, slot/generation, entry reserved state, object type/liveness, rights mask and requested object type. Invalid or stale values fail closed.
- The per-process native handle table is not a guest ABI and is not a Windows HANDLE table or Linux FD table.

### Separate guest HANDLE and FD namespaces

- Every initialized process owns separately allocated Windows HANDLE and Linux FD tables. They are distinct from the native capability handle table and contain only kernel-side object references; guest values never encode native pointers or native capability tokens.
- Windows HANDLE values are 64-bit opaque tokens with a 32-bit generation and a bounded slot index. Slot 0, stale generations, reserved token bits, malformed access masks and rights escalation fail closed. The initial table API supports install, acquire, attenuating duplicate, inheritable-handle copy to a child table, close and close-all.
- Windows access masks are mapped to native READ/WRITE/EXECUTE/ADMIN rights at installation and cannot exceed those native rights. The process-object-only `DUP_HANDLE` access right maps to native TRANSFER authority. Same-table duplicate requires native DUPLICATE authority and strips hidden native rights to exactly those implied by the requested guest access. The kernel-internal `pros_win_handle_transfer()` adds cross-table copy/move: it requires TRANSFER on the source handle, rejects access amplification, allocates the target token before consuming the source, advances the source generation on move, and derives target native rights only from the requested Windows access mask (hidden ADMIN/TRANSFER/DUPLICATE rights are not propagated). `process_duplicate_guest_handle()` is the process-authorized adapter: it accepts a target process HANDLE in the caller's own namespace, requires `DUP_HANDLE` access on that process object, rejects self, unregistered or inactive targets, and never accepts a guest PID or raw target pointer. It performs attenuating copy/move into the target process namespace. This is a kernel API, not yet a guest `DuplicateHandle` syscall; waitable-object operations, Win32 LastError mapping and syscall-facing usercopy remain unimplemented.
- Linux FDs are independent small integer slots. Each descriptor holds a reference to a shared native object representing the open-file-description authority. dup shares that object and clears FD_CLOEXEC on the new descriptor; dup2 atomically replaces a target descriptor; FD_CLOEXEC is per descriptor; fork-style inheritance copies the descriptor references and flags. The table does not yet provide a concrete VFS open-file-description wrapper, shared file-position operations, POSIX errno mapping or syscall-facing usercopy.
- process_inherit_guest_namespaces() explicitly copies inheritable Windows HANDLEs and all Linux descriptors into an initialized child process. It is an explicit kernel API; no guest CreateProcess/fork syscall currently invokes it automatically.
- Process exit preflights and drains both guest tables after all process threads are terminated and before returning the zombie state. Parent wait/reap later revalidates empty tables, frees their heap-backed table storage, releases the root mount and destroys the address space. Retryable wait/reap accepts already-freed table pointers.
- Both tables use a shared atomic namespace lock. Object references are retained while a table entry is pinned and released after dropping the namespace lock, so finalizer callbacks cannot recursively deadlock on the namespace lock.
### IPC channel owner lifecycle

- An IPC channel is a typed object with one owner reference plus any handle references.
- A revoked channel rejects all active IPC operations. `ipc_channel_revoke()` wakes registered waiters and discards queued messages under the channel lock; it can be retried by the owner if a waiter cannot be woken. Destroy also completes this drain and returns busy until external handle references are closed. The owner must quiesce resumed raw-pointer callers before reclaiming storage.
- `ipc_channel_destroy()` takes the channel lock, revalidates the object under that lock, and refuses teardown while messages, waiters, or external handle references remain.
- On success it drops the final owner reference and marks the object dead. The owner must also quiesce all raw-pointer callers (including callers that have not yet entered the channel lock); only then may it reclaim the channel's storage.
- Send, receive, wait, waiter validation/cancellation, wake and count operations revalidate channel state after acquiring the channel lock. This closes the UP preemption window between an unlocked validity check and a later mutation.
- Channel validity also checks message-length bounds and the waiter-array/count invariant.

### Rights and transfer

- Rights are independent capability bits: READ, WRITE, EXECUTE, DUPLICATE, TRANSFER and ADMIN.
- A process grant must fit within the process capability policy.
- Duplicate requires DUPLICATE on the source and may only retain a subset of the source rights.
- Copy/move transfer requires TRANSFER and may only retain a subset of the source rights. Move allocates the target entry before consuming the source so target-table exhaustion cannot destroy the source handle.
- Close-all performs a complete read-only table preflight before dropping any references.
- Process teardown closes its handle table before final process unregister.

## Phase 2 implementation status

### Native typed-object and handle baseline

The source includes typed objects, per-process handle tables, reference accounting, generation-tagged handles, type/rights checks, attenuating duplicate, copy/move transfer, and preflighted close-all. Boot-time `object_selftest()` and `ipc_channel_selftest()`, plus the process-manager lifecycle test, exercise:

- canonical-token rejection (including nonzero reserved upper bits) across check, close, duplicate, copy and move;
- object type and rights denial;
- duplicate rights attenuation;
- copy/move transfer and reference-count balance;
- stale-generation rejection after slot reuse;
- corrupted entry/refcount close rejection without losing the live handle;
- close-all all-or-nothing preflight;
- generation exhaustion/slot retirement;
- table exhaustion and complete reference restoration;
- dead-object retain/double-release rejection and explicit release of the self-test owner's final reference.
- refusal to release an owner reference while a handle remains, followed by successful final owner release;
- IPC channel destruction blocked by external handles, queued messages, waiters, and malformed queue/waiter state, then successful teardown and post-destroy operation rejection.
- object-wide revocation invalidating handles across duplicate/copy tables, refusing new retain/allocate/duplicate/transfer, while still allowing close-all and final owner release;
- process ADMIN-gated revocation across copied and moved handles, including denial when the caller's handle lacks ADMIN;
- revoked IPC channel operations denied while teardown flushes queued messages, wakes a registered blocked kernel waiter (verified by its READY state and scheduler dequeue), waits for outstanding handle references to close, and then permits owner release.

The process-manager self-test additionally verifies canonical process handle-type lookup, double-close rejection, rights attenuation, copy-transfer, move-transfer, and balanced reference counts. Process-level handle operations hold local IRQ exclusion across policy checks and the native table operation, so a UP timer switch cannot split the wrapper's authority check from its mutation. The guest Windows HANDLE self-test now also verifies cross-table copy and move, target access attenuation, refusal to amplify access, hidden native-rights stripping, stale source-token rejection after move, and balanced object references. The process-manager self-test additionally verifies process-object `DUP_HANDLE` authorization, target process lookup exclusively through the caller's HANDLE table, denied access amplification, copy and move into the target namespace, source-token invalidation, process-only access-type enforcement, and balanced references after both namespaces close. The generic Windows HANDLE self-test asserts exact native-right attenuation on same-table duplicate.

Exact tested source head: `4883abb1ec09c571ab3a1df2859c6e5976d99d9a`. Build and boot-test #13174 (run `47353203069`) and Security Architecture #12662 (run `47353202894`) completed successfully on that exact head. The build job log contains the native object/handle lifecycle marker in both ISO QEMU and native BIOS QEMU paths; the existing process lifecycle marker also passed in both. QEMU's configured timeout exit (124) is expected after the required serial milestones and both boot-test steps concluded success.

Exact tested source head for the owner-release/IPC teardown milestone: `66e5b9837b3aed7671c4b8f1cfd2fa00a6d8f5c5`. Build and boot-test #13188 (run `47357111881`) and Security Architecture #12676 (run `47357111830`) completed successfully. Both ISO QEMU and native BIOS QEMU logs contain the native object/handle and IPC channel owner-lifecycle success markers. The configured QEMU timeout exit 124 occurs only after the required serial milestones; both boot-test steps concluded success.

The QEMU tests exercise the lock-protected operations and catch recursive-lock regressions (including move-transfer), but the current runner does not exercise two concurrently executing kernel CPUs. Multi-CPU contention testing remains blocked on AP startup/SMP scheduler support. The object layer now provides an exactly-once finalizer callback, but per-type callback adoption, process-registry/thread-teardown SMP safety, and guest HANDLE/FD semantics remain separate work.

### Remaining Phase 2 work

1. Adopt the generic finalizer in each heap-backed object type that owns reclaimable resources; audit callback ordering and raw-pointer quiescence before freeing each type's storage.
2. Add true multi-CPU contention/stress tests for the object/handle spinlock when AP startup and SMP scheduling are available; audit direct object-field readers and all lock-order paths before enabling concurrent process teardown.
3. Extend object-wide revocation with any future fine-grained per-right or selective-handle revocation semantics only when a concrete guest ABI requires them; current object-instance-wide revocation is irreversible and covers existing duplicates/transfers.
4. Complete Windows HANDLE semantics beyond the current kernel table primitives: waitable object types and wait operations, process-handle authorization, guest-facing DuplicateHandle behavior, deterministic Win32 LastError mapping, and syscall/usercopy integration.
5. Complete Linux FD semantics beyond the current descriptor table primitives: a concrete VFS-backed open-file-description object, shared file-position/read/write/seek behavior across dup/inheritance, retry-safe final close, POSIX errno mapping, and syscall/usercopy integration.
6. Integrate process/thread exit, cancellation, inheritance, cross-process transfer, waitability and object teardown end to end, including concurrent/failure-path ownership tests.

## Non-goals and safety rules

- Never cast a guest HANDLE or FD into a kernel object pointer.
- Never expose a native object pointer or native capability token to guest applications.
- Never make Windows HANDLE and Linux FD values interchangeable.
- Do not claim revocation if already-issued duplicates/transfers can continue using the old authority.
- Do not claim object destruction merely because `refcount` reaches zero; the current object layer marks the type dead but does not own storage reclamation.
- Do not claim SMP safety from the current uniprocessor tests.


Exact tested source head for the object/handle SMP serialization milestone: `686c729fa8cdcde051f50b98cd4c9d5ac3b18df9`. The implementation uses a global atomic spinlock across object and handle-table APIs, with non-recursive internal helpers for owner release, allocation, close, close-all, duplicate, copy-transfer and move-transfer. The lock also covers object/table initialization, which remains restricted to unpublished storage. Build and boot-test #13215 (run `47467893844`) and Security Architecture #12703 (run `47467893819`) completed successfully on this exact head. The ISO QEMU and native BIOS QEMU logs both contain the native object/handle lifecycle, object-wide capability revocation, IPC channel owner-lifecycle, revoked IPC teardown, process lifecycle and process capability revocation success markers. QEMU timeout exit 124 occurred after all required serial milestones and was accepted by both boot-test steps. This is not a true concurrent-SMP stress test: AP startup/SMP scheduling and process registry/thread teardown synchronization remain outstanding.

## Generic object finalizer milestone

`struct pros_object` now carries an optional finalizer and opaque context. `object_set_finalizer()` installs it only once, while the object is live, unrevoked and has exactly its unpublished owner reference. The final reference-release path detaches the callback/context and marks the object dead while holding the object/handle spinlock, then invokes the callback after releasing the lock. The same exactly-once path is used by direct release, owner release, handle close, close-all and move-transfer rollback. `object_selftest()` covers duplicate registration rejection, deferred finalization while handle references remain, and exactly-once callback dispatch after close-all drains the final references. The callback mechanism does not itself allocate or free memory; each object type must register an appropriate callback and guarantee raw-pointer callers are quiesced before final release.
