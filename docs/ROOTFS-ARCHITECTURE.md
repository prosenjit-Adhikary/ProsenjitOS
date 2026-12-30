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
- The kernel now exposes `process_chdir()` for the current process. It resolves the path through the process-root-bounded VFS resolver and commits the new owned cwd only if the process root/cwd snapshot is unchanged.
- The native BIOS production path now mounts/publishes the root, attaches the initial process root/cwd, and exercises absolute-root, `..` clamp, and chdir-to-root runtime checks. No user-visible file-open/chdir syscall or user-pointer ABI is claimed.

## Concurrency rules

- Publication, snapshot admission, and unpublish serialize through the rootfs publication lock.
- The lock is acquired with local interrupts disabled in kernel builds, and must not be held across blocking I/O, callbacks, or scheduler waits.
- Vnode references are acquired before a snapshot is exposed and released exactly once.
- Mount lifecycle pins are not substitutes for the external storage lifetime of the mount object; callers must keep the mount allocation alive through completion of unmount.
- Process root/cwd references are owned and reaped. The native BIOS production path attaches the initial process after native-root publication. This does not change the completed SMP v1 status.

## Remaining boot integration

The native BIOS legacy-ATA path now resolves and mounts the root, then attaches the initial process. A complete cross-firmware native root boot still requires:

1. Enumerate supported storage controllers for UEFI/GRUB boots and retain immutable device/port identity. The current EDD3 path is a native BIOS locator; unsupported PCI-native IDE, AHCI and NVMe paths must continue to fail closed.
2. Provision an immutable executable trust authority, read `/init` and its signature metadata from the published root, verify the image with the existing Ed25519 verifier, and launch only after successful authorization. No production public key has been supplied, so this must remain fail-closed.
3. Add user-visible file-open/chdir syscall ABI and safe user-pointer handling; the current process chdir operation is kernel-internal.
4. Validate native BIOS and UEFI boot, failure rollback, storage I/O faults, SMP lifetime races, and multi-vCPU runtime behavior on the final integrated revision.

No FAT/exFAT boot-root fallback is permitted.

## Immutable signed-init trust

The dormant native `/init` loader now uses the kernel-owned Ed25519 trust anchor supplied in `prosenjitos-init-public.pem`. Only the fixed 32-byte Ed25519 public-key payload is compiled into kernel read-only data. Callers and filesystem metadata cannot replace the key.

The root volume must contain:
- `/init`: the bounded ELF image (maximum 16 MiB);
- `/init.sig`: exactly 64 raw Ed25519 signature bytes over the exact `/init` file bytes.

Missing, malformed, wrong-key, or tampered signatures fail closed before ELF loading. The private signing key remains on the owner's machine; it is never stored in the repository or kernel. Generate `/init.sig` locally with the corresponding Ed25519 private key (OpenSSL supports `pkeyutl -sign -rawin`) and install only the resulting 64-byte signature on the root volume.

This implements the immutable-key verification boundary, not the full production launch path. The native spawn contract still requires a first-user-thread CPL3 frame/publication transaction and an end-to-end scheduler-created user launch test. UEFI/GRUB boot still lacks native controller-to-ProsenjitFS root discovery; the current native root production path is BIOS EDD3 legacy ATA only. Neither limitation may be reported as complete or bypassed with an unsigned initramfs.

