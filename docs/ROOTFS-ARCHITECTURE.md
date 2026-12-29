# Root filesystem publication and native mount lifecycle

## Scope

The kernel has a global root publication layer and a storage-level native-root mount lifecycle. Given an already authenticated boot block device, the storage layer scans its bounded MBR/GPT partition table, selects exactly one valid ProsenjitFS candidate, mounts it, publishes the live root, and proves that an owned root snapshot can resolve `/`.

This lifecycle still does not discover a boot device or resolve a BIOS EDD/EDD3 locator. The storage mount API does not authenticate the boot device. A caller must pass only the uniquely resolved boot device; a BIOS drive number or EDD record alone is not a block-device identity or authorization token.

## Ownership and lifetime

- The mounted filesystem retains its own root-vnode reference.
- Global publication owns an additional root-vnode reference and records the owning mount.
- Each acquired root snapshot owns a vnode reference and carries a nonzero generation.
- A snapshot must be released exactly once; callers must not copy or reuse an active snapshot token.
- The VFS mount lifecycle pin prevents mount deactivation while a publisher or unpublisher is operating on the mount object.
- Native mount state and the partition-device view use stable kernel-owned storage for the complete mount lifetime.

## Mount and rollback

- The selector scans every partition on the supplied device, accepts only a unique valid ProsenjitFS candidate, and fails closed on I/O errors, corruption, or multiple candidates.
- FAT/exFAT compatibility providers are not considered root candidates.
- Mount and publication are separate steps. If publication fails, the filesystem mount is rolled back; a failed rollback remains explicitly retryable.
- A successful mount performs an owned root snapshot and root-directory lookup before returning success.

## Unpublish and teardown

Unpublish first prevents new snapshots by removing the published pointers under the rootfs lock, then enters a draining state for that mount. Existing snapshots remain valid until their references are released. The filesystem may finish unmount only after its own unmount rules permit it; the draining state is cleared only after the mount is inactive, has no root, and its lifecycle state is zero.

A failed or busy unmount is retryable. It must not clear the draining barrier or allow another root to be published prematurely.

## Init-image boundary

The kernel init-image loader acquires an owned snapshot of the published root, validates that its mount and root vnode are still the active directory root, and holds the snapshot while opening, reading, and admitting `/init`. It releases the snapshot before changing the target process address space.

This is not production init authorization or launch. The immutable signing-key trust authority and signed-image policy remain separate gates. The loader must not be invoked by normal boot until those gates are complete.

## Process root/cwd ownership foundation

- `process_attach_published_root()` acquires an owned root snapshot, validates the active directory root, and gives the process independent root and cwd vnode references.
- `process_create()` inherits both references from an active parent inside the process-registry publication transaction; partial inheritance rolls back before the child becomes visible.
- A process keeps its root/cwd references while ZOMBIE. The exclusive wait/reap path releases cwd first, then root, before address-space destruction and registry unlink.
- `process_vfs_context_acquire()` returns separately owned root/cwd references for future process-scoped VFS operations. Callers must release both references exactly once.
- `vfs_process_path_lookup()` resolves absolute paths from the process root and relative paths from cwd. It validates that both directories belong to the active mount and that cwd is beneath the process root.
- The process-scoped lookup serializes its parent-chain validation and traversal against namespace mutations; `..` is clamped at the process root, and provider lookup results must identify the current directory as their parent.
- This is a VFS API foundation only. No chdir operation, file-open syscall, user-pointer ABI, or process syscall dispatch is added by this change.
- These APIs establish ownership but are not yet invoked by the production boot path; no userspace path/chdir ABI is claimed.

## Concurrency rules

- Publication, snapshot admission, and unpublish serialize through the rootfs publication lock.
- The lock is acquired with local interrupts disabled in kernel builds, and must not be held across blocking I/O, callbacks, or scheduler waits.
- Vnode references are acquired before a snapshot is exposed and released exactly once.
- Mount lifecycle pins are not substitutes for the external storage lifetime of the mount object; callers must keep the mount allocation alive through completion of unmount.
- Process root/cwd references are owned and reaped, but the production boot path must still attach the initial process after native-root publication. This does not change the completed SMP v1 status.

## Remaining boot integration

The following are still required before a complete native root boot can be claimed:

1. Enumerate supported storage controllers and retain immutable device/port identity.
2. Resolve the BIOS EDD/EDD3 locator to exactly one enumerated block device; reject missing, mismatched, or ambiguous matches.
3. Invoke native-root mount only with that resolved device from the real boot path.
4. After publication, call `process_attach_published_root()` for the initial process. Child inheritance and exit/reap release are implemented; process-scoped path/chdir syscall integration remains separate.
5. Provision an immutable executable trust authority, verify the signed `/init` image, and launch it through the authorized initial-process path.
6. Validate native BIOS and UEFI boot, failure rollback, storage I/O faults, SMP lifetime races, and multi-vCPU runtime behavior.

No FAT/exFAT boot-root fallback is permitted.
