# Native Object and Capability Handle Model

## Authority and scope

This document records the native kernel object/reference/handle contract and owns the Phase 2 native-object lifecycle work. It does not define Windows HANDLE values or Linux file descriptors. Those are separate guest namespaces and must adapt to native kernel objects without exposing native pointers or capability tokens.

The authoritative phase order remains in `COMPATIBILITY-FIRST-IMPLEMENTATION-MODEL.md`.

## Current native implementation

### Object identity and ownership

- `struct pros_object` contains a 16-bit type, a reserved field that must remain zero, a 32-bit reference count, an optional finalizer callback plus opaque owner context, and a monotonic `revoked_rights` mask.
- `object_revoke_rights()` is a kernel-internal object-wide operation: it only adds defined rights to the revoked mask, rejects invalid/unknown bits, and cannot restore authority. All existing handles—including duplicates and transferred handles—observe the same mask. `handle_check()` denies revoked requested rights, and allocation/duplication/transfer cannot mint revoked rights. Closing remains permitted even when every operational right has been revoked.
- `object_init()` establishes the initial owner reference (count 1) only for a defined native object type (PROCESS, THREAD, MEMORY, FILE, DEVICE, SOCKET, or IPC); NONE and unknown/reserved type values are rejected without modifying the object.
- `object_retain()` rejects a dead object, invalid reserved state, and reference-count overflow.
- `object_release()` rejects invalid/double release and changes the type to `PROS_OBJECT_NONE` when the count reaches zero. It detaches the optional finalizer/context under local interrupt exclusion, restores the saved interrupt state, and invokes the finalizer synchronously exactly once.
- `object_init()` creates an object without a finalizer. `object_init_with_finalizer()` opts into owner-provided final reclamation; the callback receives the now-dead object and opaque context and may reclaim the containing allocation. The object layer still does not allocate storage or provide type-specific destructors automatically: each owning subsystem must explicitly supply and test the correct callback.
- Finalizers must be bounded, nonblocking, and must not re-enter object/handle APIs. A finalizer reached through a nested handle-table operation can run while the outer UP interrupt-exclusion region is still active; it must therefore be safe with local interrupts disabled. The callback may free the containing allocation, and no object field is accessed after callback invocation.
- Reference-count and handle-table APIs use local interrupt exclusion so a UP timer interrupt cannot switch to another thread in the middle of a retain/release, lookup, close, duplicate, transfer, or close-all transaction. This is a uniprocessor serialization mechanism only; it is not an SMP lock and no cross-CPU race-freedom is claimed.
- `object_init()`, `object_init_with_finalizer()`, and `handle_table_init()` are initialization-only operations: callers must initialize unpublished storage and must not reinitialize a live object/table.

### Native handle encoding

- A native handle is a canonical 24-bit integer: 8 low bits encode the slot and 16 following bits encode the generation. Bits 24–63 are reserved and must be zero.
- Slot 0 and generation 0 are invalid. The current table has 256 entries, so at most 255 slots are usable.
- Each slot starts at generation 1. Successful close increments its generation. A slot at generation `UINT16_MAX` is permanently retired rather than wrapping and revalidating an old stale token.
- Lookup checks canonical encoding, slot/generation, entry reserved state, object type/liveness, rights mask and requested object type. Invalid or stale values fail closed.
- The per-process native handle table is not a guest ABI and is not a Windows HANDLE table or Linux FD table.

### Rights and transfer

- Rights are independent capability bits: READ, WRITE, EXECUTE, DUPLICATE, TRANSFER and ADMIN.
- A process grant must fit within the process capability policy.
- Duplicate requires DUPLICATE on the source and may only retain a subset of the source rights.
- Revocation is object-wide and monotonic in this milestone, not per-handle: revoking a right removes it from every capability to that object, including already-issued duplicates/transfers. It does not revoke unrelated object instances or provide per-capability descendant tracking.
- Copy/move transfer requires TRANSFER and may only retain a subset of the source rights. Move allocates the target entry before consuming the source so target-table exhaustion cannot destroy the source handle.
- Close-all performs a complete read-only table preflight before dropping any references.
- Process teardown closes its handle table before final process unregister.

## Phase 2 implementation status

### Native typed-object and handle baseline

The source includes typed objects, per-process handle tables, reference accounting, generation-tagged handles, type/rights checks, attenuating duplicate, copy/move transfer, and preflighted close-all. A boot-time `object_selftest()` now exercises:

- canonical-token rejection (including nonzero reserved upper bits) across check, close, duplicate, copy and move;
- object type and rights denial;
- duplicate rights attenuation;
- copy/move transfer and reference-count balance;
- stale-generation rejection after slot reuse;
- corrupted entry/refcount/unknown-type rejection without losing the live handle;
- close-all all-or-nothing preflight;
- generation exhaustion/slot retirement;
- table exhaustion and complete reference restoration, including copy/move transfer failure preserving the source handle;
- dead-object retain/double-release rejection, invalid object-type initialization rejection, and explicit release of the self-test owner's final reference;
- finalizer callback detachment and exactly-once invocation after the final reference, including heap reclamation accounting;
- monotonic object-wide revocation across a source handle, a duplicate, and a cross-table copied handle, including rejection of later duplication/transfer/allocation with revoked rights;
- opt-in finalizer execution only after the last owner/handle reference, with exactly-once invocation, dead-state visibility, and actual reclamation of a heap-backed object allocation (the heap usage counter returns to its pre-allocation value).

The process-manager self-test additionally verifies canonical process handle-type lookup, double-close rejection, rights attenuation, copy-transfer, move-transfer, and balanced reference counts. Process-level handle operations hold local IRQ exclusion across policy checks and the native table operation, so a UP timer switch cannot split the wrapper's authority check from its mutation.

Exact tested source head for the current object-finalizer implementation: `96858c7004db9e95a1075de373c7663880032c04`. Build and boot-test run `47385351007` and Security Architecture run `47385350973` completed successfully on that exact head. The build job log contains the native object/handle lifecycle marker in both ISO QEMU and native BIOS QEMU paths; the process lifecycle marker also passed in both. QEMU's configured timeout exit (124) is expected after the required serial milestones and both boot-test steps concluded success.

The test does not establish SMP race freedom, dynamic object allocation/destruction, process-bound revocation, or guest HANDLE/FD semantics.

### Remaining Phase 2 work

1. Integrate and test the opt-in finalizer with each dynamically owned typed object (PROCESS, THREAD, ADDRESS_SPACE, FILE, DEVICE, SOCKET, IPC), including subsystem-specific teardown ordering and stable backing-storage lifetime. Static/embedded objects must continue to use no-op/no-finalizer ownership unless their storage owner explicitly defines another policy.
2. Define and test object/handle-table synchronization before any SMP or concurrent handle mutation is enabled.
3. Extend revocation beyond the current object-wide monotonic rights mask if future subsystems require per-capability revocation, descendant tracking, or revocation across wrapper objects.
4. Implement a separate per-process Windows HANDLE namespace with documented value layout, type/access mapping, inheritance, duplication, waitability, close and invalid-handle behavior.
5. Implement a separate per-process Linux FD namespace with descriptor flags, close-on-exec, duplication, shared open-file-description semantics where required, and errno behavior.
6. Define process/thread exit, cancellation, inheritance, cross-process transfer, waitability and object teardown end to end.

## Non-goals and safety rules

- Never cast a guest HANDLE or FD into a kernel object pointer.
- Never expose a native object pointer or native capability token to guest applications.
- Never make Windows HANDLE and Linux FD values interchangeable.
- Do not claim revocation if already-issued duplicates/transfers can continue using the old authority.
- Do not claim every object type is automatically reclaimed: only objects initialized with a correct owner-provided finalizer reclaim storage on their final reference; all other objects are merely marked dead.
- Do not claim SMP safety from the current uniprocessor tests.
