# ProsenjitOS native package manager

**Status: native package core and kernel-private VFS service are implemented on the Draft integration branch. Package installation remains fail-closed; this is not a completed user-facing package manager.**

## Existing implementation and ownership

| Path | Responsibility |
|---|---|
| `user/pkg/` | Freestanding parser, Ed25519 publisher verification, SHA-256 inventory, immutable versions, mirrored state, journal and recovery |
| `kernel/package_manager.c` | Kernel-private root-owned package service and VFS adapter |
| `kernel/vfs.c` | Existing `vfs_kernel_sync()` durable barrier through provider sync or block-device flush |
| `tools/pxpkg.c` | Linux host CLI/reference filesystem adapter |
| `scripts/pxpkg_build.py` | Ed25519 key generation and signed `.pxapp` builder |
| `tests/pkg_test.c` | Host parser, trust, lifecycle, corruption and fault-injection tests |
| `tests/pkg_durability_test.c` | Host test using real ProsenjitFS, VFS and block layer with a volatile-cache disk model |

The `.pxapp` container and manifest contract is tracked separately in PR #946. That PR's host-only inspector is not the native installer. This package core consumes the same manifest shape and enforces its own kernel-side parser and publisher policy.

## Native store and commit model

The service prepares `/var/lib/prosenjit/packages` on the published ProsenjitFS root and uses root-owned directories. Archive paths are validated and never used as direct VFS paths. The service is kernel-private and uses the already-existing `vfs_kernel_sync()` API; no new sync syscall or VFS sync implementation is added here.

The package core does **not** rely on rename. Immutable version directories are addressed by the full 32-byte manifest SHA-256 digest. Database and pending state use two independent files (`db.0`/`db.1`, `pending.0`/`pending.1`) with sequence numbers and checksums. The transaction writes the older slot, calls `sync`, then mirrors the committed record. Recovery chooses the newest valid generation, rejects equal-generation divergent content, and never treats a no-op sync as durable.

## Security gates

- The package policy currently contains zero package-purpose trusted keys; unsigned installs are disabled. INIT_IMAGE keys are not reused. Native install/inspect therefore fails closed with a trust error.
- Requested permissions are parsed and recorded but are not granted by this core. A permission broker and explicit service identity/capability checks are required.
- The service API is kernel-private. There is no public userspace package-manager ABI yet.
- General native application launch, exact-byte executable handoff, and DML integration are separate gates; package resolution alone does not make an application runnable.
- Package installation must remain disabled until these gates, native recovery, and end-to-end QEMU acceptance are complete.

## Tests and evidence

Run `make pkg-host-tests`. It executes both:

1. `scripts/test_pkg.sh`: strict freestanding core compilation, host parser/trust/lifecycle/fault-injection tests and host CLI smoke tests.
2. `scripts/test_pkg_durability.sh`: package operations on the real ProsenjitFS + VFS + block layer, using the volatile-cache RAM disk model and actual flush callback. The separate multi-extent truncate regression is owned by PR #1047 and is not duplicated in this target.

The supplied v4 durability record reports 10,454 crash runs with no failures across install, upgrade, rollback and remove. It also reports that a lying/no-op flush is detected and that a failed flush returns an operation error. The model enumerates all dirty-sector subsets only up to five dirty sectors; larger sets are sampled. It does not prove torn-sector behavior, all larger dirty-set subsets, concurrent package operations or physical hardware/controller flush guarantees. Its optional no-adapter-sync experiment covered install and rollback only; production continues to require the VFS sync barrier.

The package core also has host regressions for full 32-byte digest storage paths, same-sequence divergent slots and sequence-counter overflow. These are corruption/identity hardening checks, not a substitute for the real-filesystem durability suite.

## Remaining completion gates

- Provision a package-purpose trust anchor and a tested key rotation/revocation policy; keep it separate from INIT_IMAGE trust.
- Define and implement the public package-manager API with service identity, capability checks and permission mediation.
- Integrate verified executable resolution with the general process-spawn/CPL3 startup path and DML registration.
- Test install, upgrade, rollback, remove and interrupted recovery on the exact integrated kernel in QEMU with multiple vCPUs.
- Expand crash testing for torn-sector faults, larger dirty sets and concurrent operations; obtain hardware-specific flush evidence separately.
- Run the complete kernel `build.sh`/Build-Boot workflows and inspect exact-head logs. Host-only success must not be reported as kernel/QEMU acceptance.

## Operational limits

- The core bounds packages/files and installed package counts; the native service applies tighter image/file limits than the generic format.
- The complete package image and package workspace are held in memory.
- Database checksums detect corruption, not a privileged attacker who can rewrite the protected package root.
- No repository download, automatic repository trust distribution, signed revocation feed or application-data removal is provided.
- Removing an application does not imply that all user application data is deleted.

Keep the integration PR Draft and do not describe the native package manager as complete until every required security, userspace, loader, recovery and QEMU gate has exact-head evidence.