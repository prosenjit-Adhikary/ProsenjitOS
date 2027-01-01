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

## UEFI native RootFS discovery and storage

PR #1046 adds a native PE32+ UEFI application and the first UEFI-to-ProsenjitFS root integration candidate. The implementation is deliberately fail-closed and is not yet accepted until the exact-head OVMF/QEMU root-boot gate passes.

- The EFI application is installed as `EFI/BOOT/BOOTX64.EFI`, reads the kernel image from the EFI System Partition, validates and loads the ELF64 kernel, independently validates the image-declared executable entry, and resolves the private UEFI-to-kernel transition symbol.
- Before `ExitBootServices()`, the loader copies the UEFI Device Path into the bounded Boot Protocol v1 `UEP1` payload, captures ACPI RSDP/GOP metadata, normalizes the firmware memory map, and allocates the retained handoff state. The bounded map-key retry path obtains a fresh map before retrying; no Boot Services are called after a successful exit.
- The kernel retains the copied locator, matches its direct-root PCI IDE BDF against the live PCI inventory, and re-reads vendor/device/class/programming-interface identity from PCI configuration space. It accepts only a unique bus-0 legacy-compatibility IDE controller and an ATAPI Device Path node for a supported primary/secondary master/slave target (LUN 0). An optional Hard Drive media node is accepted, but partition selection remains a separate kernel operation.
- After the device match, native ATA PIO probes the resolved controller/drive. The bounded MBR/GPT selector scans for exactly one valid ProsenjitFS candidate, rejects absent/corrupt/ambiguous candidates and I/O failures, mounts it, and publishes the owned VFS root. FAT32/exFAT are never root candidates or fallback filesystems.
- The OVMF/PIIX compatibility-path fixture uses the firmware-observed `PciRoot(0)/Pci(1,1)/Ata(Primary,Master,0)` topology. Host regression coverage checks exact live-BDF matching and fail-closed rejection of a mismatched BDF.
- The native UEFI OVMF root-boot gate now runs with four virtual CPUs. After the persistent root is published and APs are admitted, one CPU-pinned worker per online AP uses an independent VFS handle to create/update its own `/smp-rootio-NN.bin`, drive ProsenjitFS transaction commits/flushes, and read back four committed rounds. The BSP releases workers only after all APs are concurrently resident and requires every AP's readback result before process teardown. Only transient provider/namespace `EBUSY` admission is retried; storage errors, short I/O, and data mismatches fail. The QEMU gate requires the resulting SMP RootFS I/O marker. This is an acceptance test, not a claim of generic AHCI/NVMe support.

**Supported transport boundary:** this UEFI path currently supports direct PCI IDE in legacy compatibility mode through ATA PIO. SATA/AHCI, NVMe, USB/SCSI, PCI IDE native mode, PCI bridges, nonzero PCI-root UIDs and ambiguous paths remain unsupported and fail closed. The repository does not yet contain native AHCI or NVMe block drivers. GRUB/Multiboot2 boot-device-to-native-root discovery remains a separate integration path.

**Acceptance status:** the exact-head Build/Boot workflow must show the native UEFI loader, kernel PCI IDE match, ATA PIO probe, unique ProsenjitFS partition selection, mount, and root-publication markers on OVMF. A green host test or successful EFI application link alone is not a runtime root-boot pass. The latest source head and exact-head CI state are recorded in PR #1046.

## Remaining boot integration

- Generate and install the fixed v1 `/init.manifest` for the release's exact `/init` bytes using the owner's matching private key. Kernel verification, immutable key lookup, one-shot authorization, BSP-pinned first CPL3 thread publication, and production scheduler handoff are implemented; a real release manifest and positive signed-init boot acceptance remain required.
- Add user-visible file-open/chdir syscall ABI and safe user-pointer handling; the current process chdir operation is kernel-internal.
- Complete exact-head OVMF/QEMU validation of the four-vCPU AP RootFS I/O gate; retain separate failure-rollback, storage-fault, and SMP lifetime-race hardening.

No FAT/exFAT boot-root fallback is permitted.

## Immutable signed-init trust

The kernel trust store now contains the owner-supplied Ed25519 public key as immutable kernel-owned verification material. The key identifier is the first 16 bytes of SHA-256(raw public key), and the trust entry is restricted to the init-image purpose. No caller, manifest, or filesystem metadata can override the key.

The root volume must contain:
- `/init`: the bounded ELF image (maximum 16 MiB);
- `/init.manifest`: exactly 160 bytes in the fixed v1 format, binding the image size, SHA-256 digest, ABI version, monotonic release sequence, key ID, and Ed25519 signature.

The manifest signature is domain-separated and covers the canonical first 96 bytes. Missing, malformed, wrong-key, revoked/disabled-key, digest-mismatched, or tampered manifests fail closed and quarantine/block the candidate; no unsigned initramfs fallback is allowed for the persistent root path.

The offline signing utility is `scripts/create_init_manifest.py`. It accepts the owner's private key only as a local file, validates that its derived public key matches the compiled key ID, signs and locally verifies the manifest, and atomically publishes the 160-byte output. The private key must remain on the owner's machine and must never be committed, uploaded, or sent in chat.

The kernel now exposes `pros_init_start()`, which performs manifest-backed admission, consumes a one-shot authorization bound to the exact process/image/digest, creates a privilege-correct CPL3 first-thread frame, and publishes the thread to the scheduler. Failed thread construction/publication must roll back the image and leave no reusable authorization.

**Production boot invocation is implemented; end-to-end positive signed-init QEMU acceptance remains pending.** The production path rejects non-native-root boot, verifies `/init` and its fixed 160-byte manifest, publishes the trusted first CPL3 thread on the BSP ahead of queued bootstrap work, reaps the bootstrap self-test threads after switching to the bootstrap stack, and waits for the timer-driven scheduler to enter `/init`. The AP ONLINE admission path is not yet integrated into this production handoff, so this path currently begins on the BSP only.

The merged `main` branch's production root handoff remains native BIOS EDD3 legacy ATA. Draft PR #1046 adds a UEFI PE32+ loader and direct PCI IDE compatibility-mode root path, but it is an implementation candidate only until exact-head OVMF/QEMU root-mount acceptance passes and its dependency/review gates are satisfied. That candidate does not add AHCI, SATA, NVMe, USB/SCSI, PCI IDE native-mode or GRUB/Multiboot2 root discovery; unsupported transports remain fail-closed. A real `/init.manifest` for the actual release image must be generated locally using the matching private key before positive signed-init launch validation can pass.
