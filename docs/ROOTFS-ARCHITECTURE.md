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
2. Generate and install the fixed v2 192-byte `/init.manifest` for the release's exact `/init` bytes using the owner's matching private key. The v2 signer utility emits the canonical 128-byte prefix and purpose-separated Ed25519 signature. Kernel verification, immutable key lookup, artifact policy, one-shot image-snapshot authorization, BSP-pinned first CPL3 thread publication, and production scheduler handoff are implemented; a real release manifest and positive signed-init boot acceptance remain required.
3. Add user-visible file-open/chdir syscall ABI and safe user-pointer handling; the current process chdir operation is kernel-internal.
4. Validate native BIOS and UEFI boot, failure rollback, storage I/O faults, SMP lifetime races, and multi-vCPU runtime behavior on the final integrated revision.

No FAT/exFAT boot-root fallback is permitted.

## Immutable signed-init trust

The kernel trust store now contains the owner-supplied Ed25519 public key as immutable kernel-owned verification material. The key identifier is the first 16 bytes of SHA-256(raw public key), and the trust entry is restricted to the init-image purpose. No caller, manifest, or filesystem metadata can override the key.

The root volume must contain:
- `/init`: the bounded ELF image (maximum 64 MiB);
- `/init.manifest`: exactly 192 bytes in the fixed v2 format, binding the image size, SHA-256 digest, ABI version, release sequence, key ID, immutable artifact ID, held-capability request, syscall request, and Ed25519 signature.

The manifest signature is domain-separated and covers the canonical first 128 bytes.

The v3 canonical prefix is 128 bytes: bytes 0–91 contain the common header, signer ID and image digest; bytes 92–107 contain a nonzero immutable 16-byte artifact ID; bytes 108–115 contain the requested held-capability mask; bytes 116–123 contain the requested syscall mask; bytes 124–127 are reserved zeroes. Delegable capability and syscall ceilings are derived only from the kernel artifact policy, never from caller-controlled manifest requests. Effective parent authority follows the A-3.1 split: Parent Held = Requested Held ∩ Artifact Held Ceiling ∩ System Held Policy; Parent Delegable = Artifact Delegable Ceiling ∩ System Delegation Policy. Syscall rights are calculated independently using the corresponding syscall ceilings. Child delegable authority starts empty and can only be delegated by the parent within its delegable ceiling. The 64-byte Ed25519 signature occupies bytes 128–191 and covers the purpose-specific domain tag plus the complete 128-byte prefix. Unknown artifact IDs and authority bits are denied by the kernel policy. Missing, malformed, wrong-key, revoked/disabled-key, digest-mismatched, or tampered manifests fail closed; no unsigned initramfs fallback is allowed for the persistent root path.

The offline signing utility is `scripts/create_init_manifest.py`. It accepts the owner's private key only as a local file, validates that its derived public key matches the compiled key ID, signs and locally verifies the manifest, and atomically publishes the 192-byte output. For the v1 root supervisor, the kernel-compiled artifact ID is `50524f53454e4a49544f53494e495401` (`PROSENJITOSINIT\x01`); the manifest generator requires `--artifact-id` and accepts explicit `--held-capabilities` and `--syscalls` request masks. The kernel rejects unknown IDs and requests outside the separate artifact ceilings. The private key must remain on the owner's machine and must never be committed, uploaded, or sent in chat.

The kernel now exposes `pros_init_start()`, which performs manifest-backed admission, consumes a one-shot authorization bound to the exact process, image digest, signer, artifact ID, release sequence, and effective held/delegable authority, creates a privilege-correct CPL3 first-thread frame, and publishes the thread to the scheduler. Failed thread construction/publication must roll back the image and leave no reusable authorization.

**Production boot invocation is implemented; end-to-end positive signed-init QEMU acceptance remains pending.** The production path rejects non-native-root boot, verifies `/init` and its fixed 192-byte manifest, publishes the trusted first CPL3 thread on the BSP ahead of queued bootstrap work, reaps the bootstrap self-test threads after switching to the bootstrap stack, and waits for the timer-driven scheduler to enter `/init`. The AP ONLINE admission path is not yet integrated into this production handoff, so this path currently begins on the BSP only. The current native root production path is BIOS EDD3 legacy ATA only. UEFI/GRUB native controller-to-ProsenjitFS discovery, PCI-native IDE, AHCI and NVMe remain unsupported and must fail closed. A real `/init.manifest` for the actual release image must be generated locally using the matching private key before positive launch validation can pass.


## Firmware-to-kernel verified-boot boundary

The signed init.manifest authenticates only the exact /init image after the kernel has already been loaded and started. It does not authenticate firmware, BIOS Stage-1/Stage-2, a UEFI loader, the kernel image, boot configuration, or the root filesystem itself. A valid /init signature is therefore not proof of firmware-to-kernel Secure Boot.

Current trusted-execution guarantees are limited to the kernel's immutable, purpose-restricted Ed25519 trust entry; exact-byte image digest/signature verification; kernel-owned artifact and authority policy; and one-shot authorization bound to the immutable verified image snapshot and target process. The BIOS EDD3 locator is validated device-selection evidence, not an authenticity proof. The release-sequence policy currently has a kernel-compiled minimum floor only; there is no persistent TPM/firmware-backed anti-rollback counter.

The following Boot Architecture Stage D gates remain NOT IMPLEMENTED: authenticated native UEFI loader and firmware Secure Boot integration; signatures and verification for the bootloader, kernel and every executable boot component before transfer; measured-boot event log/TPM PCR extension and quote validation; persistent rollback state; and a signed recovery image/path. No Secure Boot, measured-boot, or end-to-end firmware-to-kernel trusted-boot claim may be made until those gates have implementation and exact firmware/QEMU plus hardware acceptance. The current native BIOS boot remains a compatibility path with no firmware-authenticated first stage.
