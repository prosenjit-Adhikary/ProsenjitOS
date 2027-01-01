# ProsenjitOS native package manager

**Status: package core imported; native VFS bridge under validation; package installation is still fail-closed.**

## Implemented source

| Path | Role |
|---|---|
| `user/pkg/` | Freestanding C11 archive/manifest parser, publisher verification, immutable version store, journal and rollback core |
| `kernel/package_manager.c` | Kernel-private service and native ProsenjitFS VFS adapter |
| `kernel/include/package_manager.h` | Kernel-only package service API (not a userspace syscall ABI) |
| `tools/pxpkg.c` | Linux host CLI/reference filesystem adapter |
| `scripts/pxpkg_build.py` | Ed25519 key generation and package builder |
| `tests/pkg_test.c`, `scripts/test_pkg.sh` | Host tests, fault injection and CLI smoke coverage |

The kernel build compiles the package core against ProsenjitOS's existing SHA-256 and
Ed25519 verifier. The service initializes after the native root filesystem has been
published and the initial process root has been attached.

## Native VFS store boundary

The kernel service prepares `/var/lib/prosenjit/packages` on the published native
ProsenjitFS root. It enforces root ownership, mode `0700` on the package root, and
uses regular-file VFS handles for package database, journal, manifests and payload.
Archive-controlled paths are never used as direct VFS paths; the adapter accepts
only normalized core-generated paths beneath the fixed package root.

The adapter requires a real durable barrier through the mounted block device's
flush callback. If the filesystem/device cannot flush, package-store initialization
fails closed. The transaction lock uses a non-blocking atomic acquisition so
concurrent kernel operations fail with a busy result instead of racing.

The service profile is deliberately bounded more tightly than the generic package
format: package image at most 8 MiB and individual stored file at most 1 MiB. The
generic parser still validates the wider version-1 profile; the native service
rejects items beyond its bounded memory profile before writing.

## Current security gates — do not bypass

1. **No package-purpose publisher key is provisioned.** The init-image signing key
   is scoped only to INIT_IMAGE and is not reused. The package policy currently has
   zero trusted keys and unsigned development installs disabled. Consequently,
   native install/inspect returns a trust failure.
2. **Atomic replacement is not yet exposed by native VFS.** Package transactions
   require replacing an existing `db` / `pending` file atomically. Current native
   `vfs_kernel_rename` rejects an existing destination with `EEXIST`. Deleting
   the destination before rename is unsafe because a crash between those steps
   can lose the committed database. The adapter therefore does not emulate
   replacement with delete-then-rename. Add a real transactional replace operation
   in ProsenjitFS/VFS before enabling installs or upgrades.
3. **No general userspace file/process package ABI is published.** This is a
   kernel-private service only; ordinary userspace programs cannot invoke install.
4. **Native application launch is a separate gate.** The ELF validator/loader exists,
   but the general process-spawn + first CPL3 thread-entry contract is not yet
   available to package consumers. DML remains a registry, not a launcher.
5. **No permission-broker integration or install/launch QEMU acceptance suite**
   has yet been completed.

Do not provision a publisher key, enable developer mode, or advertise package
installation as operational until gates 1–5 are implemented and tested. In
particular, never substitute a no-op sync or a non-atomic rename.

## Host validation

Run:

```sh
make pkg-host-tests
```

The host suite covers signed package parsing, publisher isolation, manifest/file
digests, transactional install/upgrade/rollback/remove paths, injected I/O failures,
and CLI smoke tests. It does not replace native VFS/QEMU validation.

## Required end-to-end completion gates

- Native VFS atomic replacement with crash-recovery tests for old/new destination states.
- Separate OS-provisioned package publisher trust anchor and revocation policy.
- Public userspace install/query/remove API with service identity and capability checks.
- Exact-byte verified executable handoff to general native process spawn/CPL3 startup.
- Permission broker and DML registration.
- Multi-vCPU QEMU test matrix for install, update, interrupted commit, recovery, rollback,
  launch, process failure and uninstall.
