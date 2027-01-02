# ProsenjitOS native package manager

**Status: native package core and kernel-private VFS service are implemented on the Draft integration branch. Package installation remains fail-closed; this is not a completed user-facing package manager.**

## Existing implementation and ownership

| Path | Responsibility |
|---|---|
| `user/pkg/` | Freestanding parser, Ed25519 publisher verification, SHA-256 inventory, immutable versions, mirrored state, journal and recovery |
| `kernel/package_manager.c` | Kernel-private root-owned package service and VFS adapter |
| `kernel/vfs.c` | Existing `vfs_kernel_sync()` durable barrier through provider sync or block-device flush |
| `tools/pxpkg.c` | Linux host CLI/reference filesystem adapter |
| `scripts/pxpkg_build.py` | Ed25519 key generation and signed `.pxapp` builder; can embed an independently signed NATIVE_APP v2 sidecar |
| `tests/pkg_test.c` | Host parser, trust, lifecycle, corruption and fault-injection tests |
| `tests/pkg_durability_test.c` | Host test using real ProsenjitFS, VFS and block layer with a volatile-cache disk model |

The `.pxapp` container and manifest contract is tracked separately in PR #946. That PR's host-only inspector is not the native installer. This package core consumes the same manifest shape and enforces its own kernel-side parser and publisher policy.

## Native store and commit model

The service prepares `/var/lib/prosenjit/packages` on the published ProsenjitFS root and uses root-owned directories. Archive paths are validated and never used as direct VFS paths. The service is kernel-private and uses the already-existing `vfs_kernel_sync()` API; no new sync syscall or VFS sync implementation is added here.

The package core does **not** rely on rename. Immutable version directories are addressed by the full 32-byte manifest SHA-256 digest. Database and pending state use two independent files (`db.0`/`db.1`, `pending.0`/`pending.1`) with sequence numbers and checksums. The transaction writes the older slot, calls `sync`, then mirrors the committed record. Recovery chooses the newest valid generation, rejects equal-generation divergent content, and never treats a no-op sync as durable.

### Kernel-service workspace ownership

The kernel service owns one shared package manager/workspace, including manifest buffers, database snapshots and file scratch storage. Every public service entry point (inspect, install, remove, rollback, verify, entry resolution and native-app snapshot reads) now takes a separate atomic API-admission guard before touching that state. The guard is non-blocking: a concurrent or re-entrant call returns `PROS_PKG_SERVICE_EBUSY`; it does not spin or assume scheduler-aware mutex support. The core filesystem transaction lock remains separate and continues to protect the package transaction contract. The test-boot RootFS selftest checks re-entrant busy rejection. A host pthread stress test now exercises this exact shared gate implementation with 16 threads and 64,000 admission attempts, asserting that the observed critical-section concurrency never exceeds one. This validates the admission primitive under host-thread contention only; it is not an end-to-end multi-vCPU package-operation test, which remains an open acceptance gate.

## Security gates

- The package policy currently contains zero package-purpose trusted keys; unsigned installs are disabled. INIT_IMAGE keys are not reused. Native install/inspect therefore fails closed with a trust error.
- Requested permissions are parsed and recorded but are not granted by this core. A permission broker and explicit service identity/capability checks are required.
- The service API is kernel-private. There is no public userspace package-manager ABI yet.
- General native application launch, exact-byte executable handoff, and DML integration are separate gates; package resolution alone does not make an application runnable.
- Package installation must remain disabled until these gates, native recovery, and end-to-end QEMU acceptance are complete.

## Tests and evidence

Run `make pkg-host-tests`. It executes both:

1. `scripts/test_pkg.sh`: strict freestanding core compilation, host parser/trust/lifecycle/fault-injection tests, host CLI smoke tests and pthread stress of the same package-service admission gate.
2. `scripts/test_pkg_durability.sh`: package operations on the real ProsenjitFS + VFS + block layer, using the volatile-cache RAM disk model and actual flush callback. The separate multi-extent truncate regression is owned by PR #1047 and is not duplicated in this target.

The supplied v4 record originally reported 10,454 crash runs. The checked-in exact-head harness now performs a broader run against the actual ProsenjitFS source, VFS layer and block layer using a deterministic volatile-cache disk model. On exact head `38113321442dbd47986ba569db684c20cbd4c8bc`, package-host CI run [53169922603](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/53169922603) passed:

- Install: 3,774 crash/recovery runs, 0 failures.
- Upgrade: 3,774 runs, 0 failures.
- Rollback: 946 runs, 0 failures.
- Remove: 3,082 runs, 0 failures.
- All four successful operations survived the success-then-power-loss check with the committed state intact.
- A lying/no-op flush is detected: the harness observes that successful operation return does not imply durable state. A failing flush returns an I/O error for install, upgrade, rollback and remove.
- The optional adapter-sync-disabled experiment (install and rollback only) also completed with 0 failures; this tests ProsenjitFS internal ordering only and does not weaken the production VFS sync requirement.

The harness injects selected half-sector and alternating 32-byte stripe tears in addition to lost, whole-sector and older-sector versions. Across the real-flush crash matrix, 4,372 torn-sector variants mounted and passed filesystem/package integrity checks; 62 variants were rejected by ProsenjitFS with `PROSENJITFS_ECORRUPT`. For those rejected cases, the test verifies that the durable-medium checksum is unchanged, the volatile dirty-sector count is unchanged, and no active mount is left behind. The required safety property is therefore **verified recovery to an allowed state or fail-closed rejection without modifying the durable medium**. This is not a guarantee that every torn metadata sector can be reconstructed: some damage leaves the volume unavailable pending external recovery. The test covers selected tear patterns, not every possible byte-level partial write.

Dirty-sector subsets are exhaustive only up to five dirty sectors; larger sets are sampled. The model does not certify physical sector atomicity, controller cache behavior, concurrent package operations, or physical hardware flush guarantees. The QEMU/host model must not be described as physical power-loss certification.

The kernel package service also has a test-boot-only RootFS integration check. Under `PROSENJIT_TEST_BOOT` only, it supplies a deterministic `com.test.*` fixture publisher key (not the `INIT_IMAGE` key), then exercises inspect, install, verify, entry resolution, upgrade, rollback, verify and remove through the kernel-private service on the published native ProsenjitFS RootFS. Build/Boot run [53169922611](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/53169922611) completed successfully and its serial log contains the marker `native package service real-RootFS install/verify/upgrade/rollback/remove passed`. The fixture key is not linked into production builds and does not constitute a production publisher trust anchor.

The package core also has host regressions for full 32-byte digest storage paths, same-sequence divergent slots and sequence-counter overflow. These are corruption/identity hardening checks, not a substitute for the real-filesystem durability suite.

## Remaining completion gates

- The repository's existing Ed25519 public key ID `e2dbb2714f052e6742b8f00f026056e5` is explicitly `INIT_IMAGE`-only. Do not reuse it for package publishers. The production package policy intentionally has zero package-purpose keys and unsigned installs remain disabled. A separately owner-approved PACKAGE-purpose public key, with corresponding private-key custody and tested rotation/revocation policy, is required before production installation can be enabled.
- Define and implement a public, versioned userspace package-manager ABI with a service identity, caller/service authentication, kernel-enforced capability checks, and a permission broker. The current API is kernel-private; requested package permissions are parsed but not granted.
- Integrate verified package-entry resolution with the accepted general native process-spawn/CPL3 startup path and DML registration. Existing loader PR #1039 overlaps atomic execution-state PR #1015 and must be reconciled function-by-function; do not merge or copy its legacy authorization booleans.
- Add exact-kernel multi-vCPU package lifecycle acceptance for install, upgrade, interrupted commit/recovery, rollback, remove and verified launch, including concurrent package operations. The current Build/Boot pass proves general 2-vCPU and 4-vCPU UEFI startup, not a multi-CPU package workload; 8-vCPU and 50/50 repeat gates were skipped on this PR.
- Extend crash coverage for all larger dirty-sector subsets and concurrent transactions. The current selected partial-sector model verifies either valid recovery or fail-closed rejection for its sampled patterns; it does not prove reconstruction from every torn metadata pattern or hardware/controller flush behavior.
- Provision a separately owner-approved PACKAGE-purpose publisher key, with key custody and rotation/revocation policy, before enabling production installs. Keep the existing `INIT_IMAGE` key isolated.

## Bounded I/O and current format boundary

- Installed payload verification uses stable open-file handles and incremental SHA-256 with a fixed 64 KiB buffer; RAM use does not scale with payload size.
- The host builder hashes payloads in 1 MiB chunks and streams payload files directly to the tar writer; the 1 MiB per-file builder cap is removed.
- The kernel 1 MiB per-file and 8 MiB package-image caps are removed. The install API still receives a contiguous mapped archive span; a streaming archive-input API remains a required follow-up.
- `.pxapp` v1 USTAR has an octal member-size field ceiling just under 8 GiB. Larger members require a versioned large-file extension and matching kernel parser; this is a format limit, not a 100 MiB or RAM policy cap.
- Manifest size, file count, dependency count and installed-package count remain explicit metadata/workspace bounds.

- Database checksums detect corruption, not a privileged attacker who can rewrite the protected package root.
- No repository download, automatic repository trust distribution, signed revocation feed or application-data removal is provided.
- Removing an application does not imply that all user application data is deleted.

Keep the integration PR Draft and do not describe the native package manager as complete until every required security, userspace, loader, recovery and QEMU gate has exact-head evidence.