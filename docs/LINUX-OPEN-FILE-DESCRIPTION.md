# Linux VFS Open-File-Description Design

Status: design contract for Phase 2; implementation and runtime validation are pending.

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
