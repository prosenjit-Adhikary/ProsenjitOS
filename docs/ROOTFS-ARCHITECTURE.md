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

The production init loader acquires owned process-root/cwd references, reads `/init` and the fixed-size `/init.manifest`, verifies the image digest and domain-separated Ed25519 signature against the immutable kernel trust store, then consumes a one-shot authorization bound to the exact process and image before ELF loading. The authorization is consumed before CPL3 thread initialization and scheduler publication. Missing or invalid metadata fails closed.

The loader, first-thread publication, and production boot handoff are implemented. Production boot now requires the native ProsenjitFS root, starts only the manifest-authenticated `/init`, pins it to the BSP, places it ahead of ordinary queued work, retires/reaps bootstrap self-test threads, and enters the interruptible scheduler idle loop. A release-specific manifest signed with the owner's matching private key and positive native BIOS/QEMU acceptance are still required before this gate is considered production-validated. The signed release-sequence field is authenticated, but persistent anti-rollback state is not implemented; do not treat the sequence field as rollback protection.

## Process root/cwd ownership foundation

- `process_attach_published_root()` acquires an owned root snapshot, validates the active directory root, and gives the process independent root and cwd vnode references.
- `process_create()` inherits both references from an active parent inside the process-registry publication transaction; partial inheritance rolls back before the child becomes visible.
- A process keeps its root/cwd references while ZOMBIE. The exclusive wait/reap path releases cwd first, then root, before address-space destruction and registry unlink.
- `process_vfs_context_acquire()` returns separately owned root/cwd references for future process-scoped VFS operations. Callers must release both references exactly once.
- `vfs_process_path_lookup()` resolves absolute paths from the process root and relative paths from cwd. It validates that both directories belong to the active mount and that cwd is beneath the process root.
- The process-scoped lookup serializes its parent-chain validation and traversal against namespace mutations; `..` is clamped at the process root, and provider lookup results must identify the current directory as their parent.
- The kernel now exposes `process_chdir()` for the current process. It resolves the path through the process-root-bounded VFS resolver and commits the new owned cwd only if the process root/cwd snapshot is unchanged.
- The native BIOS production path mounts/publishes the root, attaches the initial process root/cwd, and exercises absolute-root, `..` clamp, and chdir-to-root runtime checks. The user ABI now exposes CHDIR, FILE_OPEN/READ/WRITE, and DIR_OPEN/READ with bounded usercopy and capability handles; native BIOS CPL3 acceptance is wired into TEST_BOOT and awaits exact-head QEMU CI.

## Concurrency rules

- Publication, snapshot admission, and unpublish serialize through the rootfs publication lock.
- The lock is acquired with local interrupts disabled in kernel builds, and must not be held across blocking I/O, callbacks, or scheduler waits.
- Vnode references are acquired before a snapshot is exposed and released exactly once.
- Mount lifecycle pins are not substitutes for the external storage lifetime of the mount object; callers must keep the mount allocation alive through completion of unmount.
- Process root/cwd references are owned and reaped. The native BIOS production path attaches the initial process after native-root publication. This does not change the completed SMP v1 status.

## Remaining boot integration

The native BIOS legacy-ATA path now resolves and mounts the root, then attaches the initial process. A complete cross-firmware native root boot still requires:

1. Enumerate supported storage controllers for UEFI/GRUB boots and retain immutable device/port identity. The current EDD3 path is a native BIOS locator; unsupported PCI-native IDE, AHCI and NVMe paths must continue to fail closed.
2. Generate and install the fixed v1 `/init.manifest` for the release's exact `/init` bytes using the owner's matching private key. Kernel verification, immutable key lookup, one-shot authorization, BSP-pinned first CPL3 thread publication, and production scheduler handoff are implemented; a real release manifest and positive signed-init boot acceptance remain required.
3. The v1 user-visible CHDIR, FILE_OPEN, FILE_READ, FILE_WRITE, DIR_OPEN, and DIR_READ syscall ABI is implemented with CPL3 checks, bounded user-path copying, process-root/cwd resolution, retained file/directory objects, capability-gated handles, and validated user buffers. FILE_OPEN supports existing regular files, process-root-confined create-on-missing, and provider-aware APPEND; append requires write access. HANDLE_CLOSE retires file and directory handles. File I/O requests larger than 4096 bytes are rejected. The native BIOS TEST_BOOT path seeds a persistent-root fixture and exercises CHDIR, file open/read/write/append/create, directory open/read, handle close, capability denial, invalid flags, and invalid user pointers from the embedded CPL3 test program. ISO/initramfs boots skip this persistent-root-only case. Exact-head native BIOS QEMU CI must pass before runtime validation is claimed.
4. Validate native BIOS and UEFI boot, failure rollback, storage I/O faults, SMP lifetime races, and multi-vCPU runtime behavior on the final integrated revision.

No FAT/exFAT boot-root fallback is permitted.

## User file syscall contract

The v1 syscall numbers are stable in `include/abi/syscall.h`:

| Syscall | Number | Arguments | Result |
| --- | ---: | --- | --- |
| `CHDIR` | 9 | `RDI=path` | 0 on success |
| `FILE_OPEN` | 10 | `RDI=path, RSI=flags` | capability handle |
| `FILE_READ` | 11 | `RDI=handle, RSI=buffer, RDX=count` | bytes read |
| `FILE_WRITE` | 12 | `RDI=handle, RSI=buffer, RDX=count` | bytes written |
| `DIR_OPEN` | 13 | `RDI=path` | directory capability handle |
| `DIR_READ` | 14 | `RDI=handle, RSI=dirent_buffer` | 1 entry, 0 at end |

Open flags are `PROSENJIT_OPEN_READ`, `PROSENJIT_OPEN_WRITE`, `PROSENJIT_OPEN_CREATE`, and `PROSENJIT_OPEN_APPEND`. `CREATE` creates only the final regular-file component beneath the process root when it does not already exist; it never falls back to the mount root. `APPEND` requires `WRITE` and is resolved by the native filesystem against the inode's authoritative EOF under its write transaction. File handles carry only the corresponding read/write capability rights. The existing `HANDLE_CLOSE` syscall closes a file handle; duplicated handles share the same open-file description and the underlying VFS file closes only after the final object reference is released. A provider close failure retains the wrapper and VFS state in a deferred retry queue rather than freeing live provider memory.

Each file I/O syscall is bounded to 4096 bytes. The kernel validates the complete user range and copies through the address-space-aware usercopy helpers; it never passes a user pointer directly to a filesystem provider. File-object operations serialize across the complete syscall copy phase, and FILE_READ restores the open-file offset if copyout fails. Process opens resolve absolute names from the process root and relative names from cwd. Creation resolves the parent through that same process-rooted view and holds the namespace transaction across lookup, create, and open. Directory handles are opened and enumerated through the process-rooted view; each `DIR_READ` returns one fixed-size ABI dirent, with 0 indicating end-of-directory. `O_DIRECTORY` remains unsupported on `FILE_OPEN`; use `DIR_OPEN`.

Directory enumeration uses a fixed ABI record: a 256-byte NUL-terminated name, 32-bit type (`PROSENJIT_DIRENT_FILE` or `PROSENJIT_DIRENT_DIRECTORY`), zero reserved field, and 64-bit size. Directory handles carry read-only capability rights. The kernel serializes reads across user copyout and restores the directory cookie if copying an entry to userspace fails, so a bad user buffer does not silently consume an entry.

## Immutable signed-init trust

The kernel trust store now contains the owner-supplied Ed25519 public key as immutable kernel-owned verification material. The key identifier is the first 16 bytes of SHA-256(raw public key), and the trust entry is restricted to the init-image purpose. No caller, manifest, or filesystem metadata can override the key.

The root volume must contain:
- `/init`: the bounded ELF image (maximum 16 MiB);
- `/init.manifest`: exactly 160 bytes in the fixed v1 format, binding the image size, SHA-256 digest, ABI version, monotonic release sequence, key ID, and Ed25519 signature.

The manifest signature is domain-separated and covers the canonical first 96 bytes. Missing, malformed, wrong-key, revoked/disabled-key, digest-mismatched, or tampered manifests fail closed and quarantine/block the candidate; no unsigned initramfs fallback is allowed for the persistent root path.

The offline signing utility is `scripts/create_init_manifest.py`. It accepts the owner's private key only as a local file, validates that its derived public key matches the compiled key ID, signs and locally verifies the manifest, and atomically publishes the 160-byte output. The private key must remain on the owner's machine and must never be committed, uploaded, or sent in chat.

The kernel now exposes `pros_init_start()`, which performs manifest-backed admission, consumes a one-shot authorization bound to the exact process/image/digest, creates a privilege-correct CPL3 first-thread frame, and publishes the thread to the scheduler. Failed thread construction/publication must roll back the image and leave no reusable authorization.

**Production boot invocation is implemented; end-to-end positive signed-init QEMU acceptance remains pending.** The production path rejects non-native-root boot, verifies `/init` and its fixed 160-byte manifest, publishes the trusted first CPL3 thread on the BSP ahead of queued bootstrap work, reaps the bootstrap self-test threads after switching to the bootstrap stack, and waits for the timer-driven scheduler to enter `/init`. The AP ONLINE admission path is not yet integrated into this production handoff, so this path currently begins on the BSP only. The current native root production path is BIOS EDD3 legacy ATA only. UEFI/GRUB native controller-to-ProsenjitFS discovery, PCI-native IDE, AHCI and NVMe remain unsupported and must fail closed. A real `/init.manifest` for the actual release image must be generated locally using the matching private key before positive launch validation can pass.
