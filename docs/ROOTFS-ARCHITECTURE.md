# Root filesystem publication and native mount lifecycle

## Scope

The kernel has a global root publication layer and a storage-level native-root mount lifecycle. The native BIOS path now resolves a supported EDD3 legacy ATA locator to explicit ISA compatibility ports or a live-matched PCI IDE controller/channel/device, probes that exact ATA device, registers its stable block-device object, selects exactly one valid ProsenjitFS partition, mounts it, and publishes the root. The storage mount API itself does not discover a boot device or authenticate it; callers must pass only a device resolved by the firmware-locator matching layer. A BIOS drive number or BED1 EDD record alone is never a block-device identity.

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
- The storage self-test injects a read failure after a unique candidate has been selected, during the actual ProsenjitFS mount. It requires the mount to return an I/O error, verifies that no global root snapshot was published, clears the fault and requires a successful retry.
- A successful mount performs an owned root snapshot and root-directory lookup before returning success.

## Unpublish and teardown

Unpublish first prevents new snapshots by removing the published pointers under the rootfs lock, then enters a draining state for that mount. Existing snapshots remain valid until their references are released. The filesystem may finish unmount only after its own unmount rules permit it; the draining state is cleared only after the mount is inactive, has no root, and its lifecycle state is zero.

A failed or busy unmount is retryable. It must not clear the draining barrier or allow another root to be published prematurely.

## Init-image boundary

The production init loader acquires owned process-root/cwd references, reads `/init` and the fixed-size `/init.manifest`, verifies the image digest and domain-separated Ed25519 signature against the immutable kernel trust store, then consumes a one-shot authorization bound to the exact process and image before ELF loading. The authorization is consumed before CPL3 thread initialization and scheduler publication. Missing or invalid metadata fails closed.

The loader, first-thread publication, and production boot handoff are implemented. Production boot now requires the native ProsenjitFS root, starts only the manifest-authenticated `/init`, pins it to the BSP, places it ahead of ordinary queued work, retires/reaps bootstrap self-test threads, and enters the interruptible scheduler idle loop. A release-specific manifest signed with the owner's matching private key and positive native BIOS/QEMU acceptance are still required before this gate is considered production-validated. The signed release-sequence field is authenticated, but persistent anti-rollback state is not implemented; do not treat the sequence field as rollback protection.

## Process root/cwd ownership foundation

- `process_attach_published_root()` acquires an owned root snapshot, validates the active directory root, and gives the process independent root and cwd vnode references.
- `process_create()` inherits both references from an active parent inside the process-registry publication transaction; partial inheritance rolls back before the child becomes visible.
- A process keeps its root/cwd references while ZOMBIE. The exclusive wait/reap path releases cwd first, then root, before address-space destruction and registry unlink.
- `process_vfs_context_acquire()` returns separately owned root/cwd references for future process-scoped VFS operations. Callers must release both references exactly once.
- `vfs_process_path_lookup()` resolves absolute paths from the process root and relative paths from cwd. It validates that both directories belong to the active mount and that cwd is beneath the process root.
- The process-scoped lookup serializes its parent-chain validation and traversal against namespace mutations; `..` is clamped at the process root, and provider lookup results must identify the current directory as their parent. Provider vnode identity can compare distinct vnode instances for the same live object; ProsenjitFS compares filesystem instance, inode number, and inode generation.
- The kernel now exposes `process_chdir()` for the current process. It resolves the path through the process-root-bounded VFS resolver and commits the new owned cwd only if the process root/cwd snapshot is unchanged.
- The native BIOS production path mounts/publishes the root, attaches the initial process root/cwd, and exercises absolute-root, `..` clamp, and chdir-to-root runtime checks. PR #1007 exposes the process-rooted ABI IDs 9–19 with bounded usercopy, process root/cwd resolution, handle rights, and parent-directory WRITE+EXECUTE authorization for namespace mutations; its exact head `986eccce4911abf3f03f9557bbfbbaa840a923aa` passed Build/Boot run `52949692960` and Security Architecture run `52949692975`. Stacked PR #1013 adds STAT (20) and RENAME (21) with provider-validated metadata/size snapshots, two-parent WRITE+EXECUTE checks, process-root confinement, cwd-ancestor protection and fail-closed directory-cycle checks. STAT/RENAME path buffers are now held in per-thread scratch selected by the thread's reserved kernel-stack slot, not on the 32-KiB kernel stack. The slot is unique for each live thread and remains valid through syscall completion; no heap allocation or cross-thread scratch sharing is introduced. Exact-head QEMU acceptance remains pending.

## Execute authorization and cwd commit

- The process file-open path accepts PROS_VFS_O_EXEC only together with PROS_VFS_O_READ; VFS authorization checks the file's execute bit separately from read permission, then strips O_EXEC before invoking provider open callbacks. Filesystem providers receive only ordinary read/write access flags.
- The signed native-init loader opens /init through the process-root-bounded file API using a non-privileged credential record copied from the kernel-owned fs_uid/fs_gid fields of the validated process. It reads the not-yet-scheduled image with the kernel-only vfs_file_read_as() API, which requires an exact match with the identity already captured in that open handle; ordinary vfs_file_read() continues to require the current process identity. Invalid or mismatched identities fail closed.
- process_chdir() preserves VFS error results such as ENOENT and ENOTDIR, checks execute/search permission on the final directory, and retains namespace admission from path traversal until the process registry commits the new cwd reference. Rename/chmod/unmount therefore cannot invalidate the checked target between lookup and commit.
- VFS and ProsenjitFS self-tests cover execute-without-read rejection, executable/non-executable modes, process-rooted execute-open, final-directory search denial, and namespace mutation rejection while a chdir commit is pending. The native BIOS TEST_BOOT CPL3 fixture separately asserts successful and denied chdir results. Exact source head `d0487fa0402f957a7beaf2daa04f13d878cbda00` passed the required Native BIOS QEMU step in Build/Boot run `52931879061`.
## Concurrency rules

- Publication, snapshot admission, and unpublish serialize through the rootfs publication lock.
- The lock is acquired with local interrupts disabled in kernel builds, and must not be held across blocking I/O, callbacks, or scheduler waits.
- Vnode references are acquired before a snapshot is exposed and released exactly once.
- Mount lifecycle pins are not substitutes for the external storage lifetime of the mount object; callers must keep the mount allocation alive through completion of unmount.
- Process root/cwd references are owned and reaped. The native BIOS production path attaches the initial process after native-root publication.
- The exact-head UEFI SMP 2/4/8-vCPU runtime tests validate AP startup, scheduling, TLB/IPC and process teardown. They do **not** run the persistent native BIOS RootFS I/O fixture on those APs; multi-vCPU lifetime/I/O against an attached persistent native root remains a separate acceptance gate.

## Remaining boot integration

The native BIOS legacy-ATA path now resolves and mounts the root, then attaches the initial process. A complete cross-firmware native root boot still requires:

1. Enumerate supported storage controllers for UEFI/GRUB boots and retain immutable device/port identity. The current EDD3 path is a native BIOS locator; unsupported PCI-native IDE, AHCI and NVMe paths must continue to fail closed.
2. Generate and install the fixed v1 `/init.manifest` for the release's exact `/init` bytes using the owner's matching private key. Kernel verification, immutable key lookup, one-shot authorization, BSP-pinned first CPL3 thread publication, and production scheduler handoff are implemented; a real release manifest and positive signed-init boot acceptance remain required.
3. The v1 user ABI includes CHDIR, FILE_OPEN/READ/WRITE, DIR_OPEN/READ, FILE_SEEK, FILE_TRUNCATE, MKDIR, UNLINK and RMDIR (IDs 9–19). Stacked PR #1013 adds process-rooted STAT and RENAME (IDs 20–21). The native BIOS TEST_BOOT fixture covers file and directory STAT, path/user-buffer errors, file rename/content preservation, cwd-ancestor denial, and directory-cycle rejection; these added calls remain unverified by QEMU until the current exact-head Build/Boot run passes.
4. Native BIOS persistent-root mount, the prior basic CPL3 file/directory ABI, and mount-failure rollback passed on source head `d0487fa0402f957a7beaf2daa04f13d878cbda00`. PR #1007 exact head `986eccce...` has Build/Boot PASS (run `52949692960`) and Security Architecture PASS (run `52949692975`). The STAT/RENAME extension is isolated in stacked PR #1013 and must pass its own exact-head workflows before integration. UEFI native-root discovery, persistent-root SMP/I/O acceptance, owner-signed release init, anti-rollback, and hardware power-loss durability remain separate gates.

No FAT/exFAT boot-root fallback is permitted.


## Process-rooted STAT and RENAME ABI extension

The additive CPL3 syscalls are `STAT (20)` and `RENAME (21)`. Existing syscall numbers are unchanged.

- STAT resolves absolute paths from process_root and relative paths from cwd. Traversal uses the caller's credentials and existing execute/search checks. It snapshots vnode type and size plus owner/group/mode through the provider's serialized metadata callback (or a validated vnode cache when the provider has no callback). The output is a fixed-width structure and the user output range is validated before the operation.
- RENAME resolves both parent directories beneath process_root while holding one namespace transaction gate through the provider callback. Both parents require WRITE+EXECUTE. The process root cannot be moved; a directory containing cwd cannot be moved; a directory cannot be moved beneath itself or a descendant. Unsupported providers fail closed.
- The native BIOS CPL3 fixture checks file and directory STAT results, missing-path and invalid-output failures, successful relative file rename with post-rename content verification, missing-source rejection, and refusal to rename the cwd ancestor.
- This extension adds syscall ABI coverage; it does not change the remaining UEFI storage discovery, owner-signed release manifest, anti-rollback, persistent-root AP I/O, or physical power-loss acceptance gates.


### Kernel-stack bounded syscall paths

STAT and RENAME accept paths up to the VFS path limit, so the two RENAME path copies must not live in the already-bounded 32-KiB supervisor syscall stack. Two 4097-byte buffers are reserved in a static scratch pool indexed by each thread's unique kernel-stack slot. The access helper validates that the thread owns a live stack slot before exposing either buffer. A thread keeps its slot for its lifetime; a different live thread cannot share it, including when work migrates between CPUs. The scratch pool is static storage, not a heap allocation, and is reused only after the prior thread's stack slot is safely released.


RENAME also splits the caller-owned old/new path buffers in place after copying final names into bounded name buffers. It therefore does not allocate a second pair of 4097-byte parent-path arrays inside the VFS call chain. These buffers are no longer needed in full-path form after the split, and remain owned by the calling thread until syscall completion.


The VFS now separates the ordinary provider `get_metadata` callback from `get_metadata_fresh`. Permission checks retain the existing provider one-shot metadata cache under the ProsenjitFS I/O lock; `STAT` selects the fresh callback to reread and validate the current inode and refresh the vnode size. This keeps repeated permission traversal from needlessly adding the 4-KiB inode-read stack frame while preserving fresh STAT results.
