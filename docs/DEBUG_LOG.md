## 2026-11-14 — Unified OS architecture guide added to documentation handoff

- Added `docs/UNIFIED-OS-ARCHITECTURE.md` as a visual guide to the approved target architecture, with a Mermaid diagram and separate Native, Linux/POSIX, Windows, native-service, microkernel, driver/device, platform, and hardware layers.
- Documented the three distinct application execution flows and clarified that foreign-driver compatibility is a device-only branch, not a mandatory path for ordinary application or service requests.
- Clarified the distinction between user-space process/thread service adapters and kernel process/thread primitives; documented the kernel's authority over address spaces, capabilities, IPC, interrupts, DMA, and device access.
- Added links from `README.md`, `docs/ARCHITECTURE.md`, and this master specification. Added the guide to the required contributor reading order.
- The guide is a target-architecture explanation only. It does not assert that all depicted services, runtime layers, or driver frameworks are implemented, change the Phase 0–10 order, or authorize implementation ahead of dependency gates.
- Documentation-only change. No build, QEMU, hardware, or runtime test is claimed from the documentation edit. Exact-head required CI must run on the final PR head.

## 2026-10-31 — FAT32/exFAT provider PR #356 merged and exact-head verified

- Merged PR [#356](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/356) into `main`.
- Candidate head verified: `097086eb234b73ca71c281cbc63550c5f6a19e3e`; merge commit: `1d90a02391718bddc0e21bea478b8a334de62dc2`.
- Build/boot-test run [#9331](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/41224348895) passed. QEMU serial output includes successful FatFs block adapter, FAT32/exFAT provider mount/I/O/remount, and VFS 64-bit file I/O self-test markers, along with the required native BIOS milestones.
- Security architecture run [#8826](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/41224348832) passed.
- The root-volume metadata handling fix is included in the verified head. The prior FAT32/exFAT provider self-test failure no longer reproduces in this exact-head run.
- Scope limitations remain: USB Mass Storage/controller integration and physical removable-media/safe-removal testing are not included in this PR; exFAT distribution licensing review remains required before shipping. Formatting remains disabled and FAT12/FAT16 remain rejected.
- Verification is CI/QEMU and synthetic fixture evidence; it is not a claim of physical USB hardware validation or release readiness.

## 2026-10-31 — FAT provider flush-failure/unmount retry regression

- Added a deterministic mock-media flush-failure switch to the existing FAT32 provider integration fixture.
- The fixture now forces the device flush callback to fail during provider unmount and requires `PROS_VFS_EIO` while confirming the mount remains active and retains its provider association. It then clears the injected fault and requires a successful unmount retry.
- The failure flag is reset before fixture cleanup, so a failed assertion does not leave cleanup permanently blocked by the injected fault.
- This tests the provider bridge's safety contract: failed sync must abort before VFS teardown/provider release. The new check is source-level only until the exact-head build/boot workflow executes.

## 2026-10-31 — Cross-verification of current FAT provider head

- Reviewed the current PR #356 head `250e0cab69afad189c119f119b99f515ae81feac`, not an older local checkpoint.
- Cross-checked every FatFs API call in `kernel/fatfs_provider.c`: mount/probe, path lookup, directory iteration, create/remove/rename, open/read/write/truncate/close, sync, and unmount are all executed while holding the provider-wide `fatfs_enter()` gate. This is the serialization invariant required by `FF_USE_LFN=1` static LFN/ exFAT directory workspaces.
- Cross-checked VFS close failure semantics: a failed provider close leaves the VFS handle open and retryable; the FatFs provider likewise retains the live FIL in its volume registry until `f_close()` succeeds. This is consistent with the create-close orphan recovery path.
- Revalidated the FAT32 fixture's geometry and FAT16 negative fixture against the upstream FatFs classification path; the test exercises FatFs classification rather than a local handwritten BPB parser.
- Rechecked partition-local disk bounds, in-flight unbind protection, read-only disk admission, file-size ceiling checks, append-at-EOF, file rename, directory-rename rejection, open-FIL sync, and unmount-busy behavior at source level.
- Exact-head workflow state: Build/boot-test run #9307 (`41208400250`) is pending with its build job queued and no steps/logs; Security architecture run #8802 (`41208400262`) is queued with no steps/logs. No compiler, QEMU, self-test, or security-check pass is claimed.
- Remaining: dedicated exFAT synthetic fixture/runtime coverage, real USB Mass Storage transport/controller integration, physical-media and safe-removal/reinsert tests, exFAT redistribution licensing review, then exact-head CI/QEMU/security verification. PR remains Draft and unmerged.

## 2026-10-31 — Provider volume-count configuration consistency

- Removed the duplicated hard-coded provider slot count: `FATFS_VOLUME_MAX` now derives from upstream `FF_VOLUMES`.
- Added a compile-time guard for the numeric FatFs drive-string representation, which supports volume IDs 0–9 only. This prevents a future config change from silently generating invalid drive prefixes or an array/drive-count mismatch.

## 2026-10-31 — Create-close failure recovery and rollback reporting

- Cross-verification of upstream `f_close()` showed that when its internal `f_sync()` fails, FatFs leaves the FIL valid and open. The create callback previously used a stack-local FIL and could lose that live object on close failure.
- Reworked create-time FIL handling to use the provider's heap-backed open-file registry. A failed create-close is retained as an orphaned FIL; a later provider sync retries `f_sync()` and `f_close()`, then removes/frees it only after success. The orphan retains a direct volume pointer and does not depend on a parent vnode that may be released after the failed create callback.
- File and directory vnode-allocation rollback now checks `f_unlink()` results rather than silently discarding cleanup failures.
- This is source-level hardening only; CI/QEMU execution remains blocked by the offline self-hosted runner.

## 2026-10-31 — Exact-head workflow state and final source audit checkpoint

- Latest source-code commit in this checkpoint: `373b0b55253377a9c59216d9d36fb0684ff4d89b`; subsequent commits only updated `docs/DEBUG_LOG.md` and `docs/FILESYSTEM.md`.
- Build/boot-test run #9299 for the source commit is **cancelled**; its job has no steps or downloadable logs, so it provides no build result. Security architecture run #8794 remains **queued** with no executed steps/logs.
- Re-fetched the pinned upstream provenance and PR changed-file list. The upstream FatFs source remains unmodified locally; exFAT patent/distribution review is explicitly pending.
- Source-level cross-check confirms FAT12/FAT16 rejection, FAT32/EXFAT dispatch, 64-bit `FSIZE_t`/`LBA_t` configuration, read-only write admission, tracked open-FIL sync, safe unmount gating, FAT32 size-ceiling checks, file rename, and an explicit unsupported result for directory rename.
- No compile, QEMU, self-test, or physical-media result is claimed. The exact current PR head still needs a successful Build/boot-test and Security architecture run before merge consideration.

## 2026-10-31 — FAT rename and read-only open safety

- Source cross-check of upstream `f_rename()` found it does not enforce the FAT read-only attribute itself. The provider now stats the source before rename and rejects read-only objects.
- Directory rename is explicitly rejected with `PROS_VFS_ENOTSUP` for now: cached VFS directory nodes retain absolute paths, and renaming a directory without updating all descendant node paths would leave stale path references. File rename remains supported and is covered by the synthetic fixture.
- Writable file-open now checks the FAT read-only attribute before calling `f_open()`, returning `PROS_VFS_EPERM` rather than misreporting a read-only denial as no-space.
- These changes are source-level safeguards; no compiler/runtime result is claimed while the self-hosted runner is unavailable.

## 2026-10-31 — Disk-slot rollback and in-flight unbind hardening

- Cross-check found a mount rollback path that ignored a failed `pros_fatfs_disk_unbind()` when the global FatFs API gate could not be acquired. The provider now retains the allocated volume slot if unbind fails instead of recycling a potentially live physical-drive number.
- Extended the disk-adapter self-test to reject a duplicate bind and to simulate an in-flight operation, proving that unbind returns `PROS_FATFS_DISK_EBUSY` until the operation count drains.
- No runner execution is available for these changes; the new checks remain unexecuted source-level tests.

## 2026-10-31 — FAT32 maximum-file-size write boundary

- Cross-check of FatFs FAT32 write semantics found that upstream `f_write()` clips writes at the 32-bit FAT file-size ceiling. Returning a successful short/zero write at the ceiling would hide an invalid request from the VFS caller.
- Added an explicit FAT32 write-range guard for ordinary writes and append writes: reject a request if its resulting file size would exceed `UINT32_MAX`, before calling upstream FatFs. exFAT continues to use 64-bit file sizes.
- Extended the FAT32 synthetic fixture to assert that a one-byte write at offset `0xFFFFFFFF` fails with `PROS_VFS_EOVERFLOW`; existing tests also cover >4-GiB read and truncate rejection.
- Source revision: `79269482e2ba1321c89c7ca84ff31376884aaef9`. The workflow query did not yet return runs for this exact commit; no build/test result is claimed.
- Remaining implementation/verification gates are unchanged: exFAT fixture, USB MSC/controller integration, real-media and safe-removal tests, licensing review, exact-head CI/QEMU/security.

## 2026-10-31 — FAT32 append, rename, and lifecycle fixture cross-check

- Re-fetched the complete synthetic FAT32 mount fixture after the latest source updates and verified that it now covers writable-open EOF reads, FAT32 4-GiB read/truncate rejection, append-at-current-EOF behavior, file rename, directory create/remove/non-empty rejection, read-only remount, and persisted data readback.
- The open-handle sync regression now checks both sides of the contract: `f_sync()`/device flush happens while a FIL is open, and VFS refuses unmount until the handle is closed.
- Exact source revision reviewed: `7ce99660c251ed76e8a3ff56d7df096c7ab86b31`. Build/boot-test run #9290 and Security architecture run #8785 are queued; their jobs have not started and no test logs are available.
- This remains source-level cross-verification only. The synthetic fixture is not a test pass until the exact-head runner executes it. A dedicated exFAT fixture and physical USB/removal support remain incomplete.

## 2026-10-31 — Open-FIL sync and unmount lifetime cross-check
- CI precision: the latest code-bearing provider commit is `6875205364d25e398c1b3cb39be758437c2b6e83`; its Build/QEMU run `41207169570` was cancelled and Security run `41207169556` remained queued. The current PR head `d0789d4ca9341fe793c193bbddefbc12bbc2a536` is documentation-only and did not create a new build run.


- Rechecked the provider's open-file registry: successful `f_open()` publishes each live FIL under the global FatFs gate; successful `f_close()` removes it before freeing the wrapper; volume allocation/release resets the list.
- The provider sync callback now flushes every open FIL with `f_sync()` before issuing the block-device `CTRL_SYNC` barrier. It fails closed on the first file-sync error.
- The provider unmount callback refuses teardown while the live-FIL list is non-empty. The synthetic fixture explicitly requests unmount with a writable handle open, expects `PROS_VFS_EBUSY`, verifies sync caused a device flush, then closes the handle and continues.
- VFS mount teardown source inspection confirms active lookup pins and open vnode references prevent root destruction; the provider bridge preserves the mount on that busy result.
- Exact-head build/boot workflow was observed as cancelled while the self-hosted runner remained unavailable; security workflow remained queued. No CI or runtime success is claimed.

## 2026-10-31 — FAT32 boundary and sync regression coverage

- Extended the FAT32 synthetic VFS fixture to verify that reading beyond EOF returns zero bytes without extending the file, and that offsets above the FAT32 4-GiB limit are rejected with `PROS_VFS_EOVERFLOW`.
- Rechecked the VFS file-read contract: zero-length reads are handled by the VFS wrapper as a successful no-op; the provider does not call FatFs with a null buffer for a zero-length read.
- Rechecked upstream `FSIZE_t` and `LBA_t` declarations: with the selected `FF_FS_EXFAT=1` and `FF_LBA64=1` configuration both are 64-bit. Provider callbacks separately enforce FAT32's 32-bit file-size limit.
- Rechecked FatFs `f_sync()` and `f_close()`: a close that fails during sync leaves the FIL valid for retry; successful close invalidates the FIL and removes its tracked handle.
- Latest code revision reviewed: `57060385861aa33538bac3b12b9f6076573cd650`. Exact-head Build/boot-test run #9287 and Security architecture run #8782 are queued with their jobs still queued; no build or test steps/logs exist yet.
- No CI result is claimed. The PR remains Draft. Outstanding: dedicated exFAT fixture, USB Mass Storage/controller integration, physical-media and safe-removal tests, licensing review, and exact-head CI/QEMU/security completion.

## 2026-10-31 — FatFs open-handle sync and lifecycle cross-check

- Cross-checked the provider sync contract against `pros_vfs_provider_unmount_device()`: sync runs before VFS draining, and unmount must remain busy while an open handle retains the root vnode.
- Found that a block-device flush alone did not explicitly synchronize modified FatFs `FIL` metadata. Added a per-volume open-`FIL` list; successful opens publish it under the FatFs API gate, closes remove it under the same gate, and provider sync calls upstream `f_sync()` for every live handle before the final `CTRL_SYNC` barrier.
- Added a fixture assertion that provider unmount returns `PROS_VFS_EBUSY` while a file handle is open and that the sync path increments the mock media flush count before returning busy.
- Added a defensive unmount check that rejects teardown if the volume still has open handles or its mount/slot association is stale.
- Re-fetched the changed provider source and checked the upstream FatFs `f_sync()`/`f_close()` behavior. Source inspection only; no compiler or runtime test was executed.
- Current branch head: `e43e484b52b92f0c830f9834f274a4d0084babbd`. No workflow run is currently associated with this exact head in the workflow-run query; earlier queued runs belong to older SHAs and are not evidence for this head.
- Remaining major gaps: dedicated synthetic exFAT image/operations fixture, physical USB Mass Storage transport/controller and device registration, real pendrive/external-disk tests, safe media-removal/reinsert handling, exFAT redistribution licensing review, and exact-head CI/QEMU/security verification.

## 2026-10-31 — EOF size refresh and append regression coverage

- On an EOF read, the provider now refreshes the vnode's cached size from the live FatFs file object before returning zero bytes; this prevents stale vnode size after another handle changes the file.
- Extended the synthetic FAT32 integration fixture to reopen a truncated file with `O_APPEND`, deliberately seek the handle to offset zero, append the remaining payload, and verify the authoritative file size and persisted full contents after read-only remount.
- These are source-level changes and fixture additions only. Build/boot/security workflows have not yet executed because the self-hosted runner is offline.

## 2026-10-31 — FAT32 4 GiB and read-past-EOF cross-verification

- Cross-checked the provider's 64-bit callbacks against the exact pinned FatFs R0.16 source, including `f_lseek()`, `f_read()`, `f_write()`, and the `FSIZE_t` configuration.
- Found that FatFs silently clips non-exFAT seeks at the 4 GiB boundary. Added provider-side `PROS_VFS_EOVERFLOW` guards for FAT32 read/write offsets and truncate sizes rather than allowing a redirected operation.
- Added synthetic FAT32 regression coverage for >4 GiB read offsets and truncate requests.
- Found that upstream `f_lseek()` can allocate/extend a writable file when seeking beyond EOF. The provider now returns EOF before calling `f_lseek()` when a read offset is at or beyond the open file's current size. Added a regression check that a read beyond EOF on a writable empty file leaves its vnode size unchanged.
- Rechecked the provider's read-only remount, FAT16 classification fixture, directory creation/non-empty rmdir fixture, disk adapter bounds and cleanup, and VFS mount drain behavior by source inspection.
- These changes are committed to the feature branch, but the self-hosted runner is offline; no compiler, QEMU, or runtime pass is claimed. Exact-head build/boot and security workflows remain queued.
- Remaining engineering gaps include a dedicated exFAT integration fixture, USB Mass Storage host/controller integration, physical media/removal tests, and exFAT redistribution licensing review.

## 2026-10-31 — FAT directory semantics and kernel-stack footprint

- Added synthetic FAT32 coverage for directory creation, child-file creation, rejection of non-empty directory removal as `PROS_VFS_ENOTEMPTY`, and successful child removal followed by directory removal.
- FAT read-only attributes are now explicitly enforced for unlink/rmdir; non-empty-directory and read-only-attribute failures map to distinct VFS errors.
- Switched FatFs long-filename workspaces from per-call stack allocation (`FF_USE_LFN=2`) to static workspaces (`FF_USE_LFN=1`). This is safe only because every provider FatFs API transaction is serialized by the global `fatfs_enter()` gate; the disk self-test does not call FatFs path APIs.
- Hardened the disk-adapter self-test cleanup so failure paths attempt to release its temporary physical-drive slot instead of contaminating later tests.
- Exact-head CI is still queued on the self-hosted runner. None of the new source/test changes has been compiled or executed in this offline window.

## 2026-10-31 — FAT16 rejection and append-boundary regression coverage

- Added a synthetic, structurally plausible FAT16 geometry to the provider probe self-test. It must be rejected by the provider after upstream FatFs classification; no local FAT BPB parser was introduced.
- Extended the mock media read map for the FAT16 fixture's FAT copy.
- Hardened append writes against EOF-plus-length overflow while holding the FatFs API gate; zero-length reads now follow the VFS zero-length buffer contract.
- Runtime/build status remains pending because the local runner is offline. These are source changes and test additions, not verified test results.

## 2026-10-31 — FAT32/exFAT provider source hardening (runner offline)

- Continued source-level implementation on PR #356 while the self-hosted runner was offline; no compiler, QEMU, or CI pass is claimed.
- Hardened the FatFs VFS file callbacks: read/write/truncate now independently enforce the open-handle access mode, read/write offsets reject 64-bit addition overflow, and open rejects invalid access/flag combinations.
- Extended the synthetic FAT32 provider fixture to assert that a read-only remount rejects a write-open with `PROS_VFS_EPERM` before allowing persisted data to be read.
- Reconciled the filesystem status document: the FAT32 provider and synthetic fixture exist, while exFAT runtime fixture/verification and physical USB Mass Storage/media-removal integration remain outstanding.
- The implementation continues to use pinned upstream ChaN FatFs R0.16; no handwritten FAT32/exFAT parser or formatter was added.
- **Pending:** exact-head build/QEMU/security workflows, a dedicated synthetic exFAT fixture, USB Mass Storage/controller integration, physical media tests, safe-removal/reinsert lifecycle, and exFAT redistribution licensing review.

## 2026-10-25 — Owner confirmed filesystem architecture

- Owner confirmed that native ProsenjitFS is the only filesystem implementation intended to live in the kernel core.
- FAT32, exFAT, NTFS and future formats will be separate filesystem drivers/providers exposed through the common VFS interface, following the general multi-filesystem model used by mainstream operating systems.
- The earlier EXT4 boot + read/write proposal is not the selected first-release baseline and is not a kernel-core requirement. EXT4 may be considered later as an optional compatibility provider if explicitly prioritized.
- Provider execution model (loadable kernel module versus isolated userspace service) remains a separate technical decision; do not claim userspace isolation unless implemented and tested.
- Canonical updated plan: [docs/FILESYSTEM.md](FILESYSTEM.md). Roadmap updated to match.

## 2026-10-25 — Filesystem plan reconciliation audit

- Consolidated the former filesystem integration, NTFS status, encryption design, and permissions/encryption documents into `docs/FILESYSTEM.md`; their old paths are now navigation stubs to prevent parallel status sources.
- Audited the current source/build tree against those documents. `kernel/vfs_provider.c` and `include/vfs_provider.h` are only early registry scaffolding (probe/mount/unmount); `kernel/vfs.c` currently recognizes only native ProsenjitFS. A complete userspace provider process/IPC and compatibility provider operation path are not evidenced.
- The former NTFS write-status claims do not match the current branch source/build tree: no NTFS implementation source, filesystem enum, or NTFS object is present. NTFS, FAT32 and exFAT must remain planned, not advertised as supported.
- ATA PIO + MBR/partition + ProsenjitFS QEMU persistence does not prove USB mass-storage discovery or physical removable-media support.
- Permission enforcement and denial-without-mutation tests remain explicit release gates. Encryption remains deferred until its full reviewed design, key management, authenticated I/O, journal/recovery integration, and exact-head tests are complete.
- Initially identified a conflict between earlier EXT4 boot + read/write planning and the current ProsenjitFS implementation; the owner subsequently resolved it. EXT4 is not the first-release baseline and is not to be added to the native kernel core.
- This was a documentation/source-tree audit only. No kernel code changed and no filesystem runtime tests were run. An empty commit-status response is not a CI pass.

Authoritative plan/status and preserved historical notes: [docs/FILESYSTEM.md](FILESYSTEM.md).

## 2026-10-25 — ProsenjitFS Part 2 verification summary

- Verified source head: `70ed44cd45987682ac50f9fbfd1b82a510e25033`; PR #249 remains open and unmerged.
- **PASS:** [Build/boot-test #8548](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40165283756) and [Security architecture #8084](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40165283791) on that exact source head.
- The build log contains ProsenjitFS format/mount/allocation/journal/recovery success markers in both ISO and native BIOS runs, plus LBA-boundary and ATA PIO → MBR → ProsenjitFS persistent-mount success markers.
- Source changes: checksum-valid inode admission, directory-index owner identity, and child-reference validation in path lookup and readdir. Corruption fixtures restore original metadata and finish with integrity checks.
- The v1 disk format is unchanged. Broader P2/P3/P4 fault-injection and corruption families remain incomplete; no physical-device durability or general concurrency claim.
# ProsenjitOS Debug Log

## 2026-10-04 — CPL3 syscall/IPC test fix

- Diagnosed the CPL3 user-mode syscall test stopping after the expected DUP-denial checks.
- Root cause: `kernel/kernel.c` created `user_test_handle` from a `PROS_OBJECT_FILE` object with READ/DUPLICATE/TRANSFER rights, while the CPL3 test subsequently used that handle for IPC SEND/RECEIVE.
- IPC SEND requires an IPC object and WRITE capability; IPC RECEIVE requires an IPC object and READ capability.
- Fixed the CPL3 test setup to initialize a `struct pros_ipc_channel` and grant its embedded object with READ, WRITE, DUPLICATE, and TRANSFER rights.
- Local QEMU verification passed through the complete CPL3 test:
  - CPL3 entry
  - syscall ABI/version checks
  - capability DUP negative/positive checks
  - IPC SEND
  - IPC RECEIVE
  - duplicated/original handle close
  - stale-handle rejection
  - final CPL3 completion
- Verified boot output ended with: `ProsenjitOS: CPL3 user-mode and IPC syscall test passed`.

## 2026-10-07 — Build blocker: network self-test receive buffer

### Diagnosis

After removing the committed duplicate implementation in `kernel/thread.c`, the clean build reached `kernel/network.c` and failed under `-Werror=array-bounds`.

The network self-test declared `payload[1]` but later intentionally received a two-byte segment and checked `payload[1]`. The receive call correctly used `sizeof(rxdata)` for the two-byte case, so the test buffer itself was undersized.

### Fix

Changed the self-test buffer from one byte to two bytes while preserving the existing one-byte send test and the two-byte receive regression.

Synced in commit `71dcd08` (`fix: size network selftest receive buffer`).

### Status

The source-level build blocker is fixed. Clean build and QEMU verification are still required; ProsenjitFS remains the next runtime target.

## 2026-10-07 — Link-stage regressions after thread duplicate cleanup

### Diagnosis

The clean build passed compilation after the network self-test fix but failed at link time with missing scheduler symbols: `thread_has_runnable`, `thread_wake`, `thread_block`, `thread_runnable_count`, `thread_blocked_count`, and `thread_dead_count`. GitHub history confirmed these APIs were part of the thread subsystem before the malformed duplicate cleanup; the cleanup removed the duplicate block that was accidentally carrying these implementations.

A separate link failure showed unresolved `strcmp` references from `kernel/service_manager.c` and `kernel/vfs_provider.c`. The repository's kernel code uses compiler builtins for string comparison because no libc `strcmp` implementation is linked into the kernel.

### Fix

Restored the missing thread block/wake/scheduler-observability APIs into the authoritative `kernel/thread.c`, preserving the newer scheduler and process-termination implementation. Replaced kernel `strcmp` calls with `__builtin_strcmp` in service manager and VFS provider.

Synced commits:
- `30662b2` — restore thread scheduler APIs
- `78c042a` — use builtin string comparison in service manager
- `4347b6e` — use builtin string comparison in VFS provider

### Status

These are build/link blockers only; clean build and QEMU runtime verification remain required. No ProsenjitFS source was changed in this step.

## 2026-10-07 — Link-stage correction: freestanding kernel cannot rely on builtin strcmp lowering

### Diagnosis

The previous `__builtin_strcmp` replacement did not remove the linker dependency: with the kernel's freestanding `-fno-builtin` build configuration, GCC still emitted calls to the external `strcmp` symbol for these non-constant comparisons. The clean build therefore continued to fail in `service_manager.o` and `vfs_provider.o` with undefined `strcmp` references.

### Fix

Replaced the remaining `__builtin_strcmp` uses with small local byte-wise equality helpers in `kernel/service_manager.c` and `kernel/vfs_provider.c`. These helpers perform the required equality checks without introducing any libc dependency.

Synced commits:
- d8e5e6c — avoid libc strcmp in service manager
- 25889a8 — avoid libc strcmp in VFS provider

### Status

This correction specifically addresses the observed link failure. A clean build must be rerun before any runtime or ProsenjitFS diagnosis continues.


## 2026-10-07 — VFS provider registry audit completed

### Diagnosis

The current provider registry now uses an internal byte-wise name comparator, but its self-test still exercised only a narrow mutation path and could return success without testing the full registry. It did not prove malformed operation-table rejection, registry-full behavior, repeated registration/unregistration, or preservation of the exact live provider set.

### Fix

Expanded \`kernel/vfs_provider.c\` self-testing without changing the provider ABI or unregister semantics. The test now snapshots live providers, validates malformed ABI/name/flags/operation-table inputs, generates collision-safe test names, fills every available registry slot, verifies ENOSPC at capacity, checks duplicate and unknown unregister rejection, performs repeated register/unregister cycles, verifies lookup after add/remove, restores all test providers in reverse order, and confirms the exact pre-test provider pointers remain unchanged. Callback argument validation is also exercised directly.

The current provider ABI still has no active-mount reference counter, so active-mount lifetime/unregister exclusion remains explicitly unverified rather than being falsely claimed as complete.

### Status

Implementation synced in the current branch. Build and boot execution are still environment-blocked: the latest GitHub Actions build run for HEAD \`56f01f0\` failed before runner allocation (runner_id=0, no runner name, zero steps). The local Debian repository is not mounted in this execution environment, so no compile/QEMU result is being fabricated.


## 2026-10-07 — VFS registry full-state edge-case correction

### Diagnosis

The first expanded registry self-test draft still assumed at least one temporary test provider existed. That was unsafe when the live registry was already full with real providers: it could index an uninitialized test slot and it could not perform repeated temporary cycles without removing a real provider.

### Fix

Adjusted the self-test to use a copied live provider for duplicate-name rejection when the registry is full, use a valid-but-unregistered synthetic provider for unknown-unregister rejection, generate a non-colliding valid overflow name, and run repeated temporary registration/unregistration cycles only when the self-test actually owns a temporary slot. No real provider is removed or reordered.

Synced in commit \`7d7566a\` (\`test: cover full VFS registry state\`).

### Status

The source-level full/partial registry paths are now covered by the self-test design. Compilation and QEMU execution remain blocked by the current environment: GitHub-hosted Actions for the repository repeatedly fail before runner allocation with \`runner_id=0\`, empty runner name, and zero executed steps. The local Debian clone is not mounted in this execution environment.


## 2026-10-07 — VFS registry overflow-name collision correction

### Diagnosis

The full-registry test needed an overflow provider name that was valid and not already registered. The prior draft searched for an unused name after the registry had been filled, which is impossible when the registry is full and could turn a correct ENOSPC check into a false self-test failure.

### Fix

Reserve/select the overflow test name before the capacity check, using a separate generated name family that cannot collide with the normal self-test names. The full registry now tests a genuinely new valid provider and expects ENOSPC without modifying registry contents.

Synced in commit 33231f3 (test: preserve non-colliding VFS overflow case).

### Status

VFS provider registry source audit is complete at the current achievable level. The remaining provider-lifetime gap is architectural: the ABI has no mounted-provider reference ownership. Build/QEMU verification remains environment-blocked because GitHub-hosted jobs continue to fail before runner allocation (runner_id=0, empty runner name, zero steps), and the local Debian clone is unavailable in this execution environment.


## 2026-10-07 — VFS full-registry overflow self-test correction

### Root cause
The overflow-provider test name was being selected after the registry had been filled. At full capacity, every candidate name was necessarily already present, so the test could reject its own ENOSPC scenario before exercising ENOSPC.

### Fix
A separate overflow-name namespace is now selected and reserved before filling the registry. The selected valid, non-colliding name is then used for the final full-registry registration attempt, which must return ENOSPC without mutating the registry.

### Verification status
Source audit completed. Runtime build/QEMU verification remains blocked by the repository Actions runner: the latest jobs terminate with runner_id=0, empty runner_name, and zero steps. No runtime pass is claimed.

Commit: 9a50ea0 (fix: reserve VFS registry overflow name before fill).


## 2026-10-07 — VFS root ownership hardening

### Root cause
vfs_mount_set_root() could replace an already-installed mount root. The previous root reference was not released, violating the invariant that a mount owns exactly one root reference and potentially leaking a live root/vnode chain.

### Fix
vfs_mount_set_root() now rejects root replacement with PROS_VFS_EBUSY. A root can therefore be installed once and must be released by mount deactivation before another root can be attached.

### Verification status
Source-level ownership invariant verified. Runtime build/QEMU verification remains blocked by GitHub runner allocation: latest build job has runner_id=0, empty runner_name, and zero executed steps.

Commit: c89ab51 (fix: reject VFS root replacement on live mount).


## 2026-10-07 — VFS mount reinitialization hardening

### Root cause
vfs_mount_init() could overwrite an existing mount object's fields without requiring the caller to deactivate the previous mount first. If the mount was active or still held a root, this could discard ownership state and bypass the normal unmount lifetime checks.

### Fix
vfs_mount_init() now returns PROS_VFS_EBUSY when the mount is active or still owns a root vnode. Reinitialization therefore requires the existing mount lifetime to be closed cleanly first.

Commit: 7913dda (fix: reject live VFS mount reinitialization).


## 2026-10-07 — ProsenjitFS zero-length I/O contract enforcement

### Root cause
The VFS contract treats zero-length reads and writes as successful no-ops that do not require a data buffer. ProsenjitFS still rejected a null buffer before checking length == 0, so the backend violated the VFS contract despite the existing zero-length self-test only exercising a non-null argument.

### Fix
Adjusted `pfs_file_read()` and `pfs_file_write_unserialized()` so a null buffer is rejected only for non-zero I/O. Zero-length operations now reach the existing successful no-op path.

### Verification status
Source-level contract audit completed. Runtime build/QEMU verification remains environment-blocked until a GitHub Actions runner is allocated; no runtime pass is claimed.


## 2026-10-07 — VFS partition-mount failure atomicity

### Root cause
`vfs_mount_partition()` initialized and mutated the partition view before validating the mount type and existing mount lifetime. A rejected call (unknown filesystem type or a live mount) could therefore modify the supplied partition view even though the VFS mount operation failed.

### Fix
Moved the mount-state/type validation ahead of `partition_device_init()`. Rejected calls now fail without mutating the partition view; successful calls retain the existing partition initialization and mount setup path.

### Verification status
Source-level failure-atomicity audit completed for this path. Runtime build/QEMU verification remains environment-blocked until a GitHub Actions runner is allocated; no runtime pass is claimed.


## 2026-10-07 — ProsenjitFS stale directory mutation hardening

### Root cause
After inode-generation tracking was added for stale vnode protection, `pfs_vnode_create()` and `pfs_vnode_rmdir()` still read their parent inode directly by inode number. A retained directory vnode whose inode had been freed and reused could therefore pass into a mutation callback and operate on the replacement inode instead of being rejected as stale.

### Fix
Both directory mutation callbacks now validate the vnode's captured inode generation through `pfs_vnode_validate_inode()` before reading or modifying directory state. Stale/free/reused directory handles therefore fail closed with the established stale-handle mapping.

### Verification status
Source-level stale-vnode audit completed for create, mkdir, rmdir, unlink, rename, lookup, and readdir paths. Runtime build/QEMU verification remains environment-blocked until a GitHub Actions runner is allocated; no runtime pass is claimed.


## 2026-10-07 — ProsenjitFS readdir stale-vnode hardening

### Root cause
`pfs_vnode_readdir()` validated the directory vnode at entry, but later re-read the directory inode directly by inode number. That second read bypassed generation validation and could observe an inode replacement if the retained vnode became stale during the operation.

### Fix
The readdir directory-inode read now uses `pfs_vnode_validate_inode()`, keeping the operation on the vnode's captured generation rather than accepting a reused inode number.

### Verification status
Source-level stale-vnode audit completed for directory traversal and mutation callbacks. Runtime build/QEMU verification remains environment-blocked until a GitHub Actions runner is allocated; no runtime pass is claimed.

## 2026-10-15 — Self-hosted CI recovered; build and ELF regression tests advanced

### Runner and CI evidence
- GitHub Actions build jobs ran on self-hosted runner `office` (machine `debian`). Toolchain verification passed. This confirms the runner is executing jobs; recent failures are source/test failures rather than runner-offline failures.
- Run #6061 (commit `09100e4ab0debb8a4a93eed78abedb25e6852598`) passed security architecture checks but failed compilation because `kernel/prosenjitfs.c:pfs_data_start()` was defined but unused under `-Werror=unused-function`.
- Removed the unused helper in commit `e9648a902f0e4faa687f547a0e1ca42b8167c537`. On the subsequent run, ISO build passed and QEMU boot reached kernel initialization.

### Runtime failure and source fixes
- QEMU log for run #6062 (commit `e9648a902f0e4faa687f547a0e1ca42b8167c537`) reported `ProsenjitOS: ERROR ELF validation negative self-test failed` after paging, heap, address-space isolation, and persistent crash-record self-tests passed.
- In `kernel/elf_loader.c`, the overlapping-segment regression gave the second PT_LOAD a virtual address offset of `0x800` while retaining a page-aligned file offset. The validator correctly rejects the page-incongruent segment as `PROS_ELF_EFORMAT` before it can reach the intended overlap check. Updated the fixture to use the same page-congruent virtual address as the first segment, so the test specifically expects `PROS_ELF_ECONFLICT`. Commit: `44128ef27138fc22f87a38230071f8a4ee870924`.
- Also aligned `kernel/security_exec.c` self-test fixtures with the current security contract: TRUSTED/ALLOW records now include both `PROS_FILE_EVIDENCE_FORMAT_VALID` and `PROS_FILE_EVIDENCE_LOCAL_TRUST`; the terminal-process test models an already-zombie process directly because `process_set_state()` intentionally rejects terminal transitions, and it now uses a valid trusted record to test the terminal-state boundary. Commit: `5de14837b20dab928c767efe5da0ec33b4a8222e`.
- Earlier in the same sequence, fixed the NASM `security_halt` label-scope issue in `boot/entry.asm` (the later main-branch source uses a non-local label) and removed the unused ProsenjitFS helper as described above.

### Verification status / next steps
- The run after `e9648a9` built the ISO successfully but failed during QEMU boot at the ELF validation negative self-test; it did not reach CPL3/IPC milestones.
- Commits `44128ef` and `5de1483` are source/test fixes and require a fresh build/QEMU run. Do not mark boot or CPL3/IPC as passed until the new run's logs confirm the corresponding milestones.
- GitHub Actions artifact upload has separately reported storage quota exhaustion on previous runs; this does not explain the ELF self-test failure.
- Remaining kernel risks—shared IST1 syscall-frame lifetime, blocked/quarantined scheduler eligibility, no-successor handling, and IPC wait/wakeup synchronization—remain open.

## 2026-10-15 — ProsenjitFS preallocation extent-chain fix

### Diagnosis
- The latest clean CI build succeeded and QEMU passed the ELF validation, address-space, process/thread, IPC wait-queue, security runtime, partition discovery, and VFS provider checks before stopping in the ProsenjitFS keep-size preallocation regression.
- The self-test showed the inode's extent chain still ended after the original one-block extent even though preallocation reported success and incremented `allocated_bytes`.
- Root cause in `prosenjitfs_preallocate_blocks()`: the append path loaded the tail extent block into `tail_image`, changed only the local `tail.next` field, then recomputed the checksum over the unchanged `tail_image`. The transaction therefore committed a valid checksum for an unchanged zero `next` pointer, leaving the new extent disconnected.

### Fix
- Copy the updated tail extent structure back into `tail_image` before recalculating its checksum and staging the transaction. This makes the tail link and checksum consistent in the persisted block.
- Commit: `9beef04` (`fix: persist preallocation extent tail link`).

### Verification status
- Source fix is committed to `main`; the new GitHub Actions/QEMU run must verify it.
- Do not mark the OS complete until the QEMU ISO test and native BIOS boot test pass their required milestones. GitHub Actions artifact upload may still be independently blocked by the repository storage quota.

## 2026-10-15 — ProsenjitFS seek regression corrected

### Diagnosis
- After the extent-link fix, QEMU advanced beyond the preallocation-chain failure and reached the file I/O boundary regressions.
- The test expected `vfs_file_seek(file, 701)` to fail for a 700-byte file. That contradicts the filesystem's deliberate sparse-file behavior: seeking past EOF is allowed so a subsequent write can create a hole. The actual VFS contract rejects offsets above its 32-bit limit, not offsets merely beyond EOF.

### Fix
- Updated the regression to seek to `0x100000000ULL`, expect `PROS_VFS_EOVERFLOW`, and verify that the current position remains 700.
- Commit: `ef55d48` (`test: align seek regression with sparse-file semantics`).

### Verification status
- The prior QEMU run confirms the preallocation extent-chain failure is no longer the first failing test; it then failed at this seek regression.
- Awaiting the next clean ISO/QEMU run to identify any remaining failures and reach the CPL3 and native BIOS tests.

## 2026-10-15 — ProsenjitFS consistency checker and keep-size preallocation

### Diagnosis
- The clean QEMU boot passed the ELF validation, address-space, process/thread, IPC wait-queue, security runtime, partition, VFS provider, and storage-discovery milestones, then failed during the full persistence self-test.
- The failing assertion was `pfs_selftest_consistency()`. Its file-extent validation rejected any extent whose logical end exceeded the current EOF.
- That invariant is invalid for this filesystem: `prosenjitfs_preallocate_blocks()` intentionally reserves zeroed blocks beyond EOF without increasing `inode.size`. The extra allocated extent can remain beyond EOF until later writes consume it; `allocated_bytes` accounts for it.

### Fix
- Removed the EOF-bound check from extent ownership consistency validation while retaining overflow, logical-order, physical-range, ownership-bitmap, and `allocated_bytes` checks. File size remains a separate logical EOF boundary for reads.
- Commit: `43b52c2` (`fix: allow keep-size preallocation beyond EOF in consistency check`).

### Verification status
- The next clean CI/QEMU run must verify this change. The full persistence test still has further namespace, truncate, remount, and allocation assertions after this checker, so completion is not yet established.



## 2026-10-21 — Network receive-size regression exposed by native boot test

### Diagnosis

The latest Linux self-hosted QEMU run built the ISO successfully and printed `ProsenjitOS: ProsenjitFS format/mount/allocation/journal/recovery self-test passed`. Boot then stopped at the network self-test with return code `-10`, before the later CPL3 milestone. The failing `-10` block intentionally checks that receiving a two-byte queued segment into a one-byte destination returns `PROS_NET_EBOUNDS`, then checks successful two-byte receive.

The earlier safety fix correctly enlarged the test's `payload` array from one byte to two bytes because the successful path reads `payload[1]`; however, the undersized-buffer assertion still passed `sizeof(payload)`, now two bytes. The test was therefore no longer undersized and failed its own expected error check.

### Fix

Changed only the undersized-receive assertion to pass a capacity of `1u`; retained the two-byte array and the subsequent two-byte successful receive checks. No runtime assertion was removed or weakened.

Commit: `4fdc8603` (`test: preserve undersized network receive regression`).

### Verification status

The preceding run `7460` on Linux runner `Office1` built successfully but failed QEMU at the network self-test (`rc=-10`); ProsenjitFS's format/mount/allocation/journal/recovery self-test passed in that run. The new commit triggers another full build/QEMU run; ISO boot, native BIOS boot, and final all-green status remain pending until that run completes.


## 2026-10-21 — Native BIOS ProsenjitFS persistence path

### Confirmed progress

- The network receive-size regression was fixed by restoring its deliberately undersized one-byte receive capacity; the two-byte successful receive remains covered.
- The CPL3 process context was restored before user-mode entry, and the ISO/QEMU boot milestones now pass, including ProsenjitFS format/mount/allocation/journal/recovery and the CPL3 syscall test.
- Main run `7470` and PR run `7469` passed the current build workflow, including ISO and native BIOS boot checks.

### Native disk gap identified for deeper validation

The native BIOS image reserves an MBR partition (type `0xDA`, LBA 2048, 512 sectors), but the current build script does not format that partition and the kernel does not invoke the ATA PIO provider. The current green boot run therefore validates the native bootloader and the in-memory ProsenjitFS self-test, but does not yet prove that the real ATA disk partition can be mounted and written.

The completed change adds a host formatter that reuses the kernel's existing `prosenjitfs_format()` implementation on the freshly-created disposable image, plus a native-boot-only ATA/MBR/partition test that writes a file, unmounts, remounts read-only, and verifies persisted bytes. The kernel never auto-formats an unknown disk.

Verification: build run [`7471`](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39555440828) passed on self-hosted runner `Office1`. ISO build and QEMU boot passed; native BIOS QEMU boot passed; the log contained the ATA PIO, LBA boundary, and ATA→MBR→ProsenjitFS persistence success markers. The native test verified `/native-persist.bin` after unmount/remount. Security architecture run `7009` also passed. Final verification: build run [7472](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39555737435) passed on commit `de7e740` (ISO build, ISO QEMU, native BIOS QEMU, Windows runner smoke); security architecture run [7010](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39555737412) passed. The native ATA/MBR/ProsenjitFS persistence markers were required by the workflow and the native boot step succeeded.


## 2026-10-23 — Populated-namespace ProsenjitFS integrity I/O-failure sweep

### Investigation and result

- Commit `e14e0c1` first separated the populated-namespace integrity sweep's generic failure into distinct diagnostics. Its ISO QEMU boot failed at self-test stage `0x227F` (source line 8831), which identified the `scan_rc != PROSENJITFS_EIO` assertion as the failing check; the same run's build and DML checks passed, but the required filesystem success milestone was missing.
- Commit `4bdaf54` improved this diagnostic further: if the scan return value is unexpected, the self-test now encodes the actual `scan_rc` into its failure code (`-3000 + scan_rc`). It does not change the integrity scan or error propagation itself.
- Full Build run [39930150534](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39930150534) passed after the diagnostic commit: ISO QEMU boot and native BIOS QEMU boot both reached the required ProsenjitFS format/mount/allocation/journal/recovery milestone; both QEMU steps exited with the expected timeout status 124 after the required milestones. Security architecture run [39930150525](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39930150525) passed.
- The same Build run was re-run independently and passed again. Both ISO and native BIOS QEMU boot tests passed, and the ProsenjitFS milestone appeared in both serial logs.

### Status / next action

- Current verification is green on commit `4bdaf54fb1911a7c04f8bc914c7c0263444b65e9` for Build/QEMU and Security architecture checks.
- The earlier `scan_rc` mismatch was not reproduced on two runs after adding diagnostics. Because the diagnostic change does not alter filesystem runtime behavior, treat the original failure as an intermittent/unresolved test anomaly rather than claiming the underlying cause is fixed. Preserve the stronger return-code diagnostic and investigate further if it recurs.


## 2026-10-23 — ProsenjitFS rename commit-write failure across remount

### Regression added
- Added a populated-file namespace regression that injects a failure when the journal commit record is written during `vfs_rename`.
- The test requires the operation to fail and the active mount to become read-only, simulates power loss, remounts, verifies the original path and all payload bytes remain intact, verifies the destination returns `PROS_VFS_ENOENT`, and runs the report-only integrity check.
- Change: commit `13cf8cc0201ba642be8960475f866d3a732029cb`, PR [#197](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/197).

### Verification
- Build and boot-test run [#8188](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39946623102): **PASS** on self-hosted runner `office`. ISO build, ISO QEMU boot, and native BIOS QEMU boot all passed.
- Security architecture run [#7724](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39946623071): **PASS**.
- This verifies the injected mock-device commit-write failure and namespace recovery path under QEMU. It does not prove physical-device power-loss durability or cover every namespace mutation/failure boundary.


## 2026-10-23 — ProsenjitFS unlink commit-write failure across remount

### Regression added
- Added a populated-file namespace regression that injects a failure when the journal commit record is written during `vfs_unlink`.
- The test requires the unlink to fail and the mount to become read-only, simulates power loss, remounts, verifies the original path and every payload byte remain intact, and runs the report-only integrity check.
- Change: commit `ed197bf77328ae419f8f45480640da0063641537`, PR [#198](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/198).

### Verification
- Build and boot-test run [#8194](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39946938083): **PASS** on self-hosted runner `office`. ISO build, ISO QEMU boot, and native BIOS QEMU boot all passed.
- Security architecture run [#7730](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39946938090): **PASS**.
- This verifies one unlink commit-write failure and recovery path under the mock block device. It does not prove physical-device power-loss durability or cover every mutation/failure boundary.


## 2026-10-23 — ProsenjitFS unlink read-error classification

### Root cause and fix
- Source audit found `pfs_vnode_unlink()` combined an invalid directory-entry LBA and a failed `pfs_read_block()` into the same `PROSENJITFS_ECORRUPT` result.
- Split the checks: invalid bounds remain corruption; actual block-device errors now propagate through the existing VFS error mapping as I/O failures.
- Added a fault-injection regression targeting the root directory-entry read. It requires `PROS_VFS_EIO`, unchanged durable/volatile/dirty media, a writable mount, intact file bytes, and a successful integrity scan.
- Change: commit `1c051dc7f4d2561352e7728e1b0da86cadfa3c54`, PR [#199](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/199).

### Verification
- Build and boot-test run [#8199](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39947309841): **PASS** on self-hosted runner `office`; ISO build, ISO QEMU boot, and native BIOS QEMU boot all passed.
- Security architecture run [#7735](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39947309844): **PASS**.
- This fixes and verifies the specific unlink directory-entry read-error classification path; it is not a claim that all concurrency or physical-device durability requirements are closed.


## 2026-10-23 — ProsenjitFS truncate commit-write failure across remount

### Regression added
- Added a populated-file regression that injects failure at the journal commit-record write while shrinking a file to zero bytes.
- The test requires the truncate to fail with `PROS_VFS_EIO`, the mount to become read-only, then simulates power loss and remounts to verify the original EOF and all payload bytes remain intact; the report-only integrity scan must pass.
- Change: commit `2c8409065afb624f6bf115fb0aece5095f777355`, PR [#200](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/200).

### Verification
- Build and boot-test run [#8205](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39947772776): **PASS** on self-hosted runner `office`; ISO build, ISO QEMU boot, and native BIOS QEMU boot all passed.
- Security architecture run [#7741](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39947772767): **PASS**.
- This verifies one truncate rollback/remount case under the mock block device; it does not establish physical-device power-loss durability.


## 2026-10-23 — ProsenjitFS mkdir commit-write failure across remount

### Regression added
- Added a journal commit-record write-failure test for `vfs_mkdir`, which updates multiple metadata images.
- The test requires the operation to fail with `PROS_VFS_EIO` and the mount to become read-only, simulates power loss, remounts, verifies the new directory is absent, and runs the report-only integrity scan.
- Change: commit `af7cbf0187aa717d483d146878051bd5c2cf584a`, PR [#201](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/201).

### Verification
- Build and boot-test run [#8211](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39948217344): **PASS** on self-hosted runner `office`; ISO build, ISO QEMU boot, and native BIOS QEMU boot all passed.
- Security architecture run [#7747](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39948217395): **PASS**.
- This verifies one mkdir commit-write rollback/remount case under mock-device fault injection, not physical-device power-loss durability.


## 2026-10-23 — ProsenjitFS rmdir commit-write failure across remount

### Regression added
- Added a journal commit-record write-failure regression for `vfs_rmdir` on an existing empty directory.
- The test requires the rmdir to fail with `PROS_VFS_EIO` and the mount to become read-only, simulates power loss, remounts, verifies the original directory is still present and openable, and runs the report-only integrity scan.
- Change: commit `f137d83af1df8fdfbff9f3c21672d65827d198a9`, PR [#202](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/202).

### Verification
- Build and boot-test run [#8216](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39948709380): **PASS** on self-hosted runner `office`; ISO build, ISO QEMU boot, and native BIOS QEMU boot all passed.
- Security architecture run [#7752](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39948709352): **PASS**.
- This verifies one rmdir commit-write rollback/remount case under mock-device fault injection, not physical-device power-loss durability.


## 2026-10-23 — ProsenjitFS file-create commit-write failure across remount

### Regression added
- Added a journal commit-record write-failure regression during `vfs_file_open(..., PROS_VFS_O_CREATE)` for a previously missing path.
- The test requires creation to fail with `PROS_VFS_EIO` and the mount to become read-only, simulates power loss, remounts, verifies the new file is absent, and runs the report-only integrity scan.
- Change: commit `4f25d7d711d799bac1974049dc7972e57eb52378`, PR [#203](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/203).

### Verification
- Build and boot-test run [#8221](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39949042895): **PASS** on self-hosted runner `office`; ISO build, ISO QEMU boot, and native BIOS QEMU boot all passed.
- Security architecture run [#7757](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39949043002): **PASS**.
- This verifies one file-create commit-write rollback/remount case under mock-device fault injection, not physical-device power-loss durability.


## 2026-10-23 — ProsenjitFS integrity-scan caller-serialization audit

### Checked
- Inspected `kernel/prosenjitfs.c`, `kernel/include/prosenjitfs.h`, `docs/FILESYSTEM.md`, and the CPL3 entry path in `boot/entry.asm`.
- The integrity API explicitly requires callers to serialize scans against mutations. All in-source calls to the report/status APIs are within `prosenjitfs_selftest()`; repository search found no separate production kernel callsite.
- `pfs_io_lock()` is currently used by the append-write wrapper only. It is not a filesystem-wide lock and must not be described as making all VFS operations thread-safe.
- `boot/entry.asm` masks IF in the CPL3 interrupt frame because user-mode timer preemption is not yet scheduler-safe.

### Result / boundary
- Current callsite review found no production integrity-scan caller that violates the documented serialization precondition.
- This does **not** establish general concurrent VFS safety. When timer preemption, SMP, or concurrent production scan callers are introduced, add a reviewed operation-locking boundary and tests for lock ordering/recursion and mutation-versus-scan exclusion before enabling them.


## 2026-10-23 — ProsenjitFS recovery-test failure cleanup

### Source audit and change
- Reviewed the current `kernel/prosenjitfs.c` recovery-restart regression and its `pfs_test_crash_reset()` helper.
- Found one unexpected-failure branch in the stage-10/11 recovery interruption test that cleared `fs` directly with `pfs_zero(&fs, sizeof(fs))`. That bypassed the helper's volatile-device reset, mount deactivation, and transaction-buffer cleanup.
- Changed only that branch to call `pfs_test_crash_reset(&fs, &disk)` before returning the same self-test failure. No expected assertion or runtime filesystem behavior was weakened.

### Verification
- Source change commit: `ce2d39f71aaf1f33545b67e4f3cb18c3fb3b611d`.
- Build/boot-test run [#8227](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39956134203): **PASS** on self-hosted runner `office`; ISO and native BIOS QEMU reached the required ProsenjitFS recovery and persistence markers. Security architecture run [#7763](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39956134201): **PASS**.
- Exact tested PR head: `f2df43395bbf2f07c56b6796df2818cc75aec220`. This is self-test cleanup verification, not physical-device power-loss durability.
- This is a self-test failure-path cleanup; it is not a claim of production filesystem completion or physical-device power-loss durability.


## 2026-10-23 — Namespace integrity and rename read-failure tests under review

- PR #211 adds self-tests for duplicate directory inode references and duplicate valid directory names. The corruption is crafted with valid checksums/hash placement so the integrity scan must detect the namespace violation itself; the tests check report-only behavior leaves durable, volatile, and dirty mock media unchanged and that restoring the entry yields a clean scan.
- PR #212 adds a bounded `fail_read_countdown` sweep for `vfs_rename`. Each injected read failure must not publish the destination or mutate durable/volatile/dirty mock-media views; the original payload must remain readable, the mount writable, and integrity clean. The first countdown not reached terminates the sweep.
- Exact PR #211 head `28446ed40aeb748e8e0a5b3172a3e86f799f4567` passed Build/boot-test [#39980888372](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39980888372) and Security architecture [#39980888146](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39980888146); PR #211 merged as `e8a27899d4fe6de72a6e0959fa9d04659ca34eec`. PR #212 fixed head `1204deed4e8899448422e5cc7702eca776de3c6f` passed Build/boot-test [#40072397646](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40072397646) and Security architecture [#40072397702](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40072397702); PR #212 merged as `b6b6eaf409c9407a822b0a6016147087edb6c365`.
- Mock-device regression coverage only; physical hardware durability and general concurrent VFS safety remain separate acceptance gates.


## 2026-10-24 — Rename read-failure sweep leaked its final fault injection

### Diagnosis
- Build/boot run [#39981319506](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39981319506) built the ISO but failed its ISO QEMU gate because the ProsenjitFS boot self-test stopped at source line 10605 (selftest_stage=0x296D, failure code -21).
- Source inspection found that when the selected read position was beyond the reads performed by vfs_rename, the test immediately ran the integrity scan and unmount while disk.fail_read_countdown was still armed. The unrelated follow-up integrity/unmount reads could consume that fault and falsely fail the sweep.
- This is a test fault-injection lifetime bug, not a missing-runner failure. The Security architecture run [#39981319411](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/39981319411) passed.

### Fix
- Disarm disk.fail_read_countdown once the sweep proves the requested position was not reached by vfs_rename, before running integrity scan and unmount.
- Preserve all injected-failure assertions; the fault remains active during the rename operation itself.
- Source fix commit: a7a7a5b7eaca35dfdf91788d44e37daef433f2a0.

### Verification status
- **Verified:** fixed exact PR head `1204deed4e8899448422e5cc7702eca776de3c6f` passed Build/boot-test [#40072397646](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40072397646), including ISO QEMU and native BIOS QEMU, and Security architecture [#40072397702](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40072397702). PR #212 merged as `b6b6eaf409c9407a822b0a6016147087edb6c365`.


## 2026-10-24 — Rename write-failure sweep (verified)

### Change
- Added a generic one-shot block-write countdown to the ProsenjitFS mock device. It fails the selected future block write before accepting bytes, without changing the existing targeted journal-commit failure hook.
- Added a bounded write-position sweep around `vfs_rename`. For every reached write failure, the test simulates power loss and remounts, then requires exactly one of the old/new paths to exist, the original payload to remain intact, and the report-only integrity scan to pass.
- The first countdown not reached proves the tested rename write sequence ended; the countdown is disarmed before follow-up integrity/unmount operations.
- No assertions are weakened and no runtime success is claimed before CI.

### Verification status
- Source commit: `68b04cad273d9521c271942ae828926b0bcb3ab6`.
- Exact PR head `c897fa782f805778b0de051ca2b338a39be7d7ce` passed Build/boot-test [#40072964418](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40072964418), including ISO QEMU and native BIOS QEMU, and Security architecture [#40072964417](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40072964417). PR #222 merged as `2b14a2b67e7c3543e95140af033f603410c66bc5`.
- Mock-device tests do not establish physical-device power-loss durability or general concurrent VFS safety.


## 2026-10-24 — Unlink read-failure sweep (pending CI)

- Added a bounded mock-device read-failure countdown sweep around `vfs_unlink`.
- Each reached read failure must propagate as `PROS_VFS_EIO`, leave durable/volatile/dirty media unchanged, keep the mount writable, preserve the original payload, and leave the integrity scan clean.
- The first countdown not reached confirms the read sequence ended; the injection is disarmed before the follow-up lookup, integrity scan, and unmount.
- Source commit: `126a4786dbd9b0427625149cee3999efd4c6dbba`.
- Initial CI exposed an error-classification bug: `pfs_vnode_unlink()` converted any `pfs_read_extent()` failure to `PROSENJITFS_ECORRUPT`, hiding device I/O errors during extent reclamation. The fix now propagates the exact extent-read error through transaction cleanup. Source fix commit: `ab3c659d4784f82fa83b87f54e7e1d84122d8dd6`.
- **Verified:** fixed exact PR head `895ee35f7a2413e569b2d42cbc52ca0efc580928` passed Build/boot-test [#40073371338](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40073371338), including ISO QEMU and native BIOS QEMU, and Security architecture [#40073371343](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40073371343). PR #223 merged as `30acc248df1258fa6ac65a6b5eb8e8ef47e2ceb5`.


## 2026-10-24 — Unlink write-failure sweep (pending CI)

- Added a bounded mock-device block-write countdown sweep around `vfs_unlink`.
- For every reached write failure, the test simulates power loss and remount. Either the old file remains with byte-identical payload, or the committed unlink is visible; in both cases the report-only integrity scan must pass.
- The first countdown not reached proves the unlink write sequence ended; the fault is disarmed before lookup/integrity/unmount.
- Source commit: `a18e2a55b36c6a445657bb9786dd172fb0eaf95c`.
- **Verified:** exact PR head `c536d9e03f2e21ee559d73ecb1d1a4d92e30a74b` passed Build/boot-test [#40073592946](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40073592946), including ISO QEMU and native BIOS QEMU, and Security architecture [#40073592829](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40073592829). PR #224 merged as `714fa8e66d3a46991cb80446d769ab4538a63120`.


## 2026-10-24 — rmdir cycle error classification (pending CI)

- Source audit found the parent-directory bucket traversal in `pfs_vnode_rmdir()` returned `PROS_VFS_EIO` when its bounded step count detected a cyclic directory-entry chain. This is malformed on-disk metadata, not a device I/O failure.
- Changed the internal result to `PROSENJITFS_ECORRUPT` and added a checksum-valid self-cycle regression. The test requires `PROS_VFS_ECORRUPT`, unchanged durable/volatile/dirty media during the operation, then restores the entry and requires a clean integrity scan and successful normal rmdir.
- **Verified:** fixed exact PR head `5a2dd5d63813498b0bd83f2aa4b6fed1f69e8e2a` passed Build/boot-test [#40073950609](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40073950609), including ISO QEMU and native BIOS QEMU, and Security architecture [#40073950625](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40073950625). PR #225 merged as `0cdaab0ca75c286e839494d37c24420f74a5c039`.


## 2026-10-24 — rmdir read-failure sweep (pending CI)

- Added a bounded read-failure sweep around `vfs_rmdir`.
- Every reached read fault must return `PROS_VFS_EIO`, preserve durable/volatile/dirty media CRCs, keep the mount writable, preserve the directory, and pass the report-only integrity scan.
- The first not-reached countdown is disarmed before follow-up lookup/integrity/unmount.
- Source commit: `aefcac64b5ee80cf58c62c04e0a312d8878ab8dd`.
- **Verified:** exact PR head `5522c822d9bce6d01ca6c0c06b572c8032e63c5e` passed Build/boot-test [#40074188166](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40074188166), including ISO QEMU and native BIOS QEMU, and Security architecture [#40074188142](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40074188142). PR #226 merged as `84a707c354065d6f1c9aa0f418cf043f6d55bdd3`.


## 2026-10-24 — truncate write-failure sweep verified

- Added a bounded sweep of block-write failures through `vfs_file_truncate`; every reached failure triggers simulated power-loss reset and remount.
- The regression rejects intermediate EOF, altered original payload, or integrity-scan failures. It accepts only unchanged original content or fully truncated content.
- Exact tested PR head `2586aa0403d5c984cb64b962c5bfdd1bf360cfe4` passed Build/boot-test [#40077700893](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40077700893) and Security architecture [#40077700948](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40077700948); both ISO QEMU and native BIOS QEMU steps passed. PR #228 merged as `e6c391ae009b94dd8645140cfe86a571167ff54f`.
- This verifies the mock-device fault model only, not physical-device power-loss durability.


## 2026-10-24 — Part 1 repository audit and PR #233 failure mapping

- Audited `main` at `cfe04a8520ec917a90b284bbc726a8bd0cc83a2d`, the block/VFS/partition/ATA storage interfaces, version-1 format definitions, ProsenjitFS implementation, current design notes, build script and workflow.
- Main Build/boot-test [#8426](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40083299324) and Security architecture [#7962](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40083299325) both passed at that baseline.
- Inspected PR #233 head `74b8cedf5b96055823b9a9a5d4a963b8d2f1a3b0` and its failed Build/boot-test [#40112968528](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40112968528). QEMU reported `selftest_stage=0x28E1` and `selftest_rc=-27`. Stage `0x28E1` maps to `kernel/prosenjitfs.c:10465`, where one compound condition checks the expected `PROS_VFS_EIO`, durable-media CRC, volatile-media CRC, dirty-map CRC, and filesystem/mount writable state after an injected read error.
- The log did not identify which predicate failed. Source inspection found a concrete error-contract defect consistent with the operation-status predicate: `pfs_make_vnode()` returned `PROSENJITFS_EIO` (`-2`) directly into VFS, where `-2` means `PROS_VFS_ENOSYS`. PR #233 now keeps helper errors in the filesystem namespace and translates them at VFS callback boundaries. It also splits the compound invariant check into predicate-specific diagnostic codes. Current PR #233 head is `84d2b84948065011cf0c94291e8bcaf5d9f7079c`; exact-head Build/boot-test and Security architecture are queued, so this diagnosis is source-backed but not yet runtime-verified.
- Part 1 documentation lives in the existing flat `docs/` convention rather than a parallel `docs/prosenjitfs/` tree: the completion matrix is the current status report, this design document carries the verified architecture baseline, and separate implementation-plan/test-matrix documents track remaining acceptance work.
- No local compiler or emulator was run from this session and no real disk was formatted. GitHub Actions did run the failed PR on self-hosted runner `home`; the observed issue is a runtime self-test failure, not a proven runner outage.


## 2026-10-24 — Append/truncate read-failure sweep: error mapping fix verified on PR head

- The original PR #233 head `74b8cedf5b96055823b9a9a5d4a963b8d2f1a3b0` failed Build/boot-test #40112968528 at stage `0x28E1` / line 10465. The assertion checked the operation result, durable/volatile/dirty mock-media CRCs, and writable mount state.
- Source inspection found that `pfs_make_vnode()` returned ProsenjitFS error values directly. Both `PROSENJITFS_EIO` and `PROS_VFS_ENOSYS` are numerically `-2`, so a read failure could be misclassified at the VFS boundary.
- Fix: `pfs_make_vnode()` keeps filesystem-native error codes; filesystem callbacks translate through `pfs_vfs_error()`. The append-sweep invariant was split into individual diagnostic codes for operation status, each mock-media CRC, and filesystem/mount read-only state.
- Verified exact PR head `84d2b84948065011cf0c94291e8bcaf5d9f7079c`: [Build/boot-test #40116501666](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40116501666) passed and [Security architecture #40116501659](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40116501659) passed. Logs contain the full ProsenjitFS format/mount/allocation/journal/recovery marker plus the native ATA PIO -> MBR -> ProsenjitFS persistent-mount marker. Both ISO QEMU and native BIOS QEMU completed the workflow's required markers before expected timeout termination.
- PR #233 merged into `main` as `9c23331d6afdb090f2fd7d7d22e766c04ccbad6c` after both exact-head checks passed. Post-merge main Build/boot-test #40116980733 and Security #40116980685 are pending. This is deterministic mock-device/QEMU evidence; it does not establish physical-device power-loss durability or general concurrent VFS safety.


## 2026-10-25 — committed home-block flush failure recovery verified

- PR #239 merged as `1b87449daf9555d15723dea284d3725b87e354d0`.
- Exact PR head `7faba8cb996e3f5ae8b329af9f44bf0a24f597cf` passed Build/boot-test [#40156447788](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40156447788) and Security architecture [#40156447759](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40156447759). Build steps passed ISO build, ProsenjitFS block-init diagnostic, ISO QEMU and native BIOS QEMU.
- FS-18 injects a flush failure after the commit record is durable while home blocks are being persisted. It requires zero bytes reported, the current mount to freeze read-only, and simulated power-loss remount to replay the complete new payload with a clean integrity scan.
- Evidence is deterministic mock-device/QEMU coverage only; physical-device durability and general concurrent VFS safety remain unverified.

## 2026-10-25 — allocator geometry hardening ported to the latest main source

- Re-read the ProsenjitFS implementation plan, completion matrix, test matrix, architecture contract, version-1 format header, the real provider (`kernel/prosenjitfs.c`), block-device interface and VFS contract before editing.
- Confirmed the v1 filesystem core already includes superblock/version validation, persistent bitmaps, inode/extent metadata, hash-indexed directories, VFS file/namespace callbacks, redo journal/recovery, and report-only integrity validation. No replacement filesystem or disk-format migration was warranted.
- Ported the block-geometry fix from PR #237 onto the newer source containing merged FS-18. A shared `pfs_block_size_valid()` now guards filesystem block geometry before bitmap/index divisions, inode-location/read/write offsets, preallocation, integrity scanning, and vnode read/write/truncate arithmetic.
- Retained and ported the regressions for invalid sizes `0, 511, 513, 4097, 8192`, result-sentinel and mock-media invariance, bounded inode/data bitmap exhaustion, and final valid inode/data-block bits.
- Reconciled the overlapping rmdir sweep against the already-merged home-flush test: setup failure now resets simulated filesystem state, recovered child directory parent must be root, and a still-present recovered directory is removed only after a successful integrity check; integrity is checked again before unmount.
- Original PR #237 exact head `3d76a1fdbc2a58518bc914392caf5c846be04ce2` passed Build/boot-test [#40119726528](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40119726528) and Security [#40119726499](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40119726499). That verifies the original source branch, **not** the integration commit.
- Integration source commit: `f533f1a3f8c2a6dd2c0f6891c8323c68562b4fd1`. Exact-head Build/boot-test and Security workflows must run on this integration branch before its changes are called verified. No local compiler/QEMU was available in this tool session; no compiler output or runtime result is fabricated.
- Existing FS-18 home-block flush coverage passed on exact PR #239 head `7faba8cb996e3f5ae8b329af9f44bf0a24f597cf`: Build #40156447788, Security #40156447759; merged as `1b87449daf9555d15723dea284d3725b87e354d0`. Mock-device/QEMU evidence only, not physical power-loss certification.

## 2026-10-25 — allocator bitmap read-failure coverage added

- Added deterministic mock-device tests for `pfs_find_free_inode`, `prosenjitfs_alloc_inode`, `pfs_find_free_data_block`, `pfs_find_free_data_block_except`, `pfs_find_free_data_block_excluding`, and `pfs_data_block_is_free`.
- Every call gets an independent one-shot read fault. The test requires `PROSENJITFS_EIO`, untouched output sentinels for output-producing finders, fault consumption, writable filesystem/mount, and unchanged durable/volatile/dirty media CRCs. Integrity is rechecked after all injected read faults.
- Source commit: `c7218d60a8b5b499f2baeec4170c8642c6c11f55`. The exact integration PR head has not yet passed Build/boot-test and Security architecture; this regression remains pending until those exact-head runs complete.
- No disk format or runtime code behavior was changed by these test-only additions. No local compiler/QEMU run is claimed.

## 2026-10-25 — VFS total path-length guard and namespace edge tests

- Inspected `vfs_path_lookup()`, `vfs_next_component()`, the VFS name/path bounds, fake provider lookup callbacks, and the existing `vfs_vnode_api_selftest()` before editing.
- `vfs_path_lookup()` now checks the full NUL-terminated path against `PROS_VFS_PATH_MAX` before taking a vnode reference or walking components. This bounds scans made entirely of repeated separators; strings whose length reaches the maximum return `PROS_VFS_EOVERFLOW`.
- Added self-tests for repeated separators plus `.`, root-clamped `..`, empty input, exactly-over-limit path made from slashes, missing intermediate components, traversal through a file, and result pointer preservation on errors.
- Code was source-edited and mechanically checked for all intended guard/test anchors, but no compiler or runtime execution has been run locally. These additions require exact final-head Build/boot-test and Security CI; no pass is claimed.

## 2026-10-25 — build found rmdir test hunk in wrong scope; corrected

- Queried exact PR #242 workflow logs rather than relying only on the status badge. Build/boot-test #40159887034 completed desktop/DML unit tests successfully, then failed at ISO compilation: `kernel/prosenjitfs.c:10624:18: error: 'found_lba' undeclared`; ISO/native QEMU steps were skipped.
- Root cause: while porting PR #237, a cleanup hunk sharing a generic integrity/unmount anchor was applied to the earlier unlink read-failure sweep instead of the intended rmdir write-failure sweep.
- Removed the misplaced rmdir cleanup from the unlink block; added it only to the rmdir write-sweep block, where `found_lba` belongs and the condition means remove a child directory that survived recovery. Kept the recovered parent-inode/root invariant and test-fixture crash reset.
- Source-scope guards passed by inspection of the resulting GitHub file content; this is not compiler verification. Fresh exact-head Build/boot-test and Security runs are required.


## 2026-10-25 — removed temporary block-init tracing

- Removed the one-off `block_device_init()` entry/exit stack/register trace, its cross-layer dependency on `pfs_selftest_diag_stage`, and the forced `O0`/`noinline` attributes from `kernel/block.c`.
- Kept the generic ProsenjitFS self-test checkpoints immediately before and after block-device initialization (`0xF004` and `0xF005`) so high-level failure localization remains available.
- This is a cleanup of diagnostic instrumentation only; the exact-head Build/boot-test and Security architecture workflows must pass before treating it as verified.


## 2026-10-25 — FS-28 truncate-shrink tail isolation

- Assigned FS-28 to this truncate-shrink bug; FS-27 is already used for duplicate-target journal recovery.

- Audited `kernel/prosenjitfs.c` with the implementation plan, completion matrix, test matrix, format header and block-device contract at main head `d6e4f0998cbaa57d7234803011e3bbe21680b241`.
- Found that shrink truncation preserved bytes after a partial-block EOF. Since the write path overlays writes into an existing mapped block, a later sparse-offset write could extend the file and expose those stale bytes in the gap.
- Changed shrink truncation to stage the zeroed final-block suffix, extent/bitmap changes and new inode size through the existing redo journal transaction; the v1 layout is unchanged.
- Added a deterministic self-test for truncate-to-100, write-at-200, and zero-gap verification through VFS.
- Verification pending: exact-head Build/boot-test (ISO + native BIOS QEMU) and Security architecture workflows must run on the branch. No compiler, runtime or CI success is claimed here.


## 2026-10-25 — FS-29 inode allocation output contract

- Audit found `prosenjitfs_alloc_inode()` wrote its candidate inode number before the inode-bitmap redo transaction succeeded, so an I/O failure could return an error while modifying the caller's output.
- Moved output publication after successful bitmap transaction completion.
- Added a pre-commit journal-write fault regression requiring EIO, sentinel preservation, unchanged durable/volatile/dirty mock-media checksums, a writable mount and a passing integrity scan.
- Exact-head Build/boot-test and Security architecture CI remain pending; no runtime success is claimed.


## 2026-10-25 — verification result for FS-28 / FS-29

- Code/test head `520be738325a14025e6b00d56a5d940c13e9ce4f` passed [Build/boot-test #8584](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40172895331) and [Security architecture #8120](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40172895332).
- Build job completed toolchain verification, DML unit tests, ISO build, ISO QEMU boot, and native BIOS QEMU boot.
- Captured logs include the ProsenjitFS format/mount/allocation/journal/recovery self-test marker, native filesystem LBA-boundary diagnostic, and ATA PIO -> MBR -> ProsenjitFS persistent-mount marker.
- These results verify the code/test head; this follow-up only updates documentation. Physical-device power-loss certification and general concurrent mutation remain outside the evidence.


## 2026-10-25 — FS-30 journal-retirement error propagation

- Found `pfs_journal_clear()` returned undocumented values `-101..-106`, including for failed journal-block writes and flushes. Recovery/mount could therefore lose the block layer's intended `PROSENJITFS_EIO` classification.
- Replaced magic returns with named filesystem validation/corruption statuses and propagated the original LBA/write/flush result.
- Added a mount-level regression for the journal-clear write and flush failure after a durable stage-4 uncommitted transaction. Both failures must return EIO; retries must discard the uncommitted journal and retain the old file payload.
- Exact-head Build/boot-test and Security architecture CI are pending; no runtime result is claimed yet.


## 2026-10-25 — FS-30 verification and FS-31 replay-write regression

- FS-30 code/test head `5aa0569a24093b11aee7685c7f3f136f02aaaded` passed [Build/boot-test #8590](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40173503632) and [Security architecture #8126](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40173503601). The log contains four ProsenjitFS self-test markers and two each of the LBA-boundary and ATA/MBR persistent-mount milestones, covering ISO and native BIOS runs.
- Added FS-31: committed unlink interrupted after commit flush, second replay home-write fails, power loss discards the partial volatile replay, next mount must replay the entire transaction and pass integrity.
- FS-31 exact-head Build/boot-test and Security verification are pending; prior FS-30 results are not presented as verification of the new source/test head.


## 2026-10-25 — FS-31 exact-head verification

- Code/test head `73bff7fe8aad278e04f08ee7594b901bb11da6f9` passed [Build/boot-test #8593](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40173866752) and [Security architecture #8129](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40173866715).
- The Build job completed toolchain verification, DML tests, ISO compilation, block-init diagnostic, ISO QEMU boot and native BIOS QEMU boot.
- Captured logs contain four ProsenjitFS format/mount/allocation/journal/recovery self-test markers, two native LBA-boundary diagnostic markers and two ATA PIO -> MBR -> ProsenjitFS persistent-mount markers; no compiler `error:` entries.
- FS-31's injected second home-block write failure during committed journal replay returned EIO; after simulated power loss, retry mount completed the committed unlink and integrity checks passed in the self-test.
- This is deterministic mock-device/QEMU evidence only; physical-device power-loss certification and general concurrent-mutation safety remain unverified.

## 2026-10-27 — Workflow backlog audit (evening runs)

- Audited the available exact-commit workflow records for the recent Security Control Center work. Current known PR #269 head from the prior handoff is `a380f268d691d04bbf54cc5c4c0db9d84ae79f98`.
- **PASS (limited scope):** Security architecture run [#8298 / run 40484817442](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40484817442) completed successfully for the queried commit. Its steps were checkout and the security architecture contract validation; this is not a kernel build or runtime test.
- **CANCELLED / not verified:** Build and boot-test run [#8762 / run 40484817506](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40484817506) was cancelled. The available job summary contains no executed steps, so it does not establish a compile, ISO boot, native BIOS boot, or filesystem test result. Do not classify this as a source-code failure without a failure log.
- Historical comparison only: commit `e2102a018b166d4bfd3c9819de6190effe5c652b` has successful Build/boot-test run [#8687 / 40338325240](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40338325240) and Security architecture run [#8223 / 40338325191](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40338325191). These results apply only to that older commit and must not be carried forward as proof for PR #269 or newer heads.
- **Action:** the cancelled build needs a fresh run on the exact current PR head once a runner is available. No automatic rerun was triggered because the run was cancelled rather than failed, and the reported local self-hosted runner is offline. Recheck queued/pending runs and runner availability before treating any current head as verified.
- **Native ProsenjitFS status remains gated:** no new evidence from this audit establishes scheduler-aware mutex/block-wakeup correctness, general VFS namespace concurrency, physical-device power-loss durability, or full persistence/crash-recovery certification. Keep those items open/NOT TESTED until exact-head build/QEMU and relevant regression evidence exists.


## 2026-10-27 — rerun exposed SCC protocol-test fixture failure

- Reran the previously cancelled Build/boot-test job [#8762 / run 40484817506](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/40484817506). The rerun executed on self-hosted runner `home`; toolchain check and desktop manager tests passed, but `make security-protocol-test` failed at `tests/security_control_center_protocol_test.c:164`. ISO build and both QEMU boot tests were skipped because the test command exited first.
- Failure cause from source/log review: the test deliberately set the response header's flags field to 1 to verify `SCC_PARSE_BAD_FLAGS`, then reused the same buffer for a positive GET_STATUS payload assertion without resetting the response header. The positive assertion therefore still carried invalid flags; this is a test-fixture setup defect, not evidence that the parser's valid-frame path is broken.
- Fix committed to PR #269 branch `security/scc-u64-timestamp-get-event-guard` as `8ab6d01727e13e0dca11e3468f13c3a5ee59e47f`: reinitialize a valid GET_STATUS response header before writing the payload fields. The updated commit has not yet produced a confirmed workflow result; do not mark the fix passed until exact-head tests run.
- Next verification gate: rerun desktop/DML and SCC protocol tests on the new head, then require ISO build, ProsenjitFS block-init diagnostic, ISO QEMU boot, and native BIOS QEMU boot before claiming build/boot success. Filesystem concurrency and physical-device durability remain separate unverified gates.


## 2026-10-31 — FAT32/exFAT removable-media workstream opened

- Owner clarified that the required compatibility formats are **FAT32 and exFAT only**; FAT16 is not a target. Scope is USB pendrives and external HDD/SSD, not the native/root filesystem.
- Located the existing canonical specification: docs/FILESYSTEM.md. It already defines FAT32 + exFAT as ProsenjitOS 1.0 external providers and requires an end-to-end USB removable-media path. Updated that canonical document with REM-01 rather than creating a duplicate plan/status document.
- Audited include/vfs_provider.h and kernel/vfs_provider.c: current registry exposes only probe/mount/unmount and is not yet a complete VFS filesystem-provider runtime.
- Audited kernel/include/block.h: existing block API has sector size/count and read/write/flush callbacks suitable for a disk-I/O adapter. Partition-scoped integration and USB transport still require verification/implementation.
- Identified ChaN FatFs as the leading candidate for evaluation because upstream documents FAT/exFAT support and a platform-independent disk I/O interface. Linux VFAT/exFAT implementations will be used as behavioral references, not copied blindly.
- No third-party code was imported in this checkpoint. Before vendoring, pin the release, review license/notices and exFAT patent/distribution implications, configure exFAT + LFN/Unicode + required large-LBA support, and ensure FAT16 is rejected by our provider.
- Created branch feature/fat32-exfat-removable-provider from main.
- **Checkpoint status:** audit and implementation sequencing recorded; no runtime FAT32/exFAT support, USB mass-storage support, or physical-drive test is claimed yet.
- **Next:** design the VFS operation bridge and provider mount lifetime before integrating the external library.


## 2026-10-31 — repository-wide implementation guidelines added

- Audited the repository root and documentation index; no existing root `AGENTS.md`, `CONTRIBUTING.md`, or equivalent single contributor/agent rulebook was found.
- Reviewed the project README, architecture, roadmap, security model, filesystem specification, and existing debug-log conventions before drafting the rules.
- Added root `AGENTS.md` covering read-before-change workflow, architecture boundaries, upstream research and licensing, security/correctness, implementation discipline, exact-head testing, documentation/logging, PR/merge gates, and evidence-based status reporting.
- Added a README link so human contributors and coding agents can discover the guidelines.
- Changes are documentation-only and committed on `feature/fat32-exfat-removable-provider`; they do not implement FAT32/exFAT runtime support and do not alter kernel code.
- Verification: fetched the newly created file and README update through GitHub after commit. No build or test was run because no source code changed.
- Commits: `e83b4ff4be70fc2727b454c3c50a7584b7a17695` (AGENTS.md), `4566f42d374ae561aaea67719d23eaf6e71dda7d` (README link).
- Next: resume FAT32/exFAT work by inspecting the provider/VFS operation and mount-lifetime contracts under these guidelines.


## 2026-10-31 — FAT provider mount-lifetime foundation implemented

- Started source implementation on `feature/fat32-exfat-removable-provider` after auditing the provider registry and VFS mount lifecycle.
- Extended `include/vfs_provider.h` with an atomic active-mount count and explicit acquire/release API. Documented that provider registry membership changes remain externally serialized until a registry-wide synchronization primitive is implemented.
- Updated `kernel/vfs_provider.c`: unregister now refuses providers with live mount pins; a high-bit state closes new pin admission during unregister; acquire/release use atomic compare-exchange and reject unregistered providers, overflow, underflow, and unregistering state.
- Extended the registry self-test to exercise pin acquisition, busy unregister, balanced release, underflow rejection, successful unregister, and stale acquire rejection.
- Exact source commit: `924051a8b15853823a0a642d8584a55540dd96c4`. Header declaration/contract clarification and canonical filesystem milestone documentation were committed separately; see the branch history.
- Verification: fetched the edited source and header from GitHub and inspected the changed functions and self-test. No workflow run was associated with the source commit at the time of check. No compiler, unit test, QEMU, or hardware test has yet been run; the self-test is added but not yet executed.
- **Important limitation:** this API is not yet connected to the VFS mount/unmount path, so it does not yet establish live provider pinning for actual mounted filesystems. Registry-wide concurrency is also not solved. Do not claim FAT32/exFAT support.
- Next: design and implement the provider-to-VFS operations bridge and mount lifecycle integration; only then add the selected FAT32/exFAT library and its disk adapter.


- Follow-up self-test hardening: adjusted the pin test to work both when the registry has spare capacity and when it is already full. With an existing provider, the test pins it and confirms unregister returns busy without removing it; with an empty registry, it uses a temporary provider and verifies the complete unregister lifecycle. Commit: `ba8d2437d8a509974df5bfb2d9444c0f0413b031`.
- Re-fetched the final provider source, header, filesystem specification, and debug log from the feature branch. The pin API and full-registry-safe self-test are present. No GitHub Actions run was associated with the latest source commit at verification time; compilation and execution remain unverified.


## 2026-10-31 — provider-to-VFS mount lifecycle bridge

- Inspected `vfs_mount_init`, `vfs_mount_partition`, `vfs_mount_activate`, `vfs_mount_deactivate`, provider registry callbacks, block/partition interfaces, and build source inclusion.
- Found that the previous provider ABI had no separate durable sync phase and did not associate a live mount with its provider. Directly tearing down a provider-owned mount could therefore bypass flush and provider pin release.
- Bumped provider ABI to `0x00020000`; added required `sync` callback; added `pros_vfs_provider_mount_device()` and `pros_vfs_provider_unmount_device()`.
- Added `mount->provider` ownership, guarded provider-specific deactivate/abort paths, and made ordinary `vfs_mount_deactivate()` reject provider-owned mounts. The bridge flushes before teardown, preserves provider-private state until post-root cleanup, and retains the provider pin if cleanup must be retried.
- Updated provider registry self-test callback table for ABI v2. No concrete FAT provider or storage probe selection is wired yet.
- Latest implementation commits in this milestone: `8ff0159c37d39eb90859b6534e8e945031ce2336` (provider ABI v2), `4e10e12c18dc02ea31ae38bd446b9ffacce1fb06` (mount ownership field), `081084283bd9c8bd98e43dcdb09804814344b6ab` (provider-aware VFS teardown), `c86dc866afc8388a9d168812f0b0cda98842cbf5` (rollback declaration), `90e5bc7f52e46779794219658ecadf978c235ab2` (guarded rollback), `4a30bf70f5b2e3832b0555170c29c50bf215a1f6` (provider bridge APIs), `cab2993555c4e29e680d6379d32dfb2703d02e79` and `cf8704a509ae624da703a9b9b42ae44993ae58ce` (provider state preservation across cleanup).
- Verification remains source-level only. The GitHub Actions workflow has not been run for this work; no compiler/test/QEMU/hardware pass is claimed. Next, review and harden the bridge contract, then add focused lifecycle self-tests before connecting storage discovery and a FAT provider.


## 2026-10-31 — provider probing connected to partition discovery

- Added `pros_vfs_provider_probe_device()` with a required-capability mask and explicit `NO_MATCH` result so ordinary format mismatch is distinct from I/O/validation errors.
- Extended filesystem type and storage volume metadata to represent a provider-backed volume and retain its parent block device, partition view, and selected provider.
- Updated `pros_storage_discover()`: after native ProsenjitFS returns unsupported, it probes registered providers but accepts only providers declaring `PROS_VFS_PROVIDER_PARTITION_AWARE`. No registered match preserves the existing no-volume behavior.
- Added `pros_storage_mount_volume()` and `pros_storage_unmount_volume()` wrappers around the provider mount lifecycle bridge.
- Source commits: `429a05d4020259ca87b486e74056563834e64e09` (probe API), `04c84832143321495eb4f504651516c168d5f408` (storage volume metadata), `6ebaf8ef0157aab027e9df881d68baa1e1659bbc` (provider filesystem type), `e6d45d1feaf44d94836d2e7d20b6425d3ccfcca3` (probe dispatch), `7bdc0b1b83a2951ac3cca9c36a4e7af18e24107f` (storage discovery and mount), `13a57020193ee51abcf4d009275adc6d0fe4a2ef` (required capability filtering), `bc4897ace7ee4fecf288aa1cde6a90c4cbb5a7f6` (filter implementation), `4692d0041b04a0a857bb5ab2f15dbe23f6433789` (unmount API), and `7f45544e3439919b104aeab63edc942050d16c19` (unmount implementation).
- Verification: files re-fetched from the feature branch after edits. No build, self-test execution, QEMU boot, or hardware test has been run. No FAT provider is registered, so FAT32/exFAT volumes remain unsupported.


- Storage lifetime review found that `partition_device_init()` stores the view address in the block-device private-data pointer. Copying the stack-local partition view into `pros_storage_volume` would leave that pointer dangling. Updated discovery to initialize the view directly in its final volume-array slot after copying partition metadata; documented stable-address ownership in `kernel/include/storage.h`. Fix commit: `fa639c33b945eca2876208adeb9205a53ed39cf3`.

- Added an explicit provider-object lifetime constraint: provider objects and ops tables must have boot/static lifetime because the current registry has no discovery-reference or dynamic module-unload protocol. Unregister only removes registry visibility and must not be treated as safe memory reclamation while volume records may retain provider pointers.


- Lifecycle review found that the legacy `vfs_mount_init()` and `vfs_mount_partition()` preconditions did not reject an inactive mount whose provider cleanup callback was still pending. Reinitializing it could discard the provider association and leak its live-mount pin. Both entry points now reject any non-NULL `mount->provider`; commit `78b88c464a646e28dcc9a2864d59957ce95ac452`.


- Enforced the provider `PROS_VFS_PROVIDER_READ_ONLY` capability in the mount bridge: the mount callback receives read-only mode and the VFS mount is forced read-only even if the caller requested write access. Commit `09b8a7149e4fd850262bba40c6ba953ded73b7eb`.

- Follow-up: the bridge also forcibly preserves a caller-requested read-only mount mode even if a provider callback accidentally clears the mount flag. Commit `f61e0824ca79e89034fa3e9ff6e51f5ae6bff152`.

- Added synthetic provider bridge lifecycle self-test covering mount activation, sync failure preserving the live mount, direct deactivate rejection, cleanup failure/retry, and balanced pin release. Provider ABI validation now independently rejects a missing sync callback. Source commits: `9eaeb91c2480b57693645830e85396c33425d95b` and `cc3638ca6b4ef883734c12c400d3ae31f277d4d6`. Tests are added but not yet run.


## 2026-10-31 — FatFs R0.16 import, disk adapter, and FAT32/exFAT provider

- Researched the official ChaN FatFs docs and upstream patch notes. Selected the Zephyr FatFs mirror at pinned commit `4f60a12c58c3de4246857ad87c40239ecd93349b` because it carries R0.16 patch-2 and documents the 2026 security fixes/local hardening. Original R0.16 is not imported unpatched.
- Vendored `third_party/fatfs/ff.c`, `include/ff.h`, `include/diskio.h`, `include/ffconf.h`, `option/ffunicode.c`, `UPSTREAM.md`, and `UPSTREAM_README.md`. The original source notices remain in upstream source files. Upstream blob SHAs are recorded in `UPSTREAM.md`.
- Added `kernel/fatfs_disk.c` and its public header: partition-local block binding, read-only enforcement, range checks, sector count/size, block-size and CTRL_SYNC. Reused the in-flight-safe `kernel/fatfs_disk.c` adapter and its self-test; the temporary duplicate adapter was removed. The build also includes `kernel/fatfs_libc.c` for the freestanding string primitives required by FatFs.
- Added a concrete `fat32-exfat` provider with FAT32 geometry probing, exFAT signature probing, final FatFs format classification, VFS mount lifecycle, directory/file operations, per-open FIL state, and read/write/truncate paths. FAT12/16 are rejected; no format API is enabled.
- Added optional per-open VFS callback and 64-bit read/write operations; removed the global 4-GiB seek/truncate ceiling only for VFS file-op tables that provide the 64-bit callbacks. Added a boot self-test for wide offsets while retaining the legacy callback overflow guard.
- Added boot self-test calls and CI serial-log markers for the disk adapter, provider registration, and 64-bit VFS tests.
- Notable commits: FatFs core `baac6827e7ed81d2bae1b51bbe02809bbe8dff6b`, Unicode tables `3fd186ccfc46fab41db4ce4e7fc2f385ca9afe1f`, config/provenance `251adc6e3a0fd3281fab32244890ee0a9b6c286d` / `66f382fa78a5e5f507194d6a25ce2e5e9e8af6b0`, disk adapter source `e838c8f0ef266989608ca7548ce01df9725fedc0` (in-flight I/O pinning and unbind safety), VFS wide callbacks `39b85793d2bbbc73112c3c03fe6ba3934ba5dfab`, VFS wide-offset test `312040d9aeb388607ec1e2abebd7582337b478ee`, provider source `8c5622fbf82bba2a6bf2f24b3982e3d4f6ea15fd`, provider hardening `24566934784f1c5c2544cc848a0c6f1a582463a2`, build integration `258c48a728f88efe5bc551ed6ade59ed3fc261c0`.
- Source-level re-fetch verification confirms the vendored source/config, provider code, disk adapter, VFS 64-bit callbacks, build object list, and CI markers are present. No compiler, QEMU, fixture, or hardware pass is claimed. A draft PR is needed to trigger the repository's self-hosted pull-request build workflow.


## 2026-10-31 — FatFs duplicate-object and disk-adapter correction

- Build audit found duplicate compile/link entries: `ff.c` and `ffunicode.c` were each compiled twice, and both `fatfs_disk.c` and `fatfs_diskio.c` exported the same FatFs disk-I/O and bind/unbind symbols.
- Removed duplicate FatFs compilation and switched the build, provider, and boot self-test to the single in-flight-guarded `fatfs_disk.c` adapter. This adapter prevents unbind while disk I/O is in flight; the competing unguarded adapter source/header were removed.
- Commits: build de-duplication `a53b816c5ed9efb66607110345cef1a000771aa1`; provider adapter selection `a89625452bf80a257339b701876c18fdd88ea159`. The build/kernel adapter switch was also committed on the same feature branch.
- Re-fetched build script, kernel call site, and provider source to verify there is one disk adapter, one FatFs core object, one Unicode object, and matching API names. This is source-level verification only; no compiler or QEMU result is claimed.


- Extended `pros_fatfs_provider_selftest()` beyond probe-only coverage with a synthetic FAT32 BPB and sparse in-memory block device. The fixture exercises the real provider/VFS bridge: mount, create, write, read, truncate, directory enumeration, sync/unmount, read-only remount, and persisted readback. Existing probe tests separately cover FAT32 geometry, FAT16 rejection, exFAT geometry/bounds, and read-error propagation. This fixture is wired into the boot self-test but has not yet been compiled or executed.
- Updated the boot serial marker and both BIOS/GRUB QEMU workflow assertions to require the provider mount/I/O/remount self-test marker.


- Configuration audit found a redundant root-level `third_party/fatfs/ffconf.h` alongside the authoritative `third_party/fatfs/include/ffconf.h`. FatFs includes `ffconf.h` relative to its own include directory, so the root copy was not selected by the current compiler include order and could mislead future maintenance. Removed the stale duplicate; `third_party/fatfs/include/ffconf.h` remains the sole active configuration. Commit: df67b43540f5de6d5289001354b4096f8055fca0. Source-level path audit only; build/boot validation is still pending.


## 2026-10-31 — REM-09: Use upstream FatFs for filesystem identification

- User reiterated that FAT/exFAT filesystem implementation must not be handwritten; reuse and assemble mature upstream code to reduce development time and parser bugs.
- Replaced custom BPB/VBR arithmetic and exFAT boot-sector parsing in `kernel/fatfs_provider.c` with a read-only temporary `f_mount()` call through the pinned FatFs disk adapter. The provider accepts only `FS_FAT32` and `FS_EXFAT`, rejecting FAT12/FAT16 after upstream classification.
- Removed the custom parser's synthetic probe tests. The existing integration fixture still verifies the actual provider probe and FatFs VFS read/write path; it is not yet executed.
- Added the vendor root to `scripts/build.sh` include paths. The authoritative config remains `third_party/fatfs/include/ffconf.h`.
- Commits: probe delegation `8f2cfa2d19ee641627078da23a29e7e17c2cbeb3`; forward declaration fix `d98aa6ce3212c91017ad5371a4e0c8779f7251e9`; build include path `8fe7bf924c613c1692d5a972fcace4181650bac4`.
- Verification: re-fetched edited source and confirmed parser removal, upstream `f_mount()` probe, FAT32/exFAT type allow-list, and include path. GitHub Actions run for the latest head was queued at the time of this log update; no compile/test/boot success is claimed.
- Safety note: upstream documentation identifies security fixes and exFAT licensing considerations. Continue pinning source and review patch provenance; do not advertise the feature as bug-free.


- Stack-safety review found the kernel's static thread stacks are 4 KiB. Moved the 4 KiB probe sector and 4 KiB VFS path buffers out of provider callback stack frames into provider-owned static scratch, protected by the same fail-fast global FatFs gate. Reworked lookup/create/mkdir/remove/rename/readdir/metadata/open/probe paths to use those buffers only while holding the gate. Also restored probe self-tests for FAT16 rejection, valid exFAT geometry, out-of-range exFAT volume length, and disk-read failure. Source commits: `cc633deed488eca2a5420696168d2f5e1c39f4be`, `154ebf081b2852c8c686fc2e7620bb51845d5f6f`, and `e86ab14cb54d4345f15823d0650765bed02549e7`.


## 2026-10-31 — REM-10: Remove handwritten FAT/exFAT probe parser

- Review of the actual branch source found that `kernel/fatfs_provider.c` still contained a local FAT32 BPB and exFAT VBR parser, despite the REM-09 note claiming probe delegation had already landed. The earlier status note was therefore not accurate for the branch head.
- Replaced the hand-written format parser with a read-only temporary `f_mount()` through the pinned, patched ChaN FatFs implementation. The provider now accepts only FatFs classifications `FS_FAT32` and `FS_EXFAT`; FAT12/FAT16 and other formats are rejected by the provider boundary.
- The probe binds the candidate block device read-only, serializes FatFs access, always detaches the temporary FatFs work area before releasing it, and preserves the slot/binding if detach or unbind fails rather than risking reuse of live state.
- Removed the obsolete custom endian/geometry probe path and its synthetic parser-only FAT16/exFAT geometry tests. Probe self-tests now cover upstream FatFs recognition of the FAT32 fixture, rejection of invalid media, and distinction of block I/O failure. The end-to-end FAT32 VFS mount/read/write/remount fixture remains.
- Commit: `4b26184496baf187bd81986ada4ec6765e6a8c48`.
- Verification at log time: source edit committed to the feature branch. Compiler, QEMU, CI and physical-media tests have not yet been confirmed on this commit. No FAT32/exFAT runtime or USB hardware success is claimed until exact-head workflows and device tests pass.


## 2026-10-31 — REM-11: Exact-head CI and PR review recheck

- Re-fetched the FAT32/exFAT provider source from `feature/fat32-exfat-removable-provider`; current probe source is still delegated to the pinned patched FatFs `f_mount()` path and no handwritten BPB/VBR parser symbols remain in that probe.
- Rechecked build integration: `kernel/fatfs_disk.c`, `kernel/fatfs_provider.c`, `third_party/fatfs/ff.c`, `third_party/fatfs/option/ffunicode.c`, and `kernel/fatfs_libc.c` are each compiled and linked by `scripts/build.sh`.
- Rechecked boot self-test call sites and required serial-log assertions for the block adapter, VFS 64-bit file I/O, and FAT32/exFAT provider mount/I/O/remount tests.
- Rechecked PR #356: no review submissions and no inline review threads are currently present.
- Exact implementation commit `4b26184496baf187bd81986ada4ec6765e6a8c48` still has Build workflow run `41204948111` pending/queued and Security workflow run `41204948117` queued. Both jobs currently return empty step lists; no compiler output, boot log, or passing conclusion is available. No CI success is claimed and the draft PR is not merged.
- Remaining verification gates: obtain runner execution and inspect exact-head build/boot/security results; validate a valid exFAT image separately if retaining exFAT scope; exercise physical USB mass-storage media only after a USB MSC host driver exists. The existing synthetic fixture is not evidence of physical-device support.


## 2026-11-01 — FAT32/exFAT regression verification and documentation reconciliation

- Reconciled the canonical filesystem status with the merged FAT32/exFAT work. Updated the compatibility-provider status to distinguish deterministic fixture coverage from physical removable-media support.
- PR #362 merged as `19a431f79f3881a350714db98c98ef89228e5cac`; exact head `9a51453c63144bf9595c9862a01a2b2a2825c150`. Build/QEMU run #41232057012 and Security run #41232057015 passed. Added FAT32 block-read failure propagation/recovery coverage.
- PR #363 merged as `1c34a8a01b5d041062616614e9ab94b652749331`; exact head `2cc284b94809648b5fd3a7eaa21d30811e54cd23`. Build/QEMU run #41230977675 and Security run #41230977700 passed. Added fragmented exFAT allocation-bitmap rejection coverage.
- PR #364 merged as `da434cb818461fe6df983f530152fd749d49755d`; exact head `ca704dbe9ebd7273ef9cb06f34ca56b8c1f58c45`. Build/QEMU run #41232663531 and Security run #41232663522 passed. Added valid exFAT file create/write/seek/readback/close/reopen/readback/unlink coverage.
- Verified PR #364 is closed/merged and that `main` points to merge commit `da434cb818461fe6df983f530152fd749d49755d`.
- **Not tested / not claimed:** USB Mass Storage BOT/SCSI, physical USB device discovery, physical pendrive/HDD/SSD I/O, hotplug/surprise removal, and hardware-safe unmount. Dedicated exFAT Unicode/directory/large-file coverage and a wider corruption/fault-injection matrix remain outstanding.
- Next action: add at least two focused regression PRs for exFAT directory/Unicode/large-file behavior and FAT32/exFAT malformed-chain/fault-injection behavior; continue to merge only after exact-head Build/QEMU and Security checks pass.


## 2026-11-01 — PR #378 merge and FAT32/exFAT status reconciliation

- PR #378 (FAT32 corrupt directory-entry start-cluster regression) merged to `main` as `353d147392e98fe5dc92bc4080447148fe07d4a7`; exact PR head was `39065cf6b6a27186c47203f8199e4ac04cd01b66`.
- Exact-head Build/QEMU run [#41280875046](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/41280875046) passed all steps: toolchain/desktop validation, ISO build, ProsenjitFS diagnostic, ISO QEMU boot, and native BIOS QEMU boot. Exact-head Security run [#41280875033](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/41280875033) passed.
- The regression locates the actual `DIRENT  BIN` 8.3 short entry in the FAT32 root directory, replaces its start-cluster high/low words with reserved cluster `0x0FFFFFF0`, requires the first data read to return `PROS_VFS_ECORRUPT`, restores both on-disk and active FatFs sector-window bytes, closes/unmounts, then remounts and verifies the original payload.
- Rechecked earlier FAT32/exFAT PR states and exact-head CI: PR #366 merged (`63fe1d7a63e33347567715a8c3f17e5507802a72`), Build #41238120705 and Security #41238120765 passed; PR #369 merged (`f20924ab9d580ee367480abb24de60d227855478`), Build #41274413136 and Security #41274413065 passed; PR #372 merged (`19b113df35045eb2f2598c849d11cd5754653e7b`), Build #41278349083 and Security #41278349015 passed.
- Post-merge main workflows for #378 were triggered on commit `353d147392e98fe5dc92bc4080447148fe07d4a7`: Build/QEMU run #41283460414 and Security run #41283460556. At the time of this log update they were still in progress/queued; no post-merge main pass is claimed yet.
- Canonical `docs/FILESYSTEM.md` REM-12 was reconciled: #366/#369/#372 are merged and verified, #378 is merged and verified on its exact PR head, and the remaining limitations are explicitly separated from synthetic-media evidence.
- Remaining work: exFAT file-cluster allocation-bitmap/FAT-chain inconsistency coverage; further FAT32 directory metadata corruption cases; torn-metadata/power-loss recovery; active-I/O removal; and real USB host-controller, enumeration, DMA, BOT/SCSI integration, hotplug, and physical-device validation. Open PR #377 is only the BOT/SCSI class transport layer, not a USB host driver.


## 2026-11-02 — Bounded read-only xHCI runtime/interrupter accessors

- PR #411 was verified on exact head `fdc9b77f0c3054df81b73c95275d84049b1d10c6`: Build/ISO QEMU/Native BIOS QEMU run #41400534898 and Security run #41400534853 passed. It was squash-merged as `8de68c4ea8f850eb5da9a45081032c1ab59f7108`.
- Started the next isolated xHCI step on branch `feature/xhci-bounded-runtime-accessors`, based on that merge commit.
- Added read-only MFINDEX, interrupter 32-bit (IMAN/IMOD/ERSTSZ), and interrupter 64-bit (ERSTBA/ERDP) accessors. Access is gated on initialized + reset-complete controller state, validates the complete advertised runtime window, checks interrupter indices and register-offset allowlists, and uses 64-bit offset arithmetic before MMIO access.
- Added synthetic self-tests for valid reads, both interrupter indices, 32/64-bit register offsets, invalid index/offset/null output, reset gate, and runtime BAR bounds.
- Changed files: `kernel/usb_xhci.c`, `kernel/include/usb_xhci.h`. Source update commit: `2f5dec38b62b00cdc4b320d30512f33518c3931b`; header update commit: `9589ae8d93e2bf6ec720b55be30bf4331efea3dc`.
- **Verification state:** implementation committed to the feature branch; no local build or hardware test has been run. Exact-head CI and logs are still required. This is read-only register access only: no ERST programming, event-ring DMA programming, interrupt enabling, doorbell writes, PCI bus mastering, or device enumeration.
- Next action: inspect the full diff, open a draft PR, then require exact-head Build/ISO QEMU/Native BIOS QEMU and Security checks before considering it ready.


## 2026-11-02 — PR #413 implementation: bounded single-segment xHCI ERST builder

- Added a one-entry Event Ring Segment Table descriptor and initializer using caller-owned DMA descriptors.
- Validates allocation tokens, virtual/physical alignment, allocation and requested sizes, 16-bit segment TRB count (4..65535), and physical-address overflow before writing the table.
- Writes the segment base, TRB count, and zero reserved field, then publishes with a release fence.
- Synthetic tests cover a valid segment, too-small/too-large counts, undersized event DMA, misaligned event DMA, and invalid table allocation metadata.
- No xHCI MMIO register programming, PCI bus mastering, interrupt enable, or device enumeration is performed. Exact-head CI is required before merge.


- First Build attempt failed at compile time under `-Werror=type-limits`: the `uint32_t event_trb_count > UINT64_MAX / 16` comparison is impossible. Removed the redundant check; the 16-bit ERST field limit (4..65535) already bounds the multiplication safely. Awaiting exact-new-head CI rerun.


## 2026-11-02 — xHCI event ring dequeue helpers (rebased after ERST merge)

- Rebased this isolated implementation on main after PR #413 merged as `76f8151612cda5817c6005321d8455d8d2844ead`; this avoids validating an old-base branch.
- Added software-only ERDP value calculation for the current dequeue index, including EHB bit, with initialized-state, ring pointer, entry-count, index, alignment, and overflow checks.
- Added TRB event-type extraction and completion-code decoding for Transfer Event and Command Completion Event only.
- Added synthetic tests for initial/advanced/wrapped ERDP, EHB bit, event type and completion code, unsupported event type, and null arguments.
- No ERDP MMIO write, interrupt enabling, DMA programming, PCI bus mastering, or device enumeration. Exact-head Build/ISO QEMU/Native BIOS QEMU and Security checks are required.


## 2026-11-02 — USB MSC bulk endpoint packet-size validation (rebased)

- Recreated this change on current main after PR #415 merged as `e03356fd9c0bac390b11b5c39bf1a5501369d075`, so the new CI run covers the latest integrated xHCI event-ring code.
- Selected MSC bulk endpoint wMaxPacketSize is now limited to defined values 8, 16, 32, 64, 512, or 1024 bytes; reserved high bits and invalid endpoint attributes remain rejected.
- Added negative tests for 65-byte and zero-byte values and positive tests for 512-byte and 1024-byte values.
- Descriptor validation only; no USB transfers or hardware enumeration. Exact-head Build/ISO QEMU/Native BIOS QEMU and Security checks are required.


## 2026-11-02 — Bounded multi-segment xHCI ERST construction (rebased)

- Recreated the multi-segment ERST builder on current main after PR #417 merged as `ac8e1629b4ff1249a40a989bf2ae0fdf456242bd`.
- Supports 1..8 caller-provided event-ring DMA segments; validates table capacity/alignment, segment allocation metadata, 64-byte physical/virtual alignment, 16-byte TRB sizing, minimum 4 and maximum 65535 TRBs, and allocation bounds before writing.
- Populates segment base/count/reserved fields and publishes with a release fence.
- Tests cover two valid segments, zero/excessive segment count, malformed and over-limit segment size, and undersized table. The first QEMU run exposed an incorrect undersized-table fixture (64 bytes was enough for two entries); corrected it to one entry of capacity.
- Software table construction only; no ERST register programming, interrupts, PCI bus mastering, or device enumeration. Exact-head CI required.


## 2026-11-02 — USB standard descriptor length and configuration attribute validation (rebased)

- Recreated this descriptor parser hardening on current main after PR #419 merged.
- Require exact standard configuration/interface/endpoint descriptor lengths (9/9/7 bytes) and enforce mandatory configuration bmAttributes bit 7 with reserved low bits clear.
- Added malformed configuration attributes and interface/endpoint length tests. Descriptor validation only; no USB transfers or hardware enumeration.


## 2026-11-02 — xHCI ERST DMA range overlap hardening (rebased after PR #421)

- Reapplied overlap checks on current main after PR #421 merged, avoiding the stale-base conflict in the earlier draft.
- Rejects overlap between the ERST table and every event segment, and pairwise overlap among event segments, before writing any ERST entries.
- Uses a subtraction-based overlap predicate to avoid end-address addition overflow; each range is separately validated for size, alignment, and physical-address overflow before comparison.
- Synthetic tests cover segment-to-segment overlap, table-to-segment overlap, and a physical range that would overflow the address space.
- No controller register writes, interrupts, PCI bus mastering, or device enumeration. Exact-head Build/ISO QEMU/Native BIOS QEMU and Security checks required.


## 2026-11-02 — xHCI Command Completion Event reclaim helper

- Added software-side handling for Command Completion Event TRBs.
- Requires event type 33, a 16-byte-aligned command TRB pointer, a nonzero completion code, and the exact next outstanding command-ring dequeue address.
- Reclaims one command-ring entry only after all event checks pass; completion code is returned only on success.
- Synthetic tests cover success, empty ring, wrong event type, misaligned/wrong command pointer, and invalid zero completion code.
- No interrupt dispatch, controller MMIO, doorbell writes, PCI bus mastering, or device enumeration.


- First QEMU attempt failed in the combined xHCI ring self-test: the new command-completion test reused `command_dma` after an earlier negative test intentionally misaligned its physical address. Isolated the completion test with its own aligned DMA fixture; rerun exact-head CI before considering merge.


## 2026-11-02 — PCI bus-master permission control

- Added separate `pci_enable_bus_master` and `pci_disable_bus_master` operations.
- Both update only the PCI Command MASTER bit and preserve I/O and memory decoding bits; the existing combined enable helper now uses the shared update path.
- Kept PCI Status's upper write-one-to-clear halfword zero on command writes.
- Added pure command-bit transformation tests for enabling/disabling MASTER while preserving unrelated command bits.
- This adds the recovery/teardown primitive needed before later xHCI start/stop work; no device is enabled by this change itself.


## 2026-11-02 — xHCI multi-TRB TD packet-count correction

- Rebased the multi-TRB transfer TD work onto current main after PCI bus-master permission controls landed.
- Corrected Normal TRB TD Size to represent packets remaining after the current TRB, calculated from the endpoint maximum packet size and saturated at the 5-bit field maximum of 31.
- Require a valid endpoint maximum packet size (1–1024 bytes), validate transfer-ring indices/cycle state, and retain bounded TD/ring capacity checks.
- Added a negative test for missing packet size and a multi-TRB test that verifies an eight-packet remainder rather than a TRB count.


## 2026-11-07 — Cross-platform compatibility architecture and implementation guide

- Added docs/COMPATIBILITY-FIRST-IMPLEMENTATION-MODEL.md as the master entry point for Linux/POSIX, Windows application, shared compatibility-service, and later driver-compatibility work.
- Defined the native-kernel/security boundary and six-layer architecture; clarified that Linux .ko and Windows .sys are not directly loadable as native ProsenjitOS kernel drivers.
- Specified separate per-process Windows HANDLE and Linux FD tables backed by native typed objects/capabilities; defined distinct Windows/Linux VFS namespaces; documented capability-controlled shared-memory IPC and safe buffer lifetime requirements.
- Added process/thread and separate SEH/signal semantic requirements, plus a warning that the illustrative shortened IRP structure and raw physical-address UserBuffer mapping are not a valid WDM implementation.
- Added dependency-ordered phases, source-audit checklist, exact-head acceptance gates, compatibility matrix requirements, and a reusable coding-agent task prompt.
- Linked the master guide from README, AGENTS.md, ROADMAP.md, PROJECT-STRUCTURE.md, V2-UNIFIED-APPLICATION-RUNTIME.md, and DRIVER-MODEL.md.
- Documentation-only change. No source code, build, QEMU boot, hardware, or runtime compatibility tests were changed or executed by this documentation update. Exact-head CI verification remains required before merge.


## 2026-11-08 — Compatibility architecture expansion

- Extended the compatibility master guide with a microkernel-oriented migration boundary, PMM/VMM invariants, measured fast-IPC acceptance, separate Linux ELF/syscall and Windows PE/DLL/API paths, per-process DLL redirection policy, unified internal fault events with separate SEH and signal adapters, isolated driver hosts, watchdog/recovery, and class-specific fallback behavior.
- Expanded DRIVER-MODEL.md with per-driver address-space isolation, capability/DMA/interrupt constraints, supervisor/watchdog recovery, and explicit degraded-mode/fallback policy.
- Expanded the Version 2 application runtime with separate ELF/Linux and PE/Windows execution contracts, DLL resolution/redirection, guest-specific exception semantics, and runtime acceptance gates.
- Expanded ROADMAP.md with dependency-ordered, unchecked implementation tasks for kernel/user boundary verification, IPC, compatibility runtimes, exception handling, driver isolation and fallback testing.
- Documentation-only change. No kernel, driver, loader, syscall, memory manager, IPC or device implementation was changed. No build, QEMU, hardware or runtime test is claimed by this entry. All new requirements remain planned until source changes and exact-head tests demonstrate them.


## 2026-11-08 — Per-thread TSS RSP0 ownership foundation

- Added TSS RSP0 setter/getter assembly accessors and scheduler integration for the selected thread's owned high-half kernel stack.
- Added rollback restoration after failed address-space switches, bootstrap-stack restoration when the current thread is detached/terminated, and a reap guard for stacks still published as TSS RSP0.
- Added required ISO/native BIOS boot markers for setter validation, scheduler stack switching, CR3 rollback, and active-stack reap refusal.
- The source head `c6561bcb709f58463fce4c05c4c89f89f0e949e5` passed Build/boot run #9933 and Security architecture run #9430. The subsequent documentation-only updates on this branch require exact-head CI refresh before merge.
- Limitation: `INT 0x80` remains on shared IST1; CPL3 RSP/SS frame handling, scheduler-created user threads, and CPL3 timer preemption remain unimplemented.


## 2026-11-08 — Per-thread CPL3 syscall entry (PR in progress)

- Changed IDT vector 128 from shared IST1 to IST=0 so CPL3 syscall transitions use the scheduler-published TSS RSP0 stack.
- Adjusted the ISR stack layout and SysV call alignment for the five-word CPL3 hardware IRET frame plus 15 saved GPRs.
- Added a runtime guard in `syscall_dispatch()` that checks the live C stack pointer is inside the current thread's owned kernel stack, verifies the TSS RSP0 matches that stack's top, and validates user privilege bits in the saved CS/SS plus a non-zero lower-half user RSP.
- Added an exact serial milestone required by both ISO and native BIOS QEMU workflows.
- This is a narrow entry-stack conversion. It does not add a general CPL3 saved-frame type, a scheduler-created user thread, a spawn/exec syscall, or timer preemption. The saved CPL3 frame is still retained by pointer; its RSP/SS fields are not yet represented in the common scheduler frame contract.
- Exact-head verification: Build and boot-test run #9941 and Security architecture run #9438 both passed on `0733dbf87f5527b45e96bd4778434ec529daa59a`. ISO and native BIOS QEMU serial logs both contain the CPL3 per-thread RSP0/five-word-frame milestone and the syscall dispatcher ABI/policy self-test milestone. The QEMU sessions ended at their configured timeout after reaching the required boot milestones (exit status 124), as expected by the workflow.


### CI regression correction — in-kernel synthetic dispatcher frames

- First QEMU run exposed that the new entry validator was also applied to `syscall_selftest()`, which intentionally calls the dispatcher directly with a synthetic all-zero frame.
- Updated the guard to apply RSP0 and five-word IRET-tail checks only when the supplied saved CS has CPL3. Kernel-origin/synthetic dispatcher calls continue through the existing ABI/policy tests.
- Exact-head QEMU verification confirms both the kernel synthetic-frame self-test and the real CPL3 syscall-entry validation milestone in ISO and native BIOS boots.


## 2026-11-08 — Explicit scheduler interrupt-frame kinds (implementation in review)

- Added an explicit frame-kind tag for kernel-originated timer frames and user-originated syscall frames. The assembly entry stubs derive the tag from the saved CS privilege level and pass it to the scheduler.
- Extended the shared GPR-prefix structure with the CPL3-only user RSP/SS tail and compile-time offset/size assertions. The timer's synthetic vector/error words remain outside the scheduler frame pointer.
- The scheduler records the frame kind with the saved per-thread frame and validates CS privilege plus the CPL3 SS/RSP tail before accepting a handoff. A malformed frame cannot make a blocked caller fall through to IRET; the scheduler parks it.
- IPC blocked-syscall wakeup now requires a saved USER frame before rewinding RIP and restoring the syscall number.
- Both timer and syscall restore paths continue to use IRETQ; the CPU consumes either the three-word CPL0 or five-word CPL3 tail based on the saved CS privilege level. CPL3 timer preemption is explicitly gated to the no-switch return path and remains disabled until user-thread launch and full user-frame scheduling tests exist.
- Added source-level assembly checks for CS-derived frame-kind propagation in timer and syscall entry. Exact-head warnings-as-errors build, ISO QEMU, native BIOS QEMU, IPC wakeup and security workflows are pending; no runtime pass is claimed yet.
- Follow-up source audit tightened the scheduler contract: saved frames are validated both when captured and immediately before restore, including exact kernel/user selectors, canonical lower-half user RSP, and safe CPL3 RFLAGS (IOPL/NT/VM rejected).
- Invalid or stale frames are failed closed: the affected thread is detached, any IPC waiter is cancelled, and the CPU parks on the bootstrap stack instead of attempting an unsafe IRET.
- Corrected the synthetic first-run kernel frame allocation to reserve only the 18-qword CPL0 layout (144 bytes); the CPL3-only user RSP/SS tail is not allocated for a ring-0 first run.
- Closed a no-successor scheduler edge case: when the interrupted thread has already entered BLOCKED state, an empty/fully-filtered run queue now parks on the bootstrap stack even if its owning process remains runnable; it cannot fall through to IRET and resume the blocked syscall.
- Extended the IPC wakeup regression to reject a kernel-tagged frame, a malformed user SS, and privileged CPL3 RFLAGS before confirming the valid USER frame is rewound and resumed.
- Latest source head `6d436567ddcd645e1bc7f456ddafd8bf269c3cb8`. Exact-head Build and Security workflows have been queued but have not started/completed yet; no pass is claimed. CPL3 timer preemption remains disabled.

## 2026-11-10 — USB MSC registration status reconciled against merged PR #457

- Rechecked merged main commit `9da428d3b1135483e88c74d1cb0c30e421333e3a` and the source paths `kernel/usb_msc.c`, `kernel/kernel.c`, `kernel/block.c`, `kernel/include/usb_msc.h`, and `kernel/include/usb_xhci.h`.
- Confirmed the xHCI bootstrap initializes MSC, obtains the embedded block-device pointer, calls `block_device_register()`, then enumerates the registry and verifies that the same pointer is present before emitting the success marker.
- Confirmed registry self-tests cover duplicate rejection, ordering/lookup, unregister/ENOENT, capacity exhaustion, and freed-slot reuse. MSC self-tests cover busy detach refusal and successful unregister/cleanup.
- Exact post-merge Build/boot-test PASS: [run #9860](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/42080509094), ID `42080509094`, job `127431994644`, on exact merge SHA `9da428d3b1135483e88c74d1cb0c30e421333e3a`, self-hosted runner `home`. BIOS and Native BIOS QEMU logs show USB MSC registry publication (count 1) and BOT/SCSI INQUIRY + READ CAPACITY (524288 sectors, 512-byte sectors).
- Exact post-merge Security architecture PASS: [run #9861](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/42080509726) on the same merge SHA.
- **Status:** USB MSC block-device registration is IMPLEMENTED and QEMU/CI-VERIFIED on merged main. This is not proof of complete physical USB removable storage.
- **Still pending:** xHCI disconnect/Port Status Change integration, DMA quiescence, surprise removal during idle/active I/O, reconnect/re-enumeration, safe physical eject, and physical FAT32/exFAT pendrive tests. No physical hardware validation is claimed.
- The canonical current status is recorded at the top of `docs/FILESYSTEM.md`; historical entries below remain historical and must not override that summary.



## 2026-11-14 — Master Architecture Completion source revalidation

- Audited current `main` at `98ed2f76c5a03fecba38b742423619bfe8238d97`. The source audit was performed at `19a86627a57b75b15f1611650e6da897132b6e42`; comparison confirmed the only subsequent main commit changed `README.md` and `docs/FILESYSTEM.md`, not kernel source. Re-fetched the native process, thread, scheduler, interrupt, PMM, paging/address-space, ELF loader, syscall/usercopy, object/capability, IPC, VFS, driver registry/device broker, PE inspector and NT compatibility sources.
- Confirmed PR #472 is already represented on main by merge commit `05fdcd8561327ca1122626378297edae4be56565`; it is the architecture-documentation baseline only.
- Reconciled the current CPL3 frame implementation: the 20-qword frame carries user RSP/SS, user-originated frames are copied to per-thread storage and validated, and syscall entry uses the per-thread RSP0 stack. CPL3 timer preemption remains disabled and no scheduler-created initial CPL3 frame/general spawn transaction exists.
- Confirmed the native ELF loader supports a bounded static ELF64 ET_EXEC/PT_LOAD profile and rejects PT_DYNAMIC, PT_INTERP and PT_TLS. The native syscall ABI still exposes IDs 1–7 and has no spawn/exec syscall.
- Confirmed Linux runtime, Windows PE execution/Win32 runtime, guest HANDLE/FD tables, guest path namespaces, shared-memory objects, Linux signals, Windows SEH and isolated user-space driver hosts are not implemented on main. Existing PE inspector and NT driver policy code are not executable compatibility runtimes.
- Rechecked open architecture-related PRs. Historical branches #152/#157/#125/#123/#124 are substantially behind current main; do not merge or cherry-pick them without fresh comparison and exact-head tests. PR #137 and #164 remain orchestration/registry scaffolding, not production process launch or installation.
- Current main exact-head Actions status was not available from the PR-triggered workflow lookup in this session; no build, QEMU, host test or hardware test was run here. No pass is claimed.
- Next implementation slice: a single native spawn transaction PR, reusing current process, ELF, address-space, kernel-stack, usercopy, capability and scheduler code. Preserve existing boot-time CPL3 tests and keep CPL3 timer preemption disabled until the new path is proven.


## 2026-11-14 — Authoritative unified OS architecture and dependency sequence consolidated

- Updated `docs/COMPATIBILITY-FIRST-IMPLEMENTATION-MODEL.md` as the single authoritative cross-platform target specification. It now defines the one-OS-authority architecture, separate Native/Linux/Windows ABI paths, guest-specific semantic adapters, native user-space services, microkernel authority boundary, native foundation/HAL and hardware layers.
- Consolidated all competing implementation lists into one Phase 0–10 dependency sequence: (0) specification/source baseline; (1) native microkernel and transactional process execution; (2) native object lifecycle plus separate Windows HANDLE/Linux FD adapters; (3) VFS namespaces, IPC and shared memory; (4) Linux/POSIX runtime; (5) Windows PE loader/DLL resolver; (6) Win32/NT runtime, Registry Engine, security, async I/O and SEH; (7) graphics/audio/network/desktop; (8) installer/package management; (9) isolated user-mode driver framework; (10) restricted WDM/KMDF research.
- Added an explicit Windows API translation classification contract (direct native mapping only when semantics match; native user-space service; composite compatibility implementation; deterministic unsupported result) and a distinct Registry Engine contract.
- Reconciled `docs/ARCHITECTURE.md` with the no-Wine-runtime policy and the single native OS authority. Removed the obsolete suggestion to integrate an external Wine-like runtime. The architecture document now points to the source-backed foundation audit for implementation status.
- Reconciled `docs/V2-UNIFIED-APPLICATION-RUNTIME.md` and `docs/ROADMAP.md` so they map to, rather than compete with, the master Phase 0–10 order. Existing subsystem-specific detail remains in its designated canonical document.
- Updated documentation only. No kernel, loader, filesystem, driver, syscall, test or workflow source was changed. This documentation update does not claim native spawn, Linux runtime, Windows PE execution, Win32/NT runtime, or driver compatibility is implemented.
- PR #641 baseline commit before this consolidation was `2f7c33291ffa3d77baf940a376729948acc43a0c`; its Build/boot-test and Security architecture workflows had completed successfully. The new documentation commits require fresh exact-head CI; prior green runs are not evidence for the updated head.
- Next dependent implementation milestone after documentation review and exact-head required checks: **Phase 1 — Native microkernel and process-execution foundation**, beginning with a fresh audit of process/thread creation, ELF loading, initial CPL3 frame construction, TSS RSP0 ownership, scheduler handoff, and transactional wait/reap.
## 2026-11-17 — Phase 1 boot protocol contract draft

- Inspected the current `main` boot path: `boot/native_stage1.asm`, `boot/native_stage2.asm`, `boot/entry.asm`, `boot/multiboot2_header.asm`, `kernel/kernel.c`, `kernel/init.c`, `scripts/build.sh`, `docs/BOOT.md`, `docs/BOOT-ARCHITECTURE.md`, and the Phase 1 checklist in `docs/ROADMAP.md`.
- Confirmed the native BIOS path currently hands off the native magic plus a Multiboot2-compatible memory-map block; the GRUB path uses the Multiboot2 magic/block. `kernel_main()` accepts both magics and passes the information pointer to the existing physical-memory initialization path.
- Confirmed the native BIOS image layout is generated from the build-derived values: stage-1 at LBA 0, 24 stage-2 sectors at LBA 1..24, kernel beginning at LBA 25, and the reserved ProsenjitFS test partition at LBA 2048. The build script contains overlap checks and image readback validation.
- Added a versioned ProsenjitOS Boot Protocol v1 contract draft to `docs/BOOT-ARCHITECTURE.md`, covering fixed-width ABI, memory/module descriptors, ownership, fail-closed validation, compatibility migration, UEFI ExitBootServices requirements, and acceptance tests.
- This is documentation/design work only. No kernel ABI header, parser, loader producer, UEFI loader, source code, or runtime behavior changed. No build, host test, QEMU test, or CI workflow was run in this checkpoint.
- Exact base main SHA inspected: `aad3c14c0814a542a27c2a86096c768e7b9bda99`. Documentation branch: `phase1/boot-protocol-contract-20261117`. Documentation commit: `bfa6af7963be0adde255158941bfe11d88cdfab6`.
- Next: review the v1 wire layout, implement the shared ABI header and host-side malformed-input parser tests as one isolated change, then add the GRUB adapter before changing either existing boot producer. Keep Phase 1 unchecked until native BIOS, GRUB, and eventually UEFI acceptance gates have exact-head evidence.

## 2026-11-17 — Boot Protocol v1 wire-layout review

- Re-reviewed the v1 contract against the existing 32-bit protected-mode entry and the current kernel/GRUB/native BIOS handoff split. The initial draft described the required fields but did not pin down byte offsets, array representation, record sizes, or optional-record constants sufficiently for an implementation that can be independently tested.
- Extended `docs/BOOT-ARCHITECTURE.md` with a canonical 128-byte v1 header layout, exact field offsets and widths, contiguous handoff-allocation model, 24-byte memory-map and module records, offset/count/entry-size rules, non-overlap and overflow requirements, memory ownership constraints, and defined optional framebuffer/ACPI/module/boot-device semantics.
- Clarified that all in-allocation arrays/payloads use offsets relative to the handoff block, while module/framebuffer/ACPI payloads are external physical ranges. The handoff block itself must be reserved in the memory map. The initial protected-mode register ABI requires the block below 4 GiB.
- This remains a specification review baseline, not implemented behavior. No C ABI header, parser, adapter, producer migration, build, host test, QEMU test, or CI run is claimed.
- Follow-up review is still required before coding: verify every chosen field and enum against the project’s intended kernel requirements, then implement compile-time size/offset assertions and pure host-side malformed-input tests. Do not migrate either existing boot producer until parser tests and the GRUB adapter are independently reviewed.
- Documentation commits on `phase1/boot-protocol-contract-20261117`: `40e2fad0223f9305dae2f9d44139da5626fa04c6` (wire layout) and `7e8c5ffcb61ffacde1af56ec612e15051f525eaf` (optional metadata constants). No CI was triggered because the local runner remains unavailable per project instruction.


## 2026-11-17 — Boot Protocol v1 consistency and producer audit

- Re-read the complete native stage-2 E820 collection and `build_mb2_info` conversion. The native producer currently retains 24-byte E820 records, converts disabled E820 entries to Multiboot2 reserved type 2, and emits the legacy Multiboot2 memory-map tag; it does not yet produce the proposed v1 ABI. The kernel currently enters `physical_memory_init()` with the legacy Multiboot2 information address for both the native and GRUB magic paths.
- Re-read `kernel/memory.c`: the existing allocator parser consumes Multiboot2 tags directly, initializes allocator state before completing all input validation, and has no ProsenjitOS v1 parser. This path must remain unchanged until the new parser and adapters are independently tested; do not route a v1 block into the legacy parser.
- Reconciled ambiguities in the v1 specification: optional framebuffer/ACPI absence is represented by all-zero sentinel fields; boot-device kind 0 requires no payload, kind 1 requires a non-empty payload, and unknown kinds reject; the memory map is non-empty, contains at least one usable record, is sorted and strictly non-overlapping; the complete handoff allocation is capped at 16 MiB and must fit below 4 GiB for the initial EAX/EBX entry ABI.
- Confirmed current native stage-2 uses fixed physical buffers (`E820_BUFFER=0x5000`, `MB2_BUFFER=0x6000`) and the existing native magic `0x534F5250`; the proposed v1 magic is distinct (`0x31534F50`). Migration therefore requires a deliberate producer/entry/kernel boundary change and cannot be accomplished by changing a constant alone.
- This checkpoint remains documentation-only. No kernel/assembly source, C ABI header, parser, test, build, QEMU run, or CI workflow was changed or executed. The local runner remains unavailable, so no CI was triggered.
- Documentation commits on `phase1/boot-protocol-contract-20261117`: `f2bd302c825991927251980418eb85f652f0a057` (contract consistency corrections). Next: finish protocol review against memory-manager requirements, then—only after this specification PR is reviewed—create a dependent parser/header/test PR. Keep the GRUB and native BIOS producers on the legacy path until the parser and adapter are proven.


## 2026-11-17 — Boot Protocol v1 bounds and optional-array audit

- Cross-checked the v1 wire table against the current kernel bootstrap mapping and PMM limit. `kernel/memory.h` sets `PROSENJIT_PHYS_LIMIT` to 1 GiB, and the memory-manager comments state that the bootstrap page tables identity-map only the first 1 GiB. Tightened the specification so the complete handoff allocation and every early-read external physical object must remain below 1 GiB until a later high-memory mapping milestone; the 4 GiB EBX limit alone is not sufficient for this kernel today.
- Resolved a contradictory optional-module-array rule: when `modules_count == 0`, both `modules_offset` and `module_entry_size` are zero; when nonzero, the offset is nonzero and entry size is exactly 24. The memory-map array remains mandatory/nonempty. Boot-device absence now consistently requires offset, size, and kind all zero.
- The contract's reserved-range ownership rule is intentionally strict: module payloads and the handoff allocation must be covered by non-usable memory-map entries. Producers must split/normalize firmware descriptors before emission rather than marking loader-owned bytes as available RAM. This needs dedicated parser fixtures for full containment, partial containment, gaps, overlap, and overflow.
- Review remains documentation-only; no source, tests, build, QEMU, or CI were run. PR #647 remains Draft and unmerged; local runner unavailable.


## 2026-11-17 — Boot Protocol v1 memory-ownership and MMIO audit

- Reviewed the canonical v1 wire table and optional metadata rules against the current kernel's 1 GiB identity-map/PMM boundary and the distinction between RAM descriptors and framebuffer MMIO.
- Corrected `mmap_offset` to be mandatory/nonzero, replaced the inaccurate “absence flags” test wording with all-zero sentinel semantics, and clarified that the handoff, modules, and ACPI RSDP must be fully covered by non-usable memory-map entries. Adjacent reserved descriptors may jointly cover a range; gaps or usable-memory overlap reject.
- Explicitly excluded framebuffer MMIO from RAM-map ownership coverage. The protocol parser validates framebuffer address arithmetic and dimensions but does not dereference pixel memory; the eventual display driver must map the range before use. Thus framebuffer MMIO may lie above the current 1 GiB identity-map limit, while the handoff and ACPI bytes that the parser reads must remain accessible below that limit.
- Tightened ACPI revision-2+ RSDP validation to bound its internal declared length by the supplied size and require reserved-range coverage.
- GitHub-hosted Actions is now confirmed available. The latest PR #647 exact-head runs were green, but path filtering skipped kernel build and QEMU because this PR changes documentation only. No runtime validation is claimed by those runs.


## 2026-11-18 — Phase numbering and active milestone alignment audit

- Re-read the authoritative `docs/COMPATIBILITY-FIRST-IMPLEMENTATION-MODEL.md` and compared it with the legacy numbered inventory in `docs/ROADMAP.md`, current Phase 1 source contracts, and open PR #648.
- Found a real planning-label mismatch: the older roadmap called 64-bit boot/kernel groundwork “Phase 1”, while the authoritative master specification defines **Phase 1 as Native microkernel and process-execution foundation**. The master specification is authoritative; boot protocol/UEFI work must not displace or become a prerequisite for this process-execution milestone.
- Corrected the roadmap headings: old numbered subsystem sections are now explicitly historical/platform inventory headings without competing master phase numbers. Added a top-level precedence rule naming the canonical master Phase 0–10 plan and its Phase 1 exit gate.
- Reclassified PR #648 as **boot-platform foundation work**, not Master Phase 1. Its scope remains a standalone ABI/parser and producer-side design audit; current legacy BIOS/GRUB paths are unchanged, and the PR remains Draft/unmerged. Its work is not a dependency gate for native spawn/exec.
- Source cross-check: `kernel/process.c` has process creation/wait/reap primitives but no general spawn/exec transaction; `kernel/thread.c` has owned kernel stacks, scheduler/TSS RSP0 validation and stored CPL3 return-frame machinery, but no complete general initial-user-thread publication path; `kernel/elf_loader.c` remains a bounded static ELF64 ET_EXEC loader (dynamic/interpreter/TLS segments rejected); `kernel/syscall.c` has no general spawn/exec syscall. The canonical `docs/NATIVE-SPAWN-CONTRACT.md` remains the implementation contract.
- Therefore the next dependent implementation work must return to Master Phase 1: audit and close the native spawn transaction (admission → ELF mapping → user stack/arguments → first CPL3 IRET frame → thread registration → final publication/enqueue), and make wait/reap complete read-only preflight cover every stack/TSS/current-RSP condition before irreversible handle/address-space release. Add deterministic fault injection and exact-head build, focused tests, QEMU launch evidence and Security CI. Preserve boot-time CPL3 tests; do not enable CPL3 timer preemption or claim SMP as part of this slice.
- This is a planning/documentation correction only. It does not claim the Master Phase 1 exit gate is complete or authorize implementation of later Linux/Windows compatibility phases.
## 2026-11-17 — Phase 1 boot protocol contract draft

- Inspected the current `main` boot path: `boot/native_stage1.asm`, `boot/native_stage2.asm`, `boot/entry.asm`, `boot/multiboot2_header.asm`, `kernel/kernel.c`, `kernel/init.c`, `scripts/build.sh`, `docs/BOOT.md`, `docs/BOOT-ARCHITECTURE.md`, and the Phase 1 checklist in `docs/ROADMAP.md`.
- Confirmed the native BIOS path currently hands off the native magic plus a Multiboot2-compatible memory-map block; the GRUB path uses the Multiboot2 magic/block. `kernel_main()` accepts both magics and passes the information pointer to the existing physical-memory initialization path.
- Confirmed the native BIOS image layout is generated from the build-derived values: stage-1 at LBA 0, 24 stage-2 sectors at LBA 1..24, kernel beginning at LBA 25, and the reserved ProsenjitFS test partition at LBA 2048. The build script contains overlap checks and image readback validation.
- Added a versioned ProsenjitOS Boot Protocol v1 contract draft to `docs/BOOT-ARCHITECTURE.md`, covering fixed-width ABI, memory/module descriptors, ownership, fail-closed validation, compatibility migration, UEFI ExitBootServices requirements, and acceptance tests.
- This is documentation/design work only. No kernel ABI header, parser, loader producer, UEFI loader, source code, or runtime behavior changed. No build, host test, QEMU test, or CI workflow was run in this checkpoint.
- Exact base main SHA inspected: `aad3c14c0814a542a27c2a86096c768e7b9bda99`. Documentation branch: `phase1/boot-protocol-contract-20261117`. Documentation commit: `bfa6af7963be0adde255158941bfe11d88cdfab6`.
- Next: review the v1 wire layout, implement the shared ABI header and host-side malformed-input parser tests as one isolated change, then add the GRUB adapter before changing either existing boot producer. Keep Phase 1 unchecked until native BIOS, GRUB, and eventually UEFI acceptance gates have exact-head evidence.

## 2026-11-17 — Boot Protocol v1 wire-layout review

- Re-reviewed the v1 contract against the existing 32-bit protected-mode entry and the current kernel/GRUB/native BIOS handoff split. The initial draft described the required fields but did not pin down byte offsets, array representation, record sizes, or optional-record constants sufficiently for an implementation that can be independently tested.
- Extended `docs/BOOT-ARCHITECTURE.md` with a canonical 128-byte v1 header layout, exact field offsets and widths, contiguous handoff-allocation model, 24-byte memory-map and module records, offset/count/entry-size rules, non-overlap and overflow requirements, memory ownership constraints, and defined optional framebuffer/ACPI/module/boot-device semantics.
- Clarified that all in-allocation arrays/payloads use offsets relative to the handoff block, while module/framebuffer/ACPI payloads are external physical ranges. The handoff block itself must be reserved in the memory map. The initial protected-mode register ABI requires the block below 4 GiB.
- This remains a specification review baseline, not implemented behavior. No C ABI header, parser, adapter, producer migration, build, host test, QEMU test, or CI run is claimed.
- Follow-up review is still required before coding: verify every chosen field and enum against the project’s intended kernel requirements, then implement compile-time size/offset assertions and pure host-side malformed-input tests. Do not migrate either existing boot producer until parser tests and the GRUB adapter are independently reviewed.
- Documentation commits on `phase1/boot-protocol-contract-20261117`: `40e2fad0223f9305dae2f9d44139da5626fa04c6` (wire layout) and `7e8c5ffcb61ffacde1af56ec612e15051f525eaf` (optional metadata constants). No CI was triggered because the local runner remains unavailable per project instruction.


## 2026-11-17 — Boot Protocol v1 consistency and producer audit

- Re-read the complete native stage-2 E820 collection and `build_mb2_info` conversion. The native producer currently retains 24-byte E820 records, converts disabled E820 entries to Multiboot2 reserved type 2, and emits the legacy Multiboot2 memory-map tag; it does not yet produce the proposed v1 ABI. The kernel currently enters `physical_memory_init()` with the legacy Multiboot2 information address for both the native and GRUB magic paths.
- Re-read `kernel/memory.c`: the existing allocator parser consumes Multiboot2 tags directly, initializes allocator state before completing all input validation, and has no ProsenjitOS v1 parser. This path must remain unchanged until the new parser and adapters are independently tested; do not route a v1 block into the legacy parser.
- Reconciled ambiguities in the v1 specification: optional framebuffer/ACPI absence is represented by all-zero sentinel fields; boot-device kind 0 requires no payload, kind 1 requires a non-empty payload, and unknown kinds reject; the memory map is non-empty, contains at least one usable record, is sorted and strictly non-overlapping; the complete handoff allocation is capped at 16 MiB and must fit below 4 GiB for the initial EAX/EBX entry ABI.
- Confirmed current native stage-2 uses fixed physical buffers (`E820_BUFFER=0x5000`, `MB2_BUFFER=0x6000`) and the existing native magic `0x534F5250`; the proposed v1 magic is distinct (`0x31534F50`). Migration therefore requires a deliberate producer/entry/kernel boundary change and cannot be accomplished by changing a constant alone.
- This checkpoint remains documentation-only. No kernel/assembly source, C ABI header, parser, test, build, QEMU run, or CI workflow was changed or executed. The local runner remains unavailable, so no CI was triggered.
- Documentation commits on `phase1/boot-protocol-contract-20261117`: `f2bd302c825991927251980418eb85f652f0a057` (contract consistency corrections). Next: finish protocol review against memory-manager requirements, then—only after this specification PR is reviewed—create a dependent parser/header/test PR. Keep the GRUB and native BIOS producers on the legacy path until the parser and adapter are proven.


## 2026-11-17 — Boot Protocol v1 bounds and optional-array audit

- Cross-checked the v1 wire table against the current kernel bootstrap mapping and PMM limit. `kernel/memory.h` sets `PROSENJIT_PHYS_LIMIT` to 1 GiB, and the memory-manager comments state that the bootstrap page tables identity-map only the first 1 GiB. Tightened the specification so the complete handoff allocation and every early-read external physical object must remain below 1 GiB until a later high-memory mapping milestone; the 4 GiB EBX limit alone is not sufficient for this kernel today.
- Resolved a contradictory optional-module-array rule: when `modules_count == 0`, both `modules_offset` and `module_entry_size` are zero; when nonzero, the offset is nonzero and entry size is exactly 24. The memory-map array remains mandatory/nonempty. Boot-device absence now consistently requires offset, size, and kind all zero.
- The contract's reserved-range ownership rule is intentionally strict: module payloads and the handoff allocation must be covered by non-usable memory-map entries. Producers must split/normalize firmware descriptors before emission rather than marking loader-owned bytes as available RAM. This needs dedicated parser fixtures for full containment, partial containment, gaps, overlap, and overflow.
- Review remains documentation-only; no source, tests, build, QEMU, or CI were run. PR #647 remains Draft and unmerged; local runner unavailable.


## 2026-11-17 — Boot Protocol v1 memory-ownership and MMIO audit

- Reviewed the canonical v1 wire table and optional metadata rules against the current kernel's 1 GiB identity-map/PMM boundary and the distinction between RAM descriptors and framebuffer MMIO.
- Corrected `mmap_offset` to be mandatory/nonzero, replaced the inaccurate “absence flags” test wording with all-zero sentinel semantics, and clarified that the handoff, modules, and ACPI RSDP must be fully covered by non-usable memory-map entries. Adjacent reserved descriptors may jointly cover a range; gaps or usable-memory overlap reject.
- Explicitly excluded framebuffer MMIO from RAM-map ownership coverage. The protocol parser validates framebuffer address arithmetic and dimensions but does not dereference pixel memory; the eventual display driver must map the range before use. Thus framebuffer MMIO may lie above the current 1 GiB identity-map limit, while the handoff and ACPI bytes that the parser reads must remain accessible below that limit.
- Tightened ACPI revision-2+ RSDP validation to bound its internal declared length by the supplied size and require reserved-range coverage.
- GitHub-hosted Actions is now confirmed available. The latest PR #647 exact-head runs were green, but path filtering skipped kernel build and QEMU because this PR changes documentation only. No runtime validation is claimed by those runs.


## 2026-11-21 — Boot Protocol v1 alignment and ownership cross-check

- Continued the PR #647 specification audit after reviewing the 128-byte header, array bounds, memory-map ownership, optional metadata, and the current 1 GiB bootstrap/PMM limit.
- Clarified that `self_phys` (and therefore EBX) is 8-byte aligned; removed the ambiguous reference to unknown mandatory memory-map records because v1 has no per-record mandatory flag and unknown memory types are reserved.
- Clarified the optional-record policy: all-zero absence sentinels are valid, but malformed/partially populated present framebuffer or ACPI metadata is fatal before PMM initialization.
- Added an explicit kernel-image/live-loader ownership rule. A legacy adapter/parser must carve any retained kernel-owned ranges out of usable descriptors before PMM initialization; reclaimable loader memory is released only after ownership transfer and no retained references.
- Defined initial PMM admission above the existing 1 GiB boundary: full descriptor intervals still receive overflow/physical-width validation, but only the intersection with `[0, 0x40000000)` may enter the current allocator.
- Documentation-only update. No ABI header, parser, boot producer, kernel source, build, host test, QEMU test, or runtime behavior changed. Exact source commit: `c9e5ec8e375aa74c54b8e7ad89086c42e38bf5ab`.
- Next audit: verify the exact E820/Multiboot2/GRUB memory-map semantics against these ownership rules, then re-check the complete spec for any remaining ambiguous wire-level cases. PR #648 remains blocked until PR #647 review is resolved.


## 2026-11-21 — Boot Protocol v1 E820/PMM producer cross-check

- Re-read `boot/native_stage2.asm`, `boot/entry.asm`, `kernel/memory.c`, and `kernel/include/memory.h` on `main` to compare the v1 contract with the actual legacy handoff and allocator behavior.
- Confirmed the native stage-2 E820 collector stores up to 32 firmware records, retains 24-byte entries, maps disabled E820 entries to Multiboot2 reserved type 2, and copies records into the legacy Multiboot2 memory-map tag. It does not sort or normalize overlapping E820 descriptors. The v1 native producer must therefore add explicit sorting/normalization and reject incomplete/contradictory maps rather than copying this legacy array unchanged.
- Confirmed the GRUB/native entry assembly currently preserves the legacy magic and Multiboot2 information pointer; the proposed POS1 register ABI is not implemented. No existing boot entry should be redirected to the v1 parser until an explicit adapter/dispatch boundary exists.
- Confirmed the current PMM clips available ranges to `PROSENJIT_PHYS_LIMIT` (1 GiB), then explicitly reserves low memory, the linked kernel image, and the Multiboot information block. It does not currently parse v1 module or ACPI descriptors. The future v1 path must preserve these exclusions and ensure every referenced module/ACPI range remains non-usable or explicitly reserved before PMM admission.
- The v1 contract's strict sorted/non-overlapping memory-map rule is necessary because the current legacy PMM marks type-1 ranges available and later reserves only selected ranges; it does not resolve conflicting overlapping firmware descriptors. The v1 parser must reject overlap before any allocator state is admitted.
- No source code changed; no build, host test, QEMU test, or CI run was performed. This was a source-level cross-check only.
- Remaining review focus: prove the v1 record/physical range rules cover the full kernel image and every retained loader allocation; verify the 1 GiB boundary and map normalization have unambiguous parser test cases; then perform a final complete wire-contract audit before un-drafting/reviewing PR #647.


## 2026-11-21 — Boot Protocol v1 exact record-size and E820 attribute clarification

- Closed a wire-level inconsistency: the general ABI paragraph previously rejected only undersized entry records while the canonical v1 table required exactly 24-byte records. v1 now explicitly rejects both undersized and oversized memory-map/module entry sizes.
- Earlier notes incorrectly described E820 extended-attribute bit 0 as an enabled flag. ACPI 6.6 defines E820 type 6 as AddressRangeDisabled; extended-attribute bit 0 is reserved and must be 1, while bits 2:1 must be 0. The v1 memory-map `attributes` field remains zero.
- Documentation-only correction. No loader, parser, PMM, or runtime code changed. The documentation commit is `7db4899f7fcbc6abe2e3dcf89528ec7321fd30d3`.


## 2026-11-21 — Boot Protocol v1 allocator viability boundary

- Found one final edge case while reconciling the 1 GiB PMM clipping rule: requiring merely one type-1 record would allow a syntactically valid map whose only usable RAM lies above the current PMM limit, or whose below-limit pages are all consumed by mandatory reservations.
- Tightened the v1 contract to require at least one complete allocatable page below `0x40000000` after low-memory, kernel-image, handoff, module, and retained-loader exclusions. If no page remains, validation/PMM initialization must fail before allocator use.
- Documentation-only correction; no source, tests, build, QEMU, or CI executed. The preceding specification commit is `00614976ca4e9ce619a9d7b56670429c48352375`.


## 2026-11-21 — Boot Protocol v1 final consistency review

- Re-audited PR #647's canonical v1 wire layout and found two specification ambiguities: the earlier generic validation wording said minimum header/record sizes while the canonical v1 table requires fixed sizes; and “8-byte aligned where applicable” did not explicitly name the handoff physical base or distinguish the opaque byte payload.
- Clarified that v1 requires exactly a 128-byte header, exactly 24-byte memory-map records, and exactly 24-byte module records when present. Larger structures/records are not accepted as v1 extensions.
- Explicitly required 8-byte alignment for `self_phys`, the memory-map array offset, and the module array offset. The opaque boot-device byte payload has no extra alignment requirement. Also stated that the 64-bit `self_phys` must equal zero-extended EBX and satisfy the current below-1-GiB early-access limit.
- Documentation-only change. No parser, ABI header, loader, kernel source, build, host test, QEMU run, or runtime behavior changed or was verified by this commit.

## 2026-11-21 — Boot Protocol v1 firmware-source and adapter cross-check

- Cross-checked the v1 contract against the Multiboot2 v2.0 boot-information specification, ACPI 6.6 RSDP rules, and the UEFI memory-type mapping / ExitBootServices requirements.
- Found that normalize overlapping firmware descriptors needed a deterministic rule. Added a conservative interval-splitting policy: gaps remain unavailable; usable is emitted only when all covering descriptors are usable/enabled; any reserved/disabled/unknown conflict wins; final records are sorted and disjoint.
- Confirmed Multiboot2 memory-map entries are allowed to grow beyond 24 bytes, are 8-byte-multiple strides, and carry an entry version. The adapter must accept supported source strides >=24, require version 0, and emit exactly 24-byte POS1 records. Also documented that Multiboot2 type-1 ranges may include kernel, MBI, segments, and modules, so those allocations require carve-outs.
- Confirmed Multiboot2 ACPI old/new tags contain copies of the RSDP, not a physical RSDP pointer. The GRUB adapter must copy the selected validated RSDP into separately reserved early-accessible memory before publishing a POS1 physical address. ACPI BIOS scan alignment is not imposed as a universal v1 pointer-alignment rule.
- Tightened framebuffer translation: unsupported but well-formed source pixel formats become the v1 absent sentinel; malformed tag geometry is rejected; RGBX/BGRX is selected only from exact channel metadata; framebuffer ranges are excluded from PMM admission if a source map labels them usable.
- Added UEFI descriptor-stride/version checks, conservative memory-type admission, pre-ExitBootServices RSDP capture, and bounded GetMemoryMap/ExitBootServices retry requirements. Runtime-services, ACPI, MMIO, unusable, and unsupported persistent/unknown memory remain non-usable under the current v1 PMM policy.
- Re-read boot/native_stage2.asm: the current E820 collector has a 32-record bound and fails rather than silently truncating, but it does not validate the returned E820 record length or normalize overlapping descriptors. Its load-range check accepts one enabled type-1 descriptor covering the requested range and does not detect a conflicting overlapping reserved descriptor. These are explicit requirements for the v1 producer migration; no current BIOS producer behavior was changed.
- Documentation-only update on PR #647. No kernel, loader, parser, ABI header, or test source changed. No build, host test, QEMU run, or runtime validation is claimed. The PR remains Draft pending final specification review and exact-head required checks.


## 2026-11-21 — Boot Protocol v1 final ACPI byte-access audit

- Completed an adversarial review of the v1 ACPI RSDP physical-range contract against both source forms: Multiboot2 ACPI tags carry an in-block byte copy, while UEFI exposes a configuration-table pointer and the adapter creates a reserved copy.
- Clarified that the RSDP storage is read-only metadata and remains reserved; it is not allocator-usable merely because the kernel has read or copied it. Removed the inaccurate implication that every adapter-published copy remains firmware-owned.
- Added an explicit unaligned-source safety rule: v1 does not impose a universal physical-pointer alignment requirement on the RSDP. Parsers must use byte-safe access or copy into aligned local storage and must not dereference an unaligned physical address through a native/packed structure pointer. The published copy remains reserved while consumers may read it.
- Full PR #647 exact-head checks at `8c192dd9722aab4c80a5b7019819c3139c88e994` completed successfully: Security architecture contract passed; documentation contract passed. Kernel build and both QEMU boot jobs were intentionally skipped by changed-path policy because the PR is documentation-only. No runtime or boot-test pass is claimed.
- Documentation-only follow-up. No ABI header, parser, firmware adapter, loader, kernel source, build, host test, or QEMU test was changed or executed.

## 2026-11-21 — Boot Protocol v1 cross-object aliasing audit

- Re-reviewed physical ownership relationships across kernel image, handoff allocation, module payloads, ACPI RSDP storage, and framebuffer MMIO span.
- Found that the earlier module rule explicitly rejected overlap with the kernel image, other modules, and handoff block, but did not explicitly reject module aliases with the ACPI RSDP copy or framebuffer span. Added a mutual-disjointness rule for these physical objects and required producers to reject aliases before publishing v1.
- Tightened framebuffer arithmetic: define RGBX/BGRX as actual in-memory byte order; compute width×4 and pitch×height using at least 64-bit arithmetic; validate declared size and physical-end overflow/address-width; validate the full span against every other physical object.
- Documentation-only specification refinement. No ABI header, parser, loader, kernel source, build, host test, or QEMU test changed or executed.

## 2026-11-21 — Boot Protocol v1 canonical sentinel and negative-test audit

- Reconciled the generic parser-validation sequence and acceptance-test list with the fixed v1 wire contract: version must be exactly 1, header size exactly 128, and memory-map/module records exactly 24 bytes. Negative tests now explicitly include both undersized and oversized records, nonzero reserved bytes, and overlapping in-allocation regions.
- Added a canonical absence-sentinel matrix for framebuffer, ACPI RSDP, modules, and boot-device identity. Each optional record now has an explicit all-zero absence tuple; any partial population is treated as a present record and must pass full validation or reject.
- Documentation-only specification refinement. No ABI header, parser, loader, kernel source, build, host test, or QEMU test changed or executed. The exact documentation commit is recorded by the GitHub update result for this entry.


## 2026-11-21 — Boot Protocol v1 offset versus physical-range audit

- Found ambiguity in the introductory ABI paragraph: it described memory-map/module array locations as physical bases and could be read as bounding external module payload lengths by the handoff allocation's `total_size`.
- Clarified that array locations are byte offsets relative to `self_phys` and only those in-allocation regions are bounded by `total_size`. Module payloads, ACPI RSDP, and framebuffer are external physical ranges with independent overflow, address-width, accessibility, ownership, and alias checks.
- Documentation-only correction. No ABI header, parser, loader, kernel source, build, host test, or QEMU test changed or executed. Documentation commit: d7b3fcaa1c75d98c258b3e58bf41bfc8898b6aba.


## 2026-11-21 — Boot Protocol v1 firmware-adapter test matrix audit

- Reviewed the acceptance tests against the source-normalization requirements and found that the generic malformed-map tests did not enumerate key E820, Multiboot2, and UEFI adapter boundaries.
- Added explicit future test cases for physical-address width and the 1 GiB boundary; conflicting/overlapping/gapped firmware maps; E820 record lengths and bounded continuation; Multiboot2 tag alignment, duplicates, variable entry stride and framebuffer channel mapping; and UEFI descriptor stride, arithmetic, ACPI capture, ExitBootServices retry, and post-exit service prohibition.
- These are required test cases for the future adapter/producer implementation, not tests executed by this documentation PR. No source code, build, host test, or QEMU test changed or ran. Specification commit: 72596b7a2f398c33d2355985c6e1675dc88d3d91.


## 2026-11-21 — Boot Protocol v1 canonical header-table reconciliation

- Reconciled two remaining table-versus-constants inconsistencies in the canonical 128-byte wire layout: the header flags field now explicitly says all bits must be zero in v1, and the framebuffer format field now lists the already-defined v1 values (0 absent, 1 RGBX8888, 2 BGRX8888).
- This is a documentation-only consistency correction. No ABI header, parser, loader, kernel source, build, host test, QEMU test, or runtime behavior changed or was verified.


## 2026-11-21 — Boot Protocol v1 flag and offset-alignment audit

- Found stale wording in the canonical layout introduction that allowed the possibility of defined header flag bits, despite the v1 constants requiring the entire flags field to be zero. Replaced it with the exact all-zero rule.
- Replaced the ambiguous “8-byte aligned where applicable” region statement with explicit rules: header occupies bytes `[0,128)`, memory-map and present module-array offsets are 8-byte aligned, and the opaque boot-device byte payload has no extra alignment requirement. All present regions remain bounded and mutually non-overlapping.
- Documentation-only correction; no ABI, parser, loader, kernel source, build, host test, QEMU test, or runtime behavior changed or verified.


## 2026-11-21 — external physical range null/empty validation

- Clarified that a present framebuffer, module payload, and ACPI RSDP range must have a nonzero physical base and nonzero byte length before checked end calculation or physical access. This removes ambiguity where a partially populated framebuffer could otherwise use physical address zero as its base.
- Added negative acceptance cases for zero-based and zero-sized external ranges. Documentation-only; no parser, producer, kernel, or runtime tests were implemented.


## 2026-11-21 — Boot Protocol v1 physical-address-width contract

- Closed a specification gap: prior text required physical-address-width checks and tests but did not define how the width is discovered or the exact accepted half-open interval boundary.
- Defined effective MAXPHYADDR discovery from CPUID.80000008H:EAX[7:0], with the architectural legacy fallback based on CPUID.01H:EDX.PAE; documented 32..52-bit validity bounds and `base < 2^MAXPHYADDR`, checked `end <= 2^MAXPHYADDR` for all non-empty physical intervals.
- Applied the same rule to memory-map descriptors and all physical objects; retained the 1 GiB early-dereference constraint as an additional independent limit.
- Added boundary and CPUID fallback negative/positive test requirements. Intel SDM corroborates the CPUID field, fallback, and 52-bit maximum; see https://cdrdv2-public.intel.com/868137/325462-089-sdm-vol-1-2abcd-3abcd-4.pdf.
- Documentation-only. No CPUID implementation, parser, producer, kernel, build, or runtime test was changed or executed.


## 2026-11-21 — MAXPHYADDR legacy fallback correction

- Tightened the legacy CPUID fallback for the x86-64 target: when CPUID.80000008H is unavailable, PAE must be present and the fallback width is 36 bits. A processor without PAE is rejected rather than accepting a 32-bit physical width as a valid long-mode environment.
- Documentation-only consistency refinement; no runtime CPUID or boot code was changed.


## 2026-11-21 — E820 partial extended-record audit

- Rechecked `boot/native_stage2.asm` E820 collection against the adapter contract. The current collector preinitializes the 24-byte extension to enabled, requests 24 bytes, but does not inspect the BIOS-returned ECX before consuming the record; it then reads the extension dword unconditionally when normalizing the map.
- Made the v1 producer rule precise for returned lengths 20–23: accept the complete legacy 20-byte base record but ignore incomplete trailing extension bytes; only validate the complete extended-attribute reserved-bit pattern when exactly 24 bytes were returned; classify disabled memory by E820 type 6. Reject lengths below 20. Added explicit tests for 21–23-byte partial responses, complete 24-byte reserved-bit validation, and type-6 disabled classification.
- This exposes a legacy source-path correctness gap to fix during native BIOS producer migration; no current boot code was changed. No build, test, QEMU, or runtime result is claimed.


## 2026-11-21 — Multiboot2 tag, module, and framebuffer adapter audit

- Re-read the current legacy `kernel/memory.c` parser and the Boot Protocol v1 GRUB/Multiboot2 adapter contract. The legacy parser does not validate the Multiboot2 information base's 8-byte alignment, accepts a type-0 tag without first checking its size, does not prove the terminator is the final tag at the exact declared block end, and does not validate that the memory-map tag's entry version is zero or that the payload is an exact multiple of its declared stride. It also ignores module and framebuffer tags entirely. These are legacy-parser limitations; no current parser behavior was changed.
- Cross-checked the source-format rules against the GNU GRUB Multiboot2 Specification v2.0: the information structure begins 8-byte aligned; tag headers are 8 bytes; tag starts are 8-byte aligned; the end tag is type 0/size 8; module tags contain 32-bit start/end plus a bounded NUL-terminated UTF-8 string and may repeat; framebuffer information has a 32-byte fixed prefix and RGB channel metadata follows it. Source: https://www.gnu.org/software/grub/manual/multiboot2/multiboot.html.
- Tightened the v1 adapter contract: require aligned information base, total_size >=16 and divisible by 8, bounded tag sizes and checked aligned advancement, and a single exact final end tag with no trailing bytes. The fixed reserved dword remains ignored as required by the specification.
- Added module source validation: each module tag must include the 16-byte fixed prefix plus a NUL byte; require start < end; validate the complete non-empty physical payload and ownership/alias rules. Since Multiboot2's module command string is arbitrary and does not define ProsenjitOS module type or optionality, require an explicit loader manifest/config mapping; do not infer type or optionality from path/name.
- Added framebuffer source validation: require the 32-byte fixed prefix; RGB tags must include channel metadata and only exact 32-bpp 8-bit RGB channel layouts can map to v1 RGBX/BGRX. Validate indexed palette count/size before mapping it to the v1 absent sentinel; unsupported but well-formed formats become absent, while truncated/malformed source tags reject.
- Documentation-only specification update. No parser, ABI header, GRUB adapter, kernel, loader, build, host test, QEMU boot, or runtime behavior changed or was executed. Current legacy source observations are not implementation claims.


- RGB byte-order cross-check: Multiboot2 channel positions are bit positions within the little-endian pixel value. Therefore red/green/blue positions 0/8/16 map to v1 RGBX byte order, while 16/8/0 map to v1 BGRX byte order. The boot architecture contract was corrected to state this explicitly before validation.


- Follow-up boundary review: the complete Multiboot2 source information block itself must be readable below the current 1 GiB early identity-map limit while the adapter parses it, and must remain reserved until all required source data has been copied/consumed. Also reject duplicate framebuffer singleton tags instead of silently selecting one. These are adapter input rules; no runtime code was changed.


- Completed the generic Multiboot2 tag policy: unknown information tags may be skipped only after their common header, minimum size, checked payload end, and aligned next-tag position are validated. The adapter must never inspect an unknown payload. This avoids rejecting forward-compatible tags while preserving strict bounds checking.


- Final Multiboot2 source-boundary refinement: cap the source information block at 16 MiB (matching the v1 handoff allocation cap), require at least one source memory-map entry, and validate module command strings as bounded UTF-8/NUL data. These prevent oversized source metadata, an empty mandatory memory map, and unbounded/invalid module labels. Documentation only; no source implementation or tests were changed/run.


- Multiboot2 mmap entry reserved-field handling was made explicit: the adapter ignores the source entry's reserved dword rather than assigning semantics or rejecting a nonzero value, while still translating only the defined base/length/type fields. Added a nonzero-reserved-field test case. Documentation-only.


## 2026-11-21 — Multiboot2 legacy parser arithmetic and termination audit

- Re-read the complete current `kernel/memory.c` implementation on the PR branch. Additional concrete legacy parser gaps:
  - It does not require the information-block base to be 8-byte aligned or prove the full source block lies below the current 1 GiB early identity-map limit before dereferencing it.
  - It checks `current + tag->size > end` using an addition that can wrap before comparison; the adapter contract now explicitly forbids unchecked tag-end arithmetic.
  - It breaks on tag type 0 without validating the terminator size is exactly 8 or that the terminator ends exactly at `total_size`; it can also leave the loop without seeing a terminator and continue to allocator setup.
  - Its mmap loop silently ignores a trailing partial entry because it only iterates while a full stride remains; it does not require exact payload divisibility, nonzero mmap entry count, or entry_version == 0.
  - It accepts duplicate mmap tags and has no explicit requirement that a valid mmap tag was seen.
  - It uses typed pointer casts for the MBI, tags, and entries; future adapter code must ensure alignment before typed access or use byte-safe loads.
- Tightened the v1 GRUB adapter rules and negative-test matrix: reject missing/duplicate mmap tags, reject missing or non-final end tags, reject tag-end arithmetic wrap, and reject partial mmap-entry tails rather than silently ignoring them.
- These findings describe current legacy source only. This commit changes documentation only; no parser/kernel source, build, host test, or QEMU runtime was changed or executed.


- Follow-up PMM source review: current `kernel/memory.c` admits every Multiboot2 type-1 entry by calling `mark_available()` and ignores non-type-1 entries rather than subtracting them from overlapping usable ranges. Thus a reserved descriptor overlapping a usable descriptor does not reliably win; admission can depend on firmware descriptor contents/order. The current PMM also consumes records directly without sorting, splitting, or merging. The v1 adapter must normalize the full source map before PMM exposure, with non-usable/reserved/disabled/unknown ranges winning overlaps and gaps remaining unavailable.
- Added explicit order-independence tests: feed identical usable/reserved overlaps in both input orders and require identical sorted, disjoint output; include nested, partial, adjacent, and exact-boundary overlaps, plus gaps. This remains a documented migration requirement, not a claim about current behavior.


## 2026-11-21 — UEFI implementation inventory checkpoint

- Inspected the current repository `boot/` directory and searched for UEFI entry points and Boot Services interfaces: `EFI_SYSTEM_TABLE`, `EFI_BOOT_SERVICES`, `EFI_MEMORY_DESCRIPTOR`, `GetMemoryMap`, and `ExitBootServices`.
- The current boot directory contains the legacy native BIOS assembly path and GRUB/Multiboot2 configuration/header/entry files. No UEFI application entry point, EFI loader source, or executable memory-map/ExitBootServices implementation was found.
- Confirmed the UEFI descriptor-stride/version, ACPI Configuration Table capture, map-key retry, and post-exit service prohibition rules are future producer requirements in `docs/BOOT-ARCHITECTURE.md`, not implemented behavior.
- No UEFI source was available for runtime/source-path auditing; no UEFI build, host test, firmware boot, or QEMU UEFI test was run or claimed.
- This checkpoint changes documentation only. Re-run the inventory and perform line-by-line source audit when a UEFI implementation is added.


## 2026-11-21 — Boot Protocol v1 entry-dispatch and sentinel consistency audit

- Cross-checked the contract's entry-register description against the actual `boot/entry.asm`, `boot/native_stage2.asm`, and `boot/grub.cfg` sources.
- Found an ambiguity: the contract's generic EAX/EBX wording could be read as allowing the current legacy GRUB Multiboot2 magic or native BIOS magic to enter the v1 parser directly. The sources show GRUB enters with Multiboot2 magic `0x36D76289`, while native stage-2 currently enters with legacy magic `0x534F5250`; both pass a Multiboot2-compatible information buffer. Clarified that only a v1 producer uses `0x31534F50`, and legacy magic dispatches to its adapter path before normalized v1 parsing.
- Corrected the boot-device table's zero-value description from ambiguous “unspecified” to the exact v1 absence meaning; kind 0 is absent, kind 1 is the supported opaque payload, and other kinds reject.
- Documentation-only specification correction. No boot entry, loader, kernel, ABI header, parser, build, host test, or QEMU runtime was changed or executed.


#### v1 final field-table reconciliation — 2026-11-21

- Reconciled the canonical header table and boot-device payload prose with the later sentinel matrix: `boot_device_kind = 0` means absent (and requires zero offset and size), `1` is the only supported v1 payload kind (and requires a non-empty payload), and all other values reject. The earlier wording “zero means unspecified” was ambiguous and is removed.
- Cross-checked the current contract's exact header offsets against the 128-byte header declaration; the fixed field widths and final 24-byte reserved tail account for the full header without implicit padding. This is a documentation-level arithmetic check only; compile-time `offsetof`/sizeof assertions remain required in the future ABI-header implementation.
- Reconfirmed that ACPI RSDP revision 0 uses the 20-byte legacy checksum, revision 1 is reserved/unsupported, and revision 2 or later requires the extended length and checksum checks. No parser or ACPI runtime test exists yet.
- No ABI, kernel, loader, or executable test code changed in this checkpoint.


#### v1 reserved-ownership and bounded-E820 test reconciliation — 2026-11-21

- Closed an ownership-description gap: the kernel image and every loader allocation retained after handoff now have the same explicit full non-usable memory-map coverage requirement already applied to the handoff allocation, modules, and ACPI RSDP. A producer/adapter must carve live objects out of firmware-usable intervals into explicit reserved coverage; simply excluding them internally from PMM while publishing them as usable is not a valid normalized v1 map.
- Made the bounded E820 overflow acceptance case unambiguous: if the continuation token says more descriptors remain after the 32-record buffer fills, the producer must fail the boot. It must not truncate the map or claim success with an incomplete view.
- These changes reconcile ownership semantics and test expectations only. No boot code, ABI header, parser, or runtime test was added or executed.


#### v1 acceptance-test completeness audit — 2026-11-21

- Compared the detailed wire rules against the top-level acceptance checklist. The contract specified alignment, non-overlap, reserved-map ownership, ACPI length/checksum, and framebuffer geometry, but the acceptance list did not enumerate enough of those exact boundary cases to make implementation review deterministic.
- Added explicit tests for v1 base/array alignment and the deliberately unaligned opaque byte payload; all in-allocation region pairings; full reserved coverage of handoff/kernel/modules/RSDP/retained-loader objects including adjacent-record success and gap/usable-overlap rejection; framebuffer MMIO non-coverage plus alias rejection; ACPI revision/declared-length/checksum boundaries; and framebuffer pitch/size/overflow/above-1-GiB behavior.
- Documentation-only test-plan refinement. No parser or producer tests have been implemented or executed.


## 2026-11-21 — Boot Protocol v1 E820, Multiboot2, and UEFI source-boundary closure

- Re-read the PR-head sources `boot/native_stage2.asm`, `boot/entry.asm`, `boot/grub.cfg`, and `kernel/memory.c`, and cross-checked the documented adapter contracts against the GNU GRUB Multiboot2 Specification 2.0 and UEFI Specification 2.10.
- Confirmed a concrete E820 legacy-source gap: `collect_e820` requests 24 bytes and preinitializes the extension dword to 1, but never checks the BIOS-returned ECX before the extension is consumed by `validate_usable_range` and `build_mb2_info`. Thus a 21–23-byte response can incorrectly inherit the preinitialized enabled bit. The future producer must capture/validate returned ECX, reject <20, ignore extension bytes for 20–23, and validate the complete reserved-bit pattern only for a 24-byte response and classify disabled memory by E820 type 6. No legacy source fix was made in this docs-only PR.
- Reconfirmed the current E820 bounded collector rejects a nonzero continuation token once its 32-record buffer is full. This is a source observation only; the exact final-slot and incomplete-response cases remain acceptance tests.
- Confirmed the current GRUB/Multiboot2 parser in `kernel/memory.c` still has the previously recorded alignment, unchecked tag-end arithmetic, terminator, partial mmap-tail, duplicate/missing mmap, and module/framebuffer handling gaps. No current parser code was changed.
- Added explicit Multiboot2 acceptance cases for mmap entry sizes below 24, exact 24, compatible larger strides, non-8-byte strides, nonzero entry versions, and partial payload tails; repeated module ordering/string bounds; ACPI type-15 preference/type-14 fallback and malformed higher-priority rejection; framebuffer reserved-byte ignore semantics; and source tag padding boundaries.
- Rechecked UEFI 2.10 GetMemoryMap and ExitBootServices requirements. Added tests for descriptor stride/version/truncation, zero page counts, page-byte and physical-end overflow, explicit memory-type classification, GetMemoryMap buffer slack and EFI_BUFFER_TOO_SMALL handling, stale MapKey and bounded retry exhaustion, and the restriction that after the first ExitBootServices attempt only Memory Allocation Services may be called for retry. After successful exit, Boot Services and device-handle protocols are unavailable.
- The repository still contains no UEFI application/loader or executable GetMemoryMap/ExitBootServices path; UEFI checks are future requirements, not implementation findings.
- Documentation-only change. No ABI header, parser, producer, loader, executable test, build, firmware test, or QEMU runtime was implemented or run. No PASS is claimed for runtime or producer behavior.
- References: UEFI Specification 2.10 https://uefi.org/specs/UEFI/2.10/07_Services_Boot_Services.html ; GNU GRUB Multiboot2 Specification 2.0 https://www.gnu.org/software/grub/manual/multiboot2/multiboot.html .


## 2026-11-21 — Native BIOS E820 normalization and PMM ownership audit

- Re-read the complete current `boot/native_stage2.asm` E820 collector, load-range checker, E820-to-Multiboot2 serializer, and the `kernel/memory.c` physical allocator initialization path.
- Confirmed `validate_usable_range` accepts a load/bounce/kernel range when any single enabled type-1 E820 entry covers it. It does not account for overlapping reserved, disabled, or unknown descriptors. A conflicting reserved range can therefore be ignored before BIOS disk reads or kernel copies. This is a concrete safety gap in the legacy BIOS source path.
- Confirmed adjacent usable E820 records are not combined by the current single-record checker. This causes conservative false rejection for ranges covered by adjacent usable intervals; the v1 producer must normalize first and evaluate the complete usable union.
- Confirmed `build_mb2_info` serializes E820 records in source order and only maps disabled records to Multiboot2 type 2. It does not split overlaps, apply reserved-wins conflict resolution, sort, or merge adjacent equal-type intervals.
- Confirmed `physical_memory_init` marks every Multiboot2 type-1 record available and ignores reserved/unknown records. A reserved record overlapping a usable record therefore does not subtract pages from allocator admission; result can depend on firmware input contents/order. Fixed low-memory/kernel/MBI reservations do not cover arbitrary reserved overlaps.
- Reconfirmed the legacy parser does not require a final end tag, does not require exactly one mmap tag, can silently skip a partial mmap-entry tail, and does not validate mmap entry_version or normalized ordering. Do not treat this path as a v1 parser.
- Added targeted source findings and regression requirements to `docs/BOOT-ARCHITECTURE.md`: overlap shapes and input-order invariance, adjacent usable coverage versus gaps, BIOS write-target preflight, PMM reserved-page exclusion, complete low-memory/live-allocation reservations, and the 1 GiB clipping boundary.
- No BIOS loader, PMM, parser, or adapter source code changed. No compiler, host regression, CI, BIOS firmware, or QEMU runtime was run. This is documentation-only; no runtime PASS is claimed.


## 2026-11-21 — Multiboot2 legacy PMM parser boundary audit

- Inspected the full current `kernel/memory.c::physical_memory_init` parser and its caller in `kernel/kernel.c`.
- Confirmed the information-block pointer is not checked for 8-byte alignment before typed reads; the total-size field is dereferenced before alignment validation.
- Confirmed `current + tag->size` is used in a bounds comparison without checked addition. The aligned-next calculation checks addition of 7 but not the preceding tag-end calculation.
- Confirmed end-tag handling breaks immediately without validating size == 8 or exact placement at the end of the information block; missing end tag is not explicitly rejected.
- Confirmed exactly one mmap tag is not enforced. Duplicate mmap tags are processed; missing mmap is detected only indirectly if no free pages were admitted.
- Confirmed mmap entry_version is not checked, entry_size only has a >=24 lower bound, non-8-byte strides are accepted, and a trailing partial entry is silently ignored.
- Confirmed mmap entries mutate global allocator bitmaps as they are parsed. A later malformed tag returns an error after partial state mutation. The current kernel caller does halt on nonzero return before normal allocation, but this does not make the parser transactional or safe for future recoverable paths.
- Confirmed the legacy PMM parser ignores module/framebuffer/ACPI tags and does not normalize overlapping usable/reserved map entries before marking pages available. These findings reinforce that it is a narrow legacy consumer, not the v1 boot-protocol parser.
- Added detailed acceptance cases to `docs/BOOT-ARCHITECTURE.md` for alignment, total-size bounds, checked tag arithmetic, exact end-tag placement, exactly-one mmap tag, stride/version/remainder validation, transactional PMM admission, singleton tag validation, and fail-closed caller behavior.
- No source implementation changed. No host tests, compiler, CI, GRUB/QEMU runtime, or firmware test was run. Documentation-only; no PASS is claimed.


## 2026-11-21 — ACPI, framebuffer, and module ownership audit

- Inspected `boot/native_stage2.asm`, `kernel/kernel.c`, `kernel/memory.c`, `kernel/display.c`, and `kernel/include/display.h` on the PR branch.
- Native BIOS stage-2 emits only a Multiboot2-compatible mmap tag plus end tag; it currently emits no module, framebuffer, or ACPI tags.
- `kernel_main` distinguishes the legacy native and GRUB magic values for logging/acceptance, but both paths call the same `physical_memory_init` parser. There is no current v1 normalization adapter between entry and PMM.
- The PMM parser ignores module tags and does not reserve module payload ranges. A GRUB handoff with modules is therefore not proven safe: payload pages could be admitted if the firmware map labels them usable.
- No ACPI/RSDP parser or RSDP source reference was found in the inspected kernel source/search; signature, revision, checksum, length, physical-width, and ownership validation are not implemented in this path.
- No Multiboot2 framebuffer parser or boot-framebuffer consumer was found. The display layer is a generic backend API; its test backend uses a synthetic framebuffer address and is not boot framebuffer evidence.
- The generic display info validation checks dimensions, pitch >= width, and nonzero framebuffer/size, but does not derive and checked-multiply the required format-aware pitch-by-height byte span or ensure framebuffer_size covers the visible surface. The present path only bounds caller size against the advertised size.
- Added ACPI/RSDP validation and negative-test requirements (legacy/extended checksums, revision-specific lengths, truncation, overflow, address width, ownership), framebuffer requirements (format-aware checked span, MMIO mapping and alias exclusion), and module ownership/reservation requirements (bounds, pairwise overlap, reserved-map coverage, PMM exclusion, explicit reclamation) to `docs/BOOT-ARCHITECTURE.md`.
- No implementation changed. No compiler, CI, QEMU, firmware, ACPI, real framebuffer, or module runtime test was run. Documentation-only; no PASS is claimed.


## 2026-11-21 — Multiboot2 specification and PMM overflow addendum

- Cross-checked the legacy parser against the GNU GRUB Multiboot2 specification (information block/tag alignment, mmap entry layout, and loader-owned memory rules).
- Confirmed the MBI and tags require 8-byte alignment; current parser does not validate MBI alignment before dereferencing.
- Confirmed mmap `entry_size` is guaranteed to be a multiple of 8 and current `entry_version` is 0. Current parser accepts non-multiple-of-8 strides and nonzero versions.
- Confirmed the specification allows the MBI to be placed anywhere in memory, while the current bootstrap identity map covers only 0..1 GiB. Current parser reads `total_size` before checking whether the complete MBI is accessible under the active early mapping; an above-1-GiB MBI can fault rather than fail cleanly.
- Found an additional concrete PMM admission bug in `mark_available`: when `base + length` wraps, the helper substitutes the 1-GiB physical limit and marks the remainder of the low physical range available. A malformed overflowing type-1 descriptor can therefore expose pages to PMM. Overflow must be rejected before allocator state changes; only a valid non-wrapping interval may be clipped to the allocator's 1-GiB ceiling.
- Clarified that the legacy Multiboot2 information-block reserved dword is specified as ignored by the OS image; it must not be confused with reserved-byte validation in the new ProsenjitOS v1 ABI.
- Added source-backed acceptance tests and the specification reference to `docs/BOOT-ARCHITECTURE.md`.
- No implementation changed; no compiler, runtime, QEMU, or firmware test was run. Documentation-only.


## 2026-11-21 — Native BIOS/GRUB entry-state and BSS equivalence audit

- Re-read `boot/entry.asm`, `boot/native_stage2.asm`, `boot/grub.cfg`, `scripts/build.sh`, `kernel/linker.ld`, `kernel/kernel.c`, `kernel/memory.c`, and `kernel/paging.c` on the PR branch.
- Confirmed the native BIOS stage-2 explicitly sets the legacy native magic in EAX and the Multiboot2-compatible information-block address in EBX, then jumps to the linked `_start` offset. `_start` captures those two 32-bit values before replacing ESP and constructing the bootstrap page tables.
- Cross-checked the GRUB path against the GNU Multiboot2 i386 machine-state contract: EAX/EBX carry the magic and physical MBI address; CS and data segments are flat 32-bit segments; paging is disabled; interrupts are disabled; and GDTR may be invalid. The current entry code does not reload segment registers before loading its own GDT, and it disables interrupts immediately. The native stage-2 path installs its own flat GDT/data segments and enables A20 before jumping. These register/segment observations are source-level only.
- Found a concrete native-vs-GRUB initialization gap: `scripts/build.sh` converts the linked ELF to a raw image with `objcopy -O binary` for native BIOS, while `kernel/linker.ld` defines `.bss` as a `SHT_NOBITS` section bounded by `__kernel_bss_start`/`__kernel_bss_end`. Native stage-2 loads only the raw file's sectors and has no BSS-zeroing step before jumping to `_start`. The common entry only clears its page-table array; it does not clear the full linker-defined BSS interval. Thus zero-initialized static-storage objects and BSS-backed assembly storage are not guaranteed to start at zero on native BIOS, unlike the ELF/GRUB load path.
- Verified the kernel uses BSS-backed state beyond the entry page tables, including allocator bitmaps/counters in `kernel/memory.c` and `mmio_next_virtual` in `kernel/paging.c`; some components explicitly reset their state, but there is no global BSS clear. The linker also places bootstrap stacks, page tables, TSS, and IST stacks in BSS.
- Added a required native producer/entry contract and regression matrix to `docs/BOOT-ARCHITECTURE.md`: validate linker BSS bounds, zero the complete BSS interval before BSS-dependent execution, preserve handoff registers and low-memory stage-2 stack, test nonzero prefill/sentinels/bounds, and compare GRUB/native initial state.
- Documentation-only update. No loader, entry assembly, linker script, kernel source, ABI, or parser was changed. No build, host test, BIOS firmware, or QEMU runtime was run; no runtime PASS is claimed.
- References: GNU GRUB Multiboot2 Specification section 3.3/3.6.1 (https://www.gnu.org/software/grub/manual/multiboot2/multiboot.html); GNU Binutils `objcopy` raw-binary behavior (https://sourceware.org/binutils/docs/binutils/objcopy.html).

## 2026-11-21 — Native kernel file extent versus complete memory extent

- Followed the native image-size calculation in `scripts/build.sh`: `objcopy -O binary` output length determines `KERNEL_BYTES` and `NATIVE_KERNEL_SECTORS`; the linked `_start` symbol is separately resolved relative to the 1-MiB load address.
- Followed `boot/native_stage2.asm`: `validate_load_ranges` validates the BIOS bounce buffer and `[KERNEL_LOAD, KERNEL_LOAD + KERNEL_SECTORS * 512)` only. It does not validate the complete linker-defined `[__kernel_start, __kernel_end)` memory extent or the BSS tail.
- Cross-checked `kernel/linker.ld`: `.bss` is after `.data`, bounded by `__kernel_bss_start`/`__kernel_bss_end`, and `__kernel_end` follows it. Because BSS is `SHT_NOBITS`, it is not equivalent to the raw flat file byte count. GNU ld documentation distinguishes NOBITS/NOLOAD memory allocation from ordinary file payload behavior (https://sourceware.org/binutils/docs/ld/Output-Section-Type.html).
- Confirmed `kernel/memory.c::physical_memory_init` later reserves the complete linker interval `[__kernel_start, __kernel_end)` from PMM. This protects the kernel/BSS from allocator reuse after PMM initialization, but does not prove that the native loader's BSS range is valid writable usable RAM or zeroed before `_start` executes.
- Added a required image-manifest distinction between flat file extent and complete memory extent, checked arithmetic, complete E820 coverage, reserved-wins overlap policy, loader/partition collision checks, pre-entry BSS clearing, PMM reservation assertions, and targeted regression cases to `docs/BOOT-ARCHITECTURE.md`.
- Important nuance: this is not a claim that PMM currently allocates kernel BSS after initialization; source explicitly reserves the linker range. The finding is the earlier native-loader validation/initialization gap before that later reservation can protect it.
- Documentation-only. No build script, loader, linker script, entry assembly, kernel source, or tests were changed or run. No runtime PASS is claimed.

## 2026-11-21 — E820 descriptor end-overflow audit

- Rechecked `boot/native_stage2.asm::validate_usable_range` after the full kernel memory-extent audit.
- Confirmed that when an enabled type-1 E820 entry has a low 32-bit base but a nonzero high dword in its 64-bit length, the current code immediately treats it as covering the requested low-memory range. It does not first validate the full-width exclusive end `base + length`.
- A malformed descriptor whose 64-bit end wraps can therefore be treated as a valid covering range during pre-write validation for the BIOS bounce buffer or kernel load. The high length dword alone is not proof of a valid interval.
- Added a fail-closed full-width checked-add requirement and regression cases (valid crossing 4 GiB, length/base overflow, zero length, exact end, one byte short) to `docs/BOOT-ARCHITECTURE.md`.
- Source/documentation audit only; no stage-2 implementation, test, build, firmware, or QEMU run was performed.

## 2026-11-21 — Native BIOS E820 carry-flag termination audit

- Cross-checked `boot/native_stage2.asm::collect_e820` against ACPI 6.6 section 15.1.
- Found that the collector treats every CF-set E820 response as fatal. The specification allows a BIOS to report that the final descriptor was already returned on the previous iteration by setting CF on the subsequent call; other returned register/buffer contents must then be ignored.
- A later carry after at least one valid descriptor can therefore be a valid end-of-map indication, rather than an incomplete-map error. A carry on the first call still cannot provide a usable map and must fail.
- Added the distinction and boundary tests to `docs/BOOT-ARCHITECTURE.md`, including first-call carry, later carry after a nonzero continuation token, ordinary EBX=0 termination, exact 32-record completion, and overflow past the 32-record capacity.
- No loader implementation or tests changed; no build, firmware, or QEMU runtime was run. Documentation/source audit only; no runtime PASS is claimed.
- Reference: https://uefi.org/specs/ACPI/6.6/15_System_Address_Map_Interfaces.html .


## 2026-11-21 — E820 returned descriptor length upper-bound audit

- The BIOS collector passes ECX=24 but currently does not inspect the returned ECX. The E820 interface defines returned length as bounded by the caller's supplied buffer size; ECX>24 is therefore a malformed response and must fail closed.
- Tightened the exact response-length matrix: reject below 20 and above 24; use only legacy fields for 20–23; inspect the extension only at exactly 24. Carry-set termination is separate and all outputs from a CF-set call are ignored.
- Added 19/20/21/23/24/25-byte boundary cases and an extension-prefill sentinel test to the canonical boot contract.
- Documentation-only; no loader or tests changed and no build/firmware/QEMU runtime was run.
- Reference: ACPI 6.6 section 15.1, https://uefi.org/specs/ACPI/6.6/15_System_Address_Map_Interfaces.html .


## 2026-11-21 — ACPI 6.6 E820 attribute semantics correction

- Cross-checked the E820 type and extended-attribute tables in ACPI 6.6 section 15. The current specification defines type 6 as AddressRangeDisabled. Extended-attribute bit 0 is reserved and must be set to 1; bits 2:1 are reserved and must be zero. Bit 0 is not an enabled/disabled flag in this contract.
- Found stale assumptions in the native stage-2 comments and checks: `validate_usable_range` and `build_mb2_info` interpret bit 0 as an enable flag. Type 6 itself is already non-usable under the type-1-only load-range check and PMM policy, so this does not mean the current allocator admits disabled memory. It is a specification mismatch and a conservative false-rejection/validation gap; malformed reserved bits are not explicitly rejected.
- Corrected the v1 producer requirements and previous architecture test wording: classify disabled ranges by type 6, validate complete 24-byte reserved-bit constraints, ignore incomplete extension bytes for 20–23-byte responses, and never promote non-type-1 ranges to usable RAM.
- Documentation/source-audit only. No loader implementation, tests, build, firmware, or QEMU runtime was changed or executed.
- Reference: ACPI 6.6 Tables 15.1, 15.4, and 15.5, https://uefi.org/specs/ACPI/6.6/15_System_Address_Map_Interfaces.html .


## 2026-11-21 — Multiboot2 serialization and PMM reserved-overlap audit

- Inspected the current native producer in `boot/native_stage2.asm::build_mb2_info` and kernel consumer in `kernel/memory.c::physical_memory_init`.
- Verified the current native layout: E820 staging at `0x5000` (maximum 772 bytes), MBI at `0x6000`, one mmap tag with 24-byte entries/version 0, and an 8-byte end tag. At the 32-entry capacity the MBI is at most 800 bytes; the two fixed staging buffers do not overlap.
- Verified that the producer copies E820 records in firmware order, does not sort/split/merge overlaps, and copies E820 types without promoting non-type-1 values to type 1. It zeroes the Multiboot2 entry reserved dword. A type-6 disabled record remains type 6, which is non-usable under Multiboot2's type rules.
- Found that the producer still treats E820 extended-attribute bit 0 as an enabled flag and rewrites the output type to 2 when it is clear. ACPI 6.6 instead reserves bit 0 (must be 1) and bits 2:1 (must be 0); invalid complete attributes must be rejected, not interpreted as an enable flag. The fallback is conservative but is a real producer/specification mismatch.
- Confirmed a PMM safety gap: the parser only marks type-1 entries available and never applies reserved/disabled/unknown entries as exclusions. An available type-1 interval overlapping a reserved interval can therefore become allocator-visible; source order does not fix this. Reserved-wins normalization is required before any bitmap mutation.
- Confirmed additional parser gaps: no exact-one-mmap requirement; no `entry_version == 0` validation; no multiple-of-8 check for `entry_size`; partial trailing mmap bytes are silently ignored; and the first type-0 tag terminates parsing without validating end-tag size 8 or requiring its aligned end to equal `total_size`. The MBI alignment/accessibility-before-first-dereference gap remains.
- Checked arithmetic nuance: the MBI base-plus-total-size overflow check and total-size ceiling occur before tag iteration, so tag traversal is bounded by that validated MBI interval; this does not replace explicit end-tag and mmap payload validation.
- Added the detailed producer/parser contract and regression matrix to `docs/BOOT-ARCHITECTURE.md`.
- Documentation/source audit only. No kernel, loader, parser, PMM, tests, build, firmware, or QEMU runtime was changed or executed. No runtime PASS is claimed.
- Reference: GNU GRUB Multiboot2 Specification, sections 3.6.1, 3.6.2, 3.6.8: https://www.gnu.org/software/grub/manual/multiboot2/html_node/Boot-information-format.html .


## 2026-11-21 — Module, ACPI RSDP, and framebuffer ownership audit

- Inspected exact PR-branch sources: `boot/native_stage2.asm`, `boot/grub.cfg`, `kernel/memory.c`, `kernel/kernel.c`, `kernel/display.c`, and `kernel/include/display.h`.
- Native stage-2 emits only mmap and end tags. Kernel PMM parser recognizes mmap type 6 only; it ignores module type 3, framebuffer type 8, and ACPI old/new RSDP types 14/15.
- PMM reserves low memory, kernel image extent, and MBI only. Module payload ranges are not reserved. A GRUB-supplied module could therefore be overwritten by a subsequent PMM allocation. The native BIOS producer currently does not emit modules, so this risk is specifically for boot paths that supply them.
- No active RSDP parser/consumer was found in the inspected boot path. Signature, 20-byte checksum, revision policy, extended length/checksum, tag bounds, and physical accessibility are not validated there.
- `kernel/display.c` has a generic display backend and synthetic self-test address `0xE0000000`, but no Multiboot2 framebuffer parser or firmware framebuffer mapping. Existing API checks dimensions, `pitch >= width`, nonzero framebuffer/size, and maximum dimensions; it does not check bytes-per-pixel row size, checked `pitch * height`, physical end overflow, format-specific tag payloads, or PMM/device-aperture ownership. `pitch` is bytes while `width` is pixels, so `pitch >= width` alone does not prove row validity.
- Added module validation/reservation/release semantics, ACPI old/new RSDP validation, framebuffer variant/geometry/arithmetic/mapping requirements, cross-object ownership rules, and malformed-input regression matrices to `docs/BOOT-ARCHITECTURE.md`.
- Documentation/source audit only. No implementation, executable tests, build, firmware, or QEMU runtime changed or executed. No runtime PASS is claimed.
- Reference: GNU GRUB Multiboot2 Specification, boot-information format, module tag 3, framebuffer tag 8, ACPI old/new RSDP tags 14/15: https://www.gnu.org/software/grub/manual/multiboot2/html_node/Boot-information-format.html .


### BIOS/GRUB adapter convergence and early physical-access audit — 2026-11-21

- Rechecked `boot/entry.asm`, `boot/native_stage2.asm`, `kernel/kernel.c`, and `kernel/memory.c` against the v1 producer/consumer contract.
- Both current legacy paths converge on the same 32-bit `_start` entry and then the same `kernel_main` / Multiboot2 PMM parser. GRUB supplies Multiboot2 magic plus its information pointer; native BIOS supplies its distinct legacy magic plus the stage-2-built Multiboot2-compatible block at `MB2_BUFFER`. The native producer currently places that block at physical `0x6000`, whereas the GRUB-supplied Multiboot2 information block is not guaranteed by the protocol to be below 1 GiB.
- `_start` saves the incoming magic and information address in 32-bit storage, creates only a 0..1-GiB identity map using 2-MiB pages, and forwards the original values to C. `physical_memory_init` dereferences the information pointer to read `total_size` before establishing that the complete block is accessible in that map. This confirms an early-access fault risk for a valid GRUB block outside the mapped range; it is not evidence that current GRUB always places it there.
- The current native low-address MBI is within the bootstrap identity map, but that placement is an implementation detail of the legacy BIOS adapter, not a guarantee that the future v1 ABI or every producer can rely on. The v1 adapter must either construct/copy its complete normalized handoff into a verified early-accessible region or establish temporary mappings before any dereference. It must validate the entire source and destination intervals, not only their first byte.
- The v1 contract's MAXPHYADDR discovery and validation must precede physical-object access. A physical address being below MAXPHYADDR does not imply it is currently mapped or safe to dereference. Keep three independent checks: (1) non-wrapping interval within MAXPHYADDR, (2) accessible through the active early virtual mapping or a deliberately established mapping, and (3) ownership/reservation plus non-aliasing. Framebuffer MMIO is a special case: validate its physical interval and mapping attributes, but do not read/dereference it as ordinary RAM during early parsing.
- The current kernel entry ABI is still legacy: `kernel_main(uint32_t boot_magic, uint32_t boot_info)` and `physical_memory_init(uint64_t multiboot_info_address)` consume the Multiboot2-compatible block. No v1 magic dispatch, 64-bit v1 handoff pointer path, normalized v1 object, or shared BIOS/GRUB v1 adapter was found in the inspected sources. The two legacy inputs therefore do not yet converge on a validated v1 model; the architecture document describes a migration target only.
- Required convergence rule: each producer-specific adapter must translate its source into the same canonical v1 semantic object (same sorted/disjoint memory map, reserved-wins result, module classification/ownership, ACPI copy semantics, framebuffer format/physical span, boot-device identity semantics, and retained-allocation inventory). Do not compare raw source descriptors byte-for-byte: E820, Multiboot2, and future UEFI descriptors have different encodings and metadata. Compare the normalized v1 result and rejection behavior for equivalent fixtures.
- Required ordering before PMM publication: establish CPU physical-width capability; validate/copy source metadata through an accessible mapping; validate every v1 in-allocation region and external physical interval; normalize all firmware ranges with checked arithmetic and reserved-wins splitting; validate pairwise object aliases and ownership coverage; calculate the 1-GiB allocator intersection without treating clipping as validation; then atomically publish the completed map and reservations. Any failure before the final commit must leave allocator state unchanged and halt before allocation.
- Regression matrix additions: native MBI at its current low address and at exact 1-GiB boundary cases; GRUB MBI wholly below, straddling, and wholly above 1 GiB; source block whose first byte is mapped but final byte is not; v1 block copied to an early mapped destination; physical range below MAXPHYADDR but unmapped; physical range mapped but above MAXPHYADDR; framebuffer MMIO above 1 GiB accepted without early dereference; and equivalent E820/Multiboot2 fixture pairs producing identical canonical v1 records and identical accept/reject outcomes.
- This remains a source audit and specification update only. No ABI/parser/adapter implementation, executable test, build, firmware test, or QEMU runtime was changed or run.



### PMM atomicity and firmware-reserved page ownership audit — 2026-11-21

**Exact source paths reviewed:** `kernel/memory.c` (`physical_memory_init`, `mark_available`, `reserve_range`) and `kernel/kernel.c` (`kernel_main` caller).

**Confirmed parser-state mutation before complete validation**
- `physical_memory_init` clears the global page/managed/user bitmaps and counters before it validates the MBI pointer, total size, tags, mmap structure, or all entries.
- While iterating the mmap tag, it calls `mark_available` immediately for each type-1 entry. A malformed later tag/entry can then return an error after earlier records have already modified the global allocator state. This violates the v1 atomic-publication contract: reject must leave the pre-call allocator state unchanged.
- Scope qualification: the current `kernel_main` caller checks the nonzero return and enters a permanent `cli; hlt` loop before announcing PMM online or allocating a test page. Thus this audit does not claim the current boot continues allocating after this parser error. The defect is still real parser-side partial mutation and prevents safe reuse, recoverable error handling, and a strict transactional contract.
- Required architecture: parse into bounded temporary descriptors; validate the complete MBI/tag/end-tag/mmap structure and every checked interval; normalize all records and ownership; compute the final allocator page set in scratch state; only then publish all bitmap/counter state in one commit. Every failure path before commit must preserve the previous PMM state byte-for-byte (or preserve an explicitly documented uninitialized state).

**Confirmed firmware-reserved overlap gap**
- The current parser invokes `mark_available` only for Multiboot2 type-1 entries. It does not use firmware non-available entries as exclusions and does not split overlaps with reserved/disabled/unknown ranges before making pages allocatable.
- `mark_available` rounds usable intervals inward: first page is ceil(base/4 KiB), final page is floor(end/4 KiB). `reserve_range` rounds explicit reservations outward: first page is floor(base/4 KiB), final page is ceil(end/4 KiB). Those rounding directions are individually conservative, but they do not solve firmware-map overlap because firmware-reserved intervals are never passed to `reserve_range` or otherwise subtracted.
- Example: usable `[0x100000,0x102000)` plus reserved `[0x101000,0x101001)`. The usable pass can mark both 4-KiB pages free; the reserved byte lies in the second page, but no firmware-reserved exclusion clears it. The second page can therefore be returned by PMM despite containing reserved memory.
- Required rule: normalize all firmware intervals before page admission. For every page intersecting the allocator window, it is allocatable only if the complete page is covered by usable RAM and no byte of that page intersects any reserved, disabled, unknown, device, or otherwise non-usable interval. Reserved wins independent of descriptor order. Partial-page usable coverage is insufficient; any partial-page non-usable overlap excludes the entire page.
- Explicit boot-object reservations (kernel, MBI, modules, RSDP copies, retained loader allocations) must be applied to the same scratch ownership model before commit. MMIO apertures remain device mappings and never become PMM RAM pages.

**Regression matrix additions**
- Atomicity: valid usable entry followed by truncated tag; valid usable entry followed by malformed mmap stride; malformed second mmap entry; duplicate mmap tag; missing/early/non-final end tag; checked-add overflow in a later entry. Snapshot every bitmap/counter before call and assert exact unchanged state after each rejection.
- Reserved-wins ordering: usable then reserved, reserved then usable, duplicate and overlapping reserved records, type-6 disabled, unknown type, and adjacent reserved intervals. Results must be order-independent.
- Page boundaries: reserved byte at page start, final byte, and middle; reserved interval crossing a page boundary; usable interval ending one byte short of a full page; usable interval covering exactly one page; adjacent usable pages; exact 1-GiB allocator end; interval starting at 1 GiB; valid range crossing 1 GiB; arithmetic overflow near UINT64_MAX.
- Ownership composition: firmware-reserved page overlapping kernel/MBI/module/RSDP/retained allocation; object reservation adjacent to a usable page; object interval partial-page overlap; MMIO aperture sharing a 4-KiB page with reported usable RAM (page excluded from PMM and mapped only with device semantics).
- Allocation oracle: after successful normalization, allocate every page in a small synthetic window and prove no returned page intersects any non-usable byte or retained object; compare output for permuted input descriptor order.

**Status:** source audit and documentation/test-plan update only. No PMM implementation, executable test, compiler run, kernel build, firmware test, or QEMU runtime was changed or run.


### PMM bitmap residency and allocator-window audit — 2026-11-21

**Exact source paths reviewed:** `kernel/memory.c`, `kernel/include/memory.h`, and `kernel/linker.ld`.

- `PROSENJIT_PHYS_LIMIT` is exactly 1 GiB and the page size is 4096 bytes, yielding 262,144 allocator pages. `BITMAP_WORDS` is 4096, so each 64-bit bitmap occupies 32 KiB and the three static bitmaps (`page_bitmap`, `managed_bitmap`, and `user_bitmap`) occupy 96 KiB in total, excluding counters and alignment.
- The linker places `.bss` between `__kernel_bss_start` and `__kernel_bss_end`, with `__kernel_start` at the image start and `__kernel_end` after the aligned BSS. `physical_memory_init` reserves the complete `[__kernel_start, __kernel_end)` interval after importing available pages. Therefore the bitmap backing storage is covered by the kernel reservation in the current linker layout; no bitmap-self-allocation defect was confirmed in this audit.
- The allocator deliberately clips its managed physical window to 1 GiB, matching the current bootstrap identity-map limit. This is a scope limit, not validation of firmware intervals above 1 GiB: the v1 adapter must validate the complete physical interval and ownership before deriving the allocator-window intersection. A range crossing the limit must be clipped only after checked non-wrapping arithmetic and reserved-wins normalization.
- Page zero is excluded by the existing low-memory reservation, and `physical_page_alloc` uses physical address zero as its failure sentinel. Preserve this invariant explicitly in the v1 allocator contract and tests.
- The current initialization order still clears global bitmap state and incrementally calls `mark_available` before complete MBI validation; the transactional failure finding recorded above remains. Likewise, current `reserve_range`/ `mark_available` silently clip overflow or out-of-window intervals and do not replace the required producer-side checked interval validation.

**Regression requirements:** assert the compiled bitmap sizes and BSS containment; assert the complete kernel extent (including all allocator metadata) is excluded after PMM initialization; verify page zero is never returned; test exact 1-GiB end, a range crossing 1 GiB, a range beginning at 1 GiB, and overflowing intervals before clipping; verify the same canonical allocator map for descriptor permutations.

**Status:** source/linker audit and documentation only. No allocator implementation, executable test, compiler run, kernel build, or QEMU runtime was changed or run.


### Open-source reuse audit for Boot Protocol v1 — 2026-11-21

**Policy applied:** reuse-first, but only after source, license, architecture fit, and validation quality are checked. No third-party code is imported by this audit.

- Reviewed `littlekernel/lk`'s `LICENSE` (MIT) and `platform/pc/platform.c`. Its Multiboot/EFI memory-map path is useful as an implementation reference, but its `parse_multiboot_mmap` iterates by integer division over the supplied byte length and its arena helper clips to the current physical-map window. It is not a drop-in v1 trust-boundary parser: it does not establish the v1 contract's exact tag/entry framing, reserved-wins normalization, complete ownership checks, or transactional no-partial-publication guarantee. **Decision: reference only; do not copy the parser.**
- Reviewed `Limine-Bootloader/limine-protocol`'s `LICENSE` and `include/limine.h`. The protocol header declares SPDX `0BSD` and provides a fixed-width request/response ABI for Limine. It is a separate boot protocol, not an implementation of ProsenjitOS Boot Protocol v1. **Decision: keep as a candidate optional boot-producer/adapter interface for a later, separately scoped milestone; do not replace the ProsenjitOS ABI or make Limine mandatory.** This audit verified the protocol repository's license only; it did not verify the separate Limine bootloader repository's complete licensing/redistribution terms.
- The current `kernel/memory.c` Multiboot2 parser remains legacy code and is not suitable for direct reuse as the v1 parser. Existing source findings remain: missing exact-one-mmap and final end-tag validation, missing mmap entry-version/stride checks, tolerated partial trailing records, no reserved-wins overlap normalization, and allocator state mutation before the complete input has been validated.
- No suitable standalone permissively licensed C parser was verified as a drop-in match for the ProsenjitOS v1 wire contract. The safest and likely smallest implementation is a small freestanding C parser with a host-testable pure validation core, using the reviewed projects as references rather than importing unrelated boot protocols.
- Next dependent implementation remains: shared fixed-width ABI header with compile-time size/offset assertions, then pure host parser and malformed-input tests, then GRUB/Multiboot2 adapter. Native BIOS producer migration remains after the GRUB adapter. Preserve both existing legacy paths until both boot integrations pass.

**Status:** source/license audit and decision record only. No third-party source was copied, no kernel/loader source changed, and no build, executable parser test, firmware test, or QEMU runtime is claimed.


### PMM allocation/free ownership and synchronization audit — 2026-11-21

**Exact source paths reviewed:** `kernel/memory.c`, `kernel/include/memory.h`, `kernel/usb_dma.c`, `kernel/paging.c`, `kernel/address_space.c`, `kernel/heap.c`, `kernel/elf_loader.c`, and `kernel/thread.c`.

**Verified positive properties**
- `physical_page_free` rejects unaligned, out-of-window, unmanaged, and already-free pages. A successful free clears the user-mappable bit, sets the free bit, and increments the free counter exactly once; a second free is ignored.
- `physical_page_free_contiguous` validates alignment, nonzero count, complete in-window extent using subtraction-safe bounds, and every page's managed/allocated state before changing any bitmap. Its mutation pass then clears user classification, sets each free bit, and updates `free_pages` by the validated count. This is all-or-nothing for the validation failures represented by its current state checks.
- `physical_page_alloc_contiguous` validates nonzero bounded page count, power-of-two page alignment, free-page capacity, and scans for a complete run of managed+free pages before committing the run. The USB DMA wrapper adds a separate fixed-size ownership registry, allocation IDs, and a lock; it validates the exact registry tuple before scrubbing and freeing a DMA allocation.
- Existing kernel consumers use single-page allocation/free for page-table, heap, ELF, address-space, and thread-stack lifecycle; the USB DMA path uses the contiguous API and its registry. No direct caller misuse was established by this source pass.

**Contract gaps / requirements**
- The generic PMM API has no per-allocation provenance record. `physical_page_free_contiguous(address,count)` proves that every page is currently managed and allocated, but cannot prove that the caller owns that exact run as one allocation rather than a combination of independently allocated pages. The USB DMA wrapper supplies that stronger ownership proof for its own allocations; other future contiguous consumers must provide an equivalent token/registry or the PMM API must grow one.
- The generic PMM functions contain no lock or atomic bitmap/counter protocol. This audit does not assert a currently reachable SMP race because the execution topology was not established here. The architecture contract must nevertheless state that all PMM state transitions are serialized (including interrupt/re-entrant contexts), or add allocator synchronization before concurrent CPUs/contexts can call allocation/free paths.
- The single-page API does not expose an allocation token or distinguish page-allocation classes; it relies on the caller's lifecycle ownership. Preserve the invariant that a page is unmapped and no longer referenced before it is returned to PMM. A user-mappable bit is a classification, not a substitute for mapping-reference accounting.
- `free_pages`, `total_pages`, `managed_bitmap`, `page_bitmap`, and `user_bitmap` must be checked as one invariant set: free implies managed; allocated managed pages are not free; reserved pages are not managed; user-mappable implies managed and allocated; `free_pages == popcount(page_bitmap)`; and `total_pages == popcount(managed_bitmap)`.

**Regression requirements:** mixed single-page and contiguous allocations; freeing a span containing one already-free or unmanaged page must leave all pages and counters unchanged; unaligned/zero/overflow/out-of-range frees; adjacent independent allocations passed to generic contiguous-free (define whether caller contract or token validation rejects); double-free; user classification cleared on every successful free; failed free preserves all bitmap/counter snapshots; interleaved allocate/free under the documented serialization mechanism; and DMA stale-token, duplicate-free, and registry-exhaustion cases.

**Status:** source audit and specification update only. No PMM implementation, executable tests, compiler run, kernel build, or QEMU runtime was changed or run.

### Address-space page-table allocation rollback audit — 2026-11-21
- Reviewed `kernel/address_space.c::address_space_map_user_page` on the PR branch.
- Confirmed two early-return classes can leak newly created hierarchy pages: after allocating/attaching a PDPT, validation of an existing PDPT entry can fail without detaching/freeing that PDPT; after creating a PD as well, validation of an existing PDE can fail without reclaiming either newly created ancestor.
- The leaf PTE is not installed on these paths. The defect is leaked page-table pages and retained empty/partial parent entries after a failed mapping, not a successful user mapping.
- Existing allocation-failure and occupied-leaf rollback branches do not cover these permission/large-page validation returns. Correct rollback must detach parent entries before freeing only levels created by this call, preserving pre-existing hierarchy.
- Added regression cases for invalid/supervisor-only/large-page PDPT and PDE entries, pre-existing versus newly created ancestors, allocation failure at each level, occupied leaf, bitmap/counter snapshots, unrelated mapping preservation, and repeated fail/retry cycles.
- Documentation/source audit only. No implementation, executable tests, compiler/build, or QEMU runtime was changed or run. Finding remains open.


### PMM consumer process-teardown dependency cross-check — 2026-11-21
- Traced allocator-backed process teardown through `process_wait()`, `process_release_resources()`, `process_unregister()`, and `thread_reap_process()` on the exact PR branch.
- Confirmed the ordering hazard already specified in `docs/NATIVE-SPAWN-CONTRACT.md`: wait closes handles and destroys the address space before final unregister runs the stronger per-thread kernel-stack/TSS-RSP0/current-RSP preflight. If that late preflight rejects, `process_wait()` restores the process to ZOMBIE even though handles/address space may already be gone. This is a cross-subsystem lifecycle dependency, not a newly identified PMM bitmap defect.
- Required gate: perform complete non-mutating thread-stack/TSS/RSP and inactive-CR3 validation before the first destructive resource release, validate handle entries before close, and make the commit phase non-failing or explicitly retryable. Retain the full fault-injection matrix in `docs/NATIVE-SPAWN-CONTRACT.md`; do not treat PMM correctness as sufficient proof of safe teardown.
- Updated `docs/BOOT-ARCHITECTURE.md` with a cross-reference so boot/PMM ownership work records this downstream lifecycle dependency without duplicating its full specification.
- Source review/documentation only. No lifecycle/PMM implementation, executable tests, compiler/build, or QEMU runtime changed or run.


### Kernel page-table reclamation audit — 2026-11-21
- Compared kernel `paging_unmap_page()` with user `address_space_unmap_user_page()` on the exact PR branch.
- Confirmed kernel unmap clears the leaf PTE and executes `invlpg`, but never checks/reclaims empty PT/PD/PDPT levels. The user unmap path does reclaim empty hierarchy levels. Kernel table pages allocated by successful mappings can therefore remain allocated after all leaves in a branch have been unmapped; repeated use of fresh hierarchy branches can accumulate page-table metadata.
- This is not a claim that kernel unmap should free the leaf physical page; leaf-page ownership remains with the caller. Any reclamation must detach parent entries first and prove the child is empty and exclusively owned, preserving shared/bootstrap and large-page mappings.
- Added contract and regression requirements for fresh branch map/unmap/re-map, live siblings/final sibling, MMIO rollback/unmap, parent-entry and PMM counter snapshots, and caller-owned leaf lifetime.
- Source-confirmed specification finding only. No paging implementation, executable test, compiler/build, or QEMU runtime changed or ran.


## 2026-11-21 — Upstream boot-protocol reuse and license cross-check

- Inspected the Limine protocol specification/header and Limine v12.x source licensing. Limine is useful as a reference for protocol revisioning, explicit feature availability, fixed-width C declarations, and loader/kernel separation; its 64-bit pointer/request-response ABI is not interchangeable with the approved ProsenjitOS v1 128-byte self-identifying offset-based ABI.
- Inspected `rust-osdev/multiboot2`. Its no_std parser provides an independent reference for Multiboot2 tag-sequence and end-tag validation, but it is Rust and cannot be linked directly into the current freestanding C/assembly build. Its load API requires the caller to ensure the entire reported source range is readable, reinforcing that ProsenjitOS must validate addressability before parsing.
- Cross-checked the GNU GRUB Multiboot2 specification as the compatibility contract for source tag framing, mmap entry stride/version, modules, ACPI, and framebuffer metadata. GRUB implementation code is not being copied into the MIT-licensed ProsenjitOS tree; independently implemented adapter logic avoids importing GPL-covered implementation files.
- License findings recorded: Limine protocol header/repository is 0BSD; Limine bootloader source is BSD-2-Clause; rust-osdev/multiboot2 is MIT OR Apache-2.0; GNU Multiboot2 manual carries its own copying conditions; GRUB source includes GPL-3.0-or-later files. Any future copied file must be pinned to a commit, reviewed individually, and accompanied by the required notice/license material.
- Decision: upstream projects are reference/test-oracle inputs only. ProsenjitOS v1 remains the canonical kernel-facing ABI; GRUB/Multiboot2 and future loaders must normalize into it. No upstream source was copied and no parser/header/producer/runtime behavior was implemented by this audit.
- Documentation-only update in `docs/BOOT-ARCHITECTURE.md`; no build, host test, firmware test, or QEMU run is claimed.


### Canonical v1 map versus firmware-source descriptor consistency — 2026-11-21
- Final consistency review found that the phrase “overlapping memory-map records are invalid” could be read as rejecting overlapping raw E820/Multiboot2/UEFI source descriptors, contradicting the required reserved-wins normalization tests.
- Clarified the contract: canonical v1 output must be sorted and non-overlapping; source descriptors may be unsorted/overlapping and must be normalized before publication, with reserved/disabled/unknown ranges taking precedence over usable RAM.
- This is a documentation precision fix only. No parser, producer, kernel code, executable test, build, firmware test, or QEMU runtime changed or ran.


### UEFI descriptor attribute and unaccepted-memory audit — 2026-11-21
- Cross-checked the future UEFI producer contract against UEFI Specification 2.11, especially the post-ExitBootServices memory-type table and the `EFI_MEMORY_RUNTIME` descriptor attribute.
- Found the type-only wording insufficient: a descriptor carrying `EFI_MEMORY_RUNTIME` must remain preserved/non-usable regardless of its nominal memory type. Added this attribute-level exclusion so a loader cannot accidentally admit runtime-mapped memory merely because its type otherwise appears eligible.
- Made the UEFI classification explicit: loader code/data, boot-services code/data, and conventional memory are only candidates for v1 usable RAM after ExitBootServices and complete live-object carve-out; runtime, reserved, ACPI reclaim/NVS, unusable, MMIO/port-space, PAL, persistent, unaccepted, and unknown/vendor-defined types remain non-usable under the conservative v1 policy. Unaccepted memory requires a future explicit acceptance implementation; ACPI reclaim/NVS remain reserved for this v1 policy.
- Expanded the future UEFI producer test matrix for all memory types, runtime-attribute override, unaccepted-memory exclusion, persistent memory, and ACPI reclaim/NVS lifetime.
- Official references: UEFI Specification 2.11, Chapter 7 memory-type usage after ExitBootServices and `EfiUnacceptedMemoryType`; ACPI/UEFI memory-type mapping table. See https://uefi.org/specs/UEFI/2.11/07_Services_Boot_Services.html and https://uefi.org/htmlspecs/ACPI_Spec_6_4_html/15_System_Address_Map_Interfaces/uefi-getmemorymap-boot-services-function.html.
- Documentation/specification only. No UEFI loader exists in the inspected boot tree; no UEFI implementation, executable tests, build, firmware boot, or QEMU runtime was changed or run.


### ACPI root-table ownership and lifetime audit — 2026-11-21
- Cross-checked the RSDP contract against ACPI Specification 6.6 sections 5.2.5–5.2.8. The RSDP only supplies an RSDT/XSDT physical pointer; it does not imply that the root table or its child tables have been copied, mapped, validated, or transferred into kernel ownership. ACPI-compatible systems must use XSDT when present.
- Found the v1 contract validated and reserved the RSDP bytes but did not fully define the next ownership boundary for the root/table pointers. Added requirements to validate every physical range and checked table length before dereference, map the complete bytes read, validate SDT signature/length/checksum and root-entry stride, and handle FACS under its distinct live-structure rules rather than treating it as an ordinary checksummed SDT.
- Clarified that ACPI tables may lie above the early 1-GiB identity map; early boot must not follow RSDT/XSDT pointers until a suitable mapping exists. The v1 map collapses non-usable classes and has no ACPI reclaim state, so ACPI reclaim and NVS remain excluded from PMM under this version; copying the RSDP or discovering/parsing tables is not permission to free them. NVS/FACS storage remains preserved while required.
- Added root-pointer, full-table mapping, signature/length/checksum, entry-array divisibility, invalid child-pointer, and FACS/lifetime regression cases.
- Official reference: ACPI Specification 6.6, sections 5.2.5–5.2.8, https://uefi.org/specs/ACPI/6.6/05_ACPI_Software_Programming_Model.html.
- Documentation/specification only. No ACPI subsystem, parser, mapping implementation, executable tests, build, firmware test, or QEMU runtime was changed or run.


### ACPI/UEFI source and physical-mapping audit — 2026-11-21
- Reviewed the current PR-head source for ACPI and UEFI entry points, then traced the physical mapping APIs. No executable ACPI RSDP/XSDT/RSDT parser or UEFI System Table/Boot Services/GetMemoryMap/ExitBootServices loader implementation was found; these remain future requirements.
- Confirmed `paging_init()` identity maps only the first 1 GiB and `paging_map_page()` rejects physical addresses at/above that limit. `paging_map_mmio_region()` can map higher physical addresses but applies write-through/cache-disable device flags, so it must not be reused for ordinary cacheable ACPI table RAM. A separate bounded RAM/firmware-table mapping API is required before ACPI tables above 1 GiB can be consumed safely.
- Found a physical-width validation gap in the high-physical MMIO mapper: its range limit is a fixed 52-bit PTE mask and is not checked against CPUID-derived MAXPHYADDR. A machine with a smaller supported width must reject addresses above its actual limit even if they fit the PTE field mask.
- Reconfirmed the legacy `physical_memory_init()` path clears PMM state before full input validation and incrementally marks type-1 Multiboot2 entries available; it is not a canonical v1 parser and does not implement reserved-wins normalization.
- Added follow-up tests for ACPI map-below/above-1-GiB, correct RAM-vs-MMIO cache attributes, page-table allocation rollback, and runtime MAXPHYADDR enforcement.
- ACPI reference: ACPI Specification 6.6, sections 5.2.5–5.2.8; the RSDP supplies physical root-table pointers and ACPI requires XSDT when present: https://uefi.org/specs/ACPI/6.6/05_ACPI_Software_Programming_Model.html. UEFI reference: UEFI Specification 2.11 memory-map and post-ExitBootServices rules: https://uefi.org/specs/UEFI/2.11/07_Services_Boot_Services.html.
- Source-level audit and documentation only. No implementation, test, build, firmware boot, or QEMU runtime was changed or executed.


### PMM transaction and entry-handoff source audit — 2026-11-21
- Reviewed `kernel/memory.c`, `kernel/kernel.c`, `kernel/include/memory.h`, and `boot/entry.asm` at the then-current PR head. Confirmed PMM global bitmaps/counters are cleared before input validation; the MBI header is dereferenced before proving its full physical accessibility; parser does not require an exact terminal end tag or exactly one mmap; mmap `entry_version` and partial trailing stride bytes are not rejected; and source intervals are admitted incrementally without reserved-wins normalization.
- Confirmed `mark_available()`/`reserve_range()` clip overflow/out-of-window ranges rather than serving as strict source validation, and only low memory, kernel image, and MBI are reserved in this initialization path; module/retained loader objects are not discovered here.
- Confirmed `boot/entry.asm` stores EAX/EBX into 32-bit legacy slots and passes `kernel_main(uint32_t,uint32_t)`; there is no v1 magic dispatch or 64-bit handoff pointer in this path. The two legacy magic constants are distinguished, but both currently flow to the Multiboot2 tag parser; the canonical v1 object remains future work.
- Added required implementation ordering and negative-test matrix for pure parsing, exact tag/mmap framing, safe pointer accessibility, normalized temporary ownership, atomic PMM publication, module reservations, and v1/legacy adapter isolation.
- Documentation and source audit only. No implementation, executable tests, compiler/build, firmware boot, or QEMU runtime was changed or executed.


### Native BIOS E820 producer and load-range audit — 2026-11-21
- Reviewed `boot/native_stage2.asm` collector, load-range preflight, Multiboot2 map builder, and handoff. Confirmed fixed 32-entry E820 buffer fails on overflow instead of truncating; requests 24-byte records and preinitializes extended attributes to enabled for 20-byte legacy responses.
- Found returned E820 `ECX` record length is not validated before retaining/copying the entry. Added exact supported-size validation requirement (20/24 bytes unless a safe larger-prefix policy is deliberately specified).
- Found `validate_usable_range()` requires one enabled type-1 record to cover the complete load interval but does not reject overlap from reserved/disabled/unknown E820 descriptors. `build_mb2_info()` preserves descriptors and converts disabled entries to non-usable type 2, but does not normalize overlaps; current PMM ignores non-type-1 entries as exclusions. Thus reserved-wins behavior is not implemented end-to-end.
- Confirmed current MBI at 0x6000 and stage-2 scratch/bounce ranges are within low memory; kernel reserves low memory and the MBI, but this is not the future v1 retained-loader ownership model.
- Added source-order/overlap/disabled/unknown/record-size/32-entry-boundary regression cases and semantic comparison requirements for native and GRUB adapters.
- Documentation only. No assembly, implementation, executable test, build, BIOS boot, or QEMU runtime was changed or executed.


### GRUB configuration, Multiboot2 header, and native image-layout audit — 2026-11-21
- Inspected `boot/grub.cfg`: current menu contains only `multiboot2 /boot/prosenjit.elf` and `boot`; no module/initrd directive. The module reservation issue is therefore a latent/custom-config risk, not a claim that the checked-in menu currently loads a module.
- Inspected `boot/multiboot2_header.asm`: it contains only the Multiboot2 fixed header and end tag; no information-request header tag. `scripts/build.sh` validates the header with `grub-file`, validates script syntax, and verifies ISO contents, but does not prove that a runtime MBI includes the mmap tag consumed by `physical_memory_init()` or that the MBI is accessible under the kernel's early map. Added explicit header request-policy and GRUB/QEMU MBI capture requirements.
- Inspected `kernel/linker.ld`: kernel begins at 1 MiB; `.multiboot` is retained in `.text`; `__kernel_end` includes BSS. This establishes linker layout only, not adapter ownership/mapping.
- Inspected `scripts/build.sh` and native stage 1/2: kernel sector count is derived from the linked flat image and `_start` offset is resolved from `nm`; build verifies artifact layout/readback. Stage 2 validates the sector-rounded kernel destination against one enabled E820 type-1 record but does not reject overlapping reserved/disabled/unknown descriptors. Raw E820 entries are emitted without canonical normalization.
- Confirmed native boot remains a fixed-LBA disk layout, not filesystem-based kernel discovery. Added controlled module fixture and required GRUB/QEMU MBI inventory/accessibility tests.
- Documentation only. No header/config/assembly/build script, executable test, ISO build, BIOS boot, or QEMU runtime was changed or run.


### Multiboot2 information-request semantics and MBI placement — 2026-11-21
- Cross-checked GNU Multiboot2 Specification v2.0: information-request header tag type 1 has 8-byte framing and u32 requested tag IDs; adding it requires updating full header length and checksum.
- Non-optional request does not guarantee tag presence when the requested information is unavailable. Runtime parser must still require exactly one valid mmap tag before PMM initialization. Optional module/framebuffer/ACPI/EFI data must retain explicit absence semantics.
- MBI fixed header is 8 bytes, 8-byte aligned; total_size includes end tag; tag size excludes alignment padding. Specification permits MBI placement anywhere except kernel/module-reserved memory. Current entry identity map is only first 1 GiB, so the parser can fault on first total_size dereference if MBI lies above it; this is a source-level risk, not a reproduced runtime failure.
- Added requirements for header-tag/checksum tests, MBI below/above-1GiB capture or a proven placement constraint, fail-closed missing/duplicate mmap, optional absence sentinels, and retained-object ownership before PMM publication.
- Documentation only; no boot header, entry mapping, parser, allocator, tests, build or runtime changed/run.


### Early MBI reachability and bootstrap page-table dependency audit — 2026-11-21
- Traced exact source order: `entry.asm` stores EAX/EBX in 32-bit BSS, maps 0–1 GiB with one 2-MiB-page directory, enters long mode, then C initializes IDT/TSS/timer and calls `physical_memory_init`; that function dereferences MBI `total_size` before checking accessibility. `paging_init()` occurs only after PMM init/self-tests, so its later mapper cannot fix the first dereference.
- Legacy Multiboot2 i386 pointer is 32-bit and may identify an MBI above 1 GiB but below 4 GiB. Current early map only covers 1 GiB. Native stage2's fixed `0x6000` MBI does not constrain GRUB. This is a confirmed source-level reachability gap, not a reproduced crash.
- Documented viable design alternatives: map full 32-bit physical pointer domain in bootstrap static tables; create a bounded early mapping window; or enforce a loader placement guarantee only if the selected interface provides a verifiable guarantee. Generic Multiboot2 provides no first-1-GiB guarantee.
- Kept MBI reachability separate from the 1-GiB PMM managed limit; validate complete range before dereference, checked arithmetic, bounded size, alignment, and tag framing. Added boundary/crossing/overflow/early-order tests.
- Documentation only; no assembly/page tables/parser/PMM changed and no build/boot/QEMU/runtime tests executed.


### Bootstrap 4-GiB identity-map feasibility — 2026-11-21
- Current `entry.asm` has five 4-KiB bootstrap pages: PML4 + PDPT + one directory + two spare pages. It currently links only PDPT[0] and fills one 512-entry directory, mapping 1 GiB with 2-MiB pages.
- Full 0–4-GiB mapping of the legacy 32-bit MBI pointer domain requires PML4 + PDPT + four 1-GiB page directories = six pages. Current region is short by one 4-KiB page. PDPT[0..3] can reference four directories, each with 512 2-MiB identity entries.
- EBX is stored in 32-bit BSS and forwarded via ESI, which preserves the legacy 32-bit Multiboot2 pointer. A future v1 64-bit physical handoff must remain a distinct ABI path.
- Full map provides reachability only, not proof of RAM validity. Validate the complete MBI interval with checked arithmetic; reject any end beyond 4 GiB before accessing it. Do not expand PMM's separate 1-GiB managed limit merely because bootstrap mapping is larger.
- Added exact boundary and QEMU tests. Documentation only; no code or runtime tests changed/executed.


### Legacy parser atomicity and bounded staging audit — 2026-11-21
- Confirmed `physical_memory_init()` clears live PMM bitmaps/counters before validating the MBI, then calls `mark_available()` as it parses each usable mmap entry. A later malformed tag returns an error after partial live-state mutation; no rollback exists. Source-level defect only; not runtime reproduced.
- It dereferences `total_size` before checking complete MBI address arithmetic/accessibility; accepts mmap stride >=24 without checking version, ignores partial trailing records, processes duplicate mmap tags, and does not prove exactly one end tag at the exact allocation end. Tag bound uses addition form.
- It immediately admits usable entries and reserves low memory/kernel/MBI only; no reserved-wins normalization or module/retained-loader reservation.
- Specified safe layering: early adapter establishes bounded readable bytes; pure parser validates into temporary canonical model; normalize reserved-wins; build candidate PMM bitmaps separately; apply ownership reservations and viability; atomically publish only on complete success. No attacker-sized stack arrays.
- Current 16-MiB v1 allocation cap still allows a large number of records; explicit maximum record counts or bounded streaming normalization must be defined before implementation. Never truncate over-cap input.
- Added failure injection and unchanged-PMM-state regression tests. Documentation only; no code or tests executed.


### Bounded boot record policy and normalization algorithm — 2026-11-22
- Defined explicit proposed v1 caps: raw source mmap descriptors 1,024; canonical v1 mmap records 2,047; modules 256. Over-cap inputs reject; never truncate. Native BIOS existing 32-entry E820 cap remains a stricter valid producer cap.
- Derived worst-case canonical segment bound: 1,024 source intervals create at most 2,048 unique boundaries and therefore 2,047 elementary intervals before coalescing.
- Specified bounded reserved-wins sweep: validate raw descriptors; collect/sort/deduplicate boundaries; classify each adjacent interval reserved if any non-usable/disabled/unknown descriptor covers it, otherwise usable if at least one usable descriptor covers it, omit gaps; coalesce adjacent equal types; verify canonical output.
- Static scratch sizing: raw records 24,576 bytes; boundary array 16,384 bytes; canonical output 49,128 bytes; total 89,704 bytes plus small metadata. Worst-case scan about 2.1 million descriptor checks. No VLA/heap/stack input arrays or pre-PMM allocations.
- Clarified adapter/kernel split: legacy adapters parse source-specific stride and normalize; v1 kernel parser only validates canonical records and count limits, never repairs them. Modules pairwise validated under 256 cap.
- Added exact-capacity, permutation, overlap, gap, coalescing, compile-time sizing, and no-partial-publication tests. Documentation only; no code/tests executed. Proposed ABI caps require independent review before implementation.


### Normalization scratch and linker-budget cross-check — 2026-11-22
- Recomputed scratch arithmetic: 24,576 + 16,384 + 49,128 = **90,088 bytes**. Corrected prior 89,704-byte sum (384-byte arithmetic error).
- Confirmed current PMM has three 4,096-word u64 bitmaps = 98,304 bytes (96 KiB), plus three 64-bit counters.
- Known subtotal with proposed normalization arrays is 188,392 bytes (~183.98 KiB), excluding other kernel BSS, alignment, stack and optional copied module records.
- Confirmed `kernel/linker.ld` includes `*(.bss*)` in the kernel range through `__kernel_end`; `physical_memory_init()` reserves the complete kernel range, so static scratch linked into BSS is within the existing kernel reservation.
- `scripts/build.sh` does not emit a linker map/BSS report. Exact total BSS and physical-memory headroom remain unmeasured; do not assert the extra ~88 KiB is available. Require map/symbol-size evidence and low-memory QEMU validation before finalizing static capacities.
- Source/linker inspection only; no build or runtime test executed.


### Native flat-image BSS initialization audit — 2026-11-22
- Confirmed linker places bootstrap page tables, 128-KiB bootstrap stack, three IST stacks, TSS, boot register slots, and C zero-initialized globals in `.bss`.
- Native build converts ELF with `objcopy -O binary`; stage2 loads/copies only file-backed `KERNEL_BYTES` then jumps to `_start`. Inspected native stage2 has no BSS zero-fill step.
- Entry immediately stores boot magic/info in BSS and switches ESP/RSP to `stack_top`, itself in BSS; it clears page-table bytes but not all BSS. Thus native path has no established zero-initialization guarantee for stack/page tables/C globals. Source-level missing initialization; no runtime crash asserted.
- Documented required invariant and native-stage2 zero-fill approach: resolve linker BSS symbols, validate complete range against E820/reserved objects, zero before `_start`, reserve full kernel including BSS tail. Add sentinel-filled RAM tests for GRUB and native paths.
- Static normalization scratch in BSS is blocked until this is fixed and actual BSS end/headroom is measured. No source code, build, or runtime tests changed/executed.


### Native stage-2 load-range / BSS boundary follow-up — 2026-11-22
- Re-read complete `boot/native_stage2.asm`, `kernel/linker.ld`, and the native build section of `scripts/build.sh` at the PR branch.
- Confirmed stage2 validates only the bounce buffer and sector-rounded file destination. It does not validate `__kernel_bss_start..__kernel_bss_end` or the complete `__kernel_start..__kernel_end` reservation.
- Confirmed the current E820 range helper accepts one enabled type-1 record covering the request; it does not enforce reserved-wins against overlapping non-type-1 descriptors and cannot accept contiguous usable coverage split across adjacent records.
- The existing `nm -n` resolution of `_start` demonstrates a practical route to export BSS/kernel-end symbols as NASM defines. This remains a proposed build integration; no symbols were extracted from a build artifact and no ordering/headroom assertion was executed.
- Stage2 copies sector-rounded chunks; therefore BSS clearing must run after the final chunk copy and before `_start`, with explicit checks for file-end/BSS-start ordering and aliases against loader buffers. The stage2 protected-mode stack at `0x9C00` is a candidate temporary stack, not yet runtime-validated for this operation.
- Specified the required full-interval E820 ownership rule: contiguous usable coverage may span adjacent entries; any gap or overlap with reserved/disabled/unknown/non-usable descriptors rejects. Apply it to bounce, file destination, BSS tail, and complete kernel reservation.
- Added build, boundary, overlap, padding, sentinel-zero, file-preservation, and full-PMM-reservation regression requirements to `docs/BOOT-ARCHITECTURE.md`.
- Documentation-only audit. No source implementation, executable test, build, BIOS/GRUB boot, or QEMU runtime changed or ran.


### Native ELF symbol address / E820 64-bit interval follow-up — 2026-11-22
- Confirmed the linker starts at `1M`; `__kernel_start`, `__kernel_bss_start`, `__kernel_bss_end`, and `__kernel_end` are absolute linked addresses. Existing build logic subtracts `0x100000` only to derive `_start`'s flat-image offset. BSS symbols must be passed as absolute addresses or converted exactly once.
- Specified same-ELF symbol extraction and build assertions: all symbols present and within native address width; `KERNEL_LOAD == __kernel_start`; monotonic kernel/BSS boundaries; compare actual ELF program/section headers to flat-image size and sector-rounded transfer size.
- Found an additional weakness in current `validate_usable_range`: a nonzero length high dword or 32-bit carry is treated as sufficient coverage. This does not validate the full 64-bit base+length exclusive end or physical-width constraints. A valid interval extending above 4 GiB may cover a low request, but malformed/overflowing descriptors must be rejected after full-width validation.
- Reiterated that disk chunks are sector-rounded and all copies must finish before BSS zero-fill; file-end/BSS-start relation must be measured from the actual ELF, not assumed from linker source.
- Stage2 still contains the previously recorded E820 extended-attribute bit-0 interpretation mismatch; new range validation must follow ACPI 6.6 semantics and type-6 disabled classification.
- Added artifact inspection and negative build-test requirements to the architecture document. No ELF build/artifact inspection, code change, executable test, firmware test, or QEMU run was performed.


### Native E820 collector and stage-2 stack overlap source audit — 2026-11-22
- Rechecked current `boot/native_stage1.asm` and `boot/native_stage2.asm` source rather than relying on prior design notes.
- Confirmed current `collect_e820` still uses unconditional `jc .fail`; it does not implement the documented terminal-call CF completion case. This is an implementation/spec gap, not a completed fix.
- Confirmed the collector requests 24 bytes but ignores returned ECX, increments the record pointer by 24 regardless, and later consumes the extension at offset 20. It needs explicit 20-byte legacy versus 24-byte extended handling, with rejection for returned sizes below 20 or above 24.
- Calculated current fixed ranges: E820 storage `[0x5000,0x5304)` for the 4-byte count plus 32×24-byte records; maximum generated MB2 block is 800 bytes, `[0x6000,0x6320)`. These do not overlap each other or the stage2 image at `[0x8000,0xB000)`.
- Confirmed stage1 loads 24 sectors (12 KiB) at 0x8000 and stage2 pads to 12,288 bytes. `protected_entry` sets ESP to 0x9C00, inside the loaded stage2 image. The current path does not push/call after this assignment before jumping to the kernel, so no live overwrite is asserted; it is nevertheless unsafe to reuse this address as a future temporary stack for BSS clearing or helper calls.
- The real-mode stack top 0x7C00 is below the stage2 image; its actual maximum depth remains unmeasured. A future stack/scratch layout must account for its downward growth and all live loader ranges.
- The 32-record continuation-token overflow rejection is present and should be preserved. Source-order E820-to-MB2 serialization and absence of reserved-wins normalization remain separate unresolved issues.
- Added source-level regression requirements to `docs/BOOT-ARCHITECTURE.md`: carry-flag terminal behavior, returned ECX boundaries, prefilled legacy extension, exact buffer capacities, stage2 image/stack non-aliasing, and reserved temporary stack.
- Documentation/source audit only. No assembly/build/test/firmware/QEMU execution occurred. No implementation fix is claimed.


### Native BIOS build constants and transfer-boundary audit — 2026-11-22
- Confirmed `scripts/build.sh` declares `NATIVE_KERNEL_LOAD_BUFFER=0x10000` and `NATIVE_KERNEL_LOAD_LIMIT=0x18000`; only the start value participates in the stage2-overlap check. The limit is unused and neither value is passed to NASM. Stage2 separately hardcodes the same current addresses. This is configuration drift risk, not a current numeric mismatch.
- The host guard currently checks only stage2 load end against bounce-buffer start. It does not check bounce-buffer size/chunk capacity, buffer end ordering, or pairwise disjointness of all loader objects. Added requirements for shared constants, equality checks, checked arithmetic, and a complete static/runtime ownership map.
- Verified stage2 chunks are capped at 64 sectors (32 KiB), DAP uses physical 0x10000, and the protected-mode copy length is 128 dwords per sector. The current 32-KiB transfer fits exactly in `[0x10000,0x18000)`.
- Verified stage1 requests 24 sectors to 0x8000, the stage2 image is padded/checked to 12,288 bytes, and the destination range is `[0x8000,0xB000)`; the DAP transfer remains within one 64-KiB boundary.
- Verified disk image checks keep the kernel after stage1+stage2 and before the ProsenjitFS partition at LBA 2048. Current disk bounds constrain the sector count to fit the stage2 16-bit remaining counter; this does not validate physical RAM ownership.
- Confirmed copy progress advances by sector-rounded bytes. The eventual BSS clear must occur after all chunk copies and must explicitly account for final-sector padding and linker BSS boundaries.
- Added source-level regression requirements to `docs/BOOT-ARCHITECTURE.md`. No implementation, test, build, binary artifact, BIOS boot, or QEMU runtime was changed or executed.


### Native BIOS EDD partial-read handling cross-check — 2026-11-22
- Checked boot/native_stage1.asm and boot/native_stage2.asm against Phoenix EDD 1.1 section 3.2.2. Both check CF immediately after INT 13h AH=42h.
- Stage-1 does not jump to 0x8000 after a failed read. Stage-2 does not call copy_chunk_to_kernel after a failed read; it returns failure to the fatal halt path. Therefore a partially modified DAP buffer is not consumed as a complete stage image/kernel chunk.
- EDD v1.1 describes the DAP block count on error as the number read before failure. The current loader correctly treats CF-set as fatal rather than advancing by that partial count. No additional success-path DAP count check is specified by the reviewed contract.
- Verified the DAP objects are 4-byte aligned and current transfer sizes are 24 sectors at 0x8000 and at most 64 sectors at 0x10000. This does not alter the previously documented separate RAM ownership/E820/BSS findings.
- Added negative regression requirements for partial buffer mutation followed by CF set and proof that no copy/jump follows.
- Source/spec audit only; no code, build, executable tests, firmware boot, or QEMU runtime was changed or executed.


### Native BIOS A20 verification gap — 2026-11-22
- Native stage-2 only writes port 0x92 (sets A20 bit 1, clears reset bit 0) before disk loading; it does not test whether A20 is enabled or whether the write took effect.
- No BIOS, 8042, bounded retry, or verified fail-closed fallback is present. The source comment scopes the implementation to QEMU/PC BIOS targets, so this is a platform assumption/robustness gap, not a reproduced failure on the intended emulator.
- The first protected-mode copy targets 1 MiB. If A20 remains disabled, that physical range may alias low memory; E820 coverage alone cannot validate A20 state.
- Added requirements for a state-preserving A20 alias test, verified enable attempts, bounded fallback/failure, low-memory sentinel preservation, and proof that no above-1-MiB write occurs before successful verification.
- Source audit only; no code, build, executable test, hardware boot, or QEMU runtime changed or executed.


### Native BIOS protected-mode transition cross-check — 2026-11-22
- Verified the stage2 flat 32-bit GDT code/data descriptors and the dedicated 16-bit code descriptor used before clearing CR0.PE. The 16-bit far jump is explicit; the real-mode far jump follows CR0.PE clear immediately.
- The 32-bit copy stub changes SS but leaves ESP's upper bits unspecified from real mode. No stack operation occurs while the 32-bit SS is active; the return path reloads real-mode SS=0 before RET, so current code preserves the original 0x7C00 stack and 0x7BFE return address. Treat no-stack-use as a strict invariant; future calls/pushes require a known reserved ESP.
- IF remains clear during protected-mode copying. Real-mode SS/DS/ES are restored before STI. Final handoff runs with IF clear; protected_entry sets ESP=0x9C00 (inside stage2 image) and jumps directly to kernel without stack use. Do not reuse this as a temporary stack.
- Added regression requirements for encoded far-jump/descriptor verification, IF state, stack-touching instruction absence, stack sentinels, and the immediate kernel-entry stack replacement.
- Source-only audit; no assembler, disassembler, build, test, BIOS boot, or QEMU runtime was executed.


### Legacy Multiboot2 pointer accessibility ordering — 2026-11-22
- Source-confirmed: `physical_memory_init` dereferences the nonzero Multiboot2 information address to fetch `total_size` before checking whether even the first 4 bytes are accessible under the bootstrap identity map.
- `boot/entry.asm` maps only physical 0..1 GiB before calling C. Native BIOS currently places its MBI at 0x6000, but the GRUB MBI pointer is not guaranteed by this path to be inside that mapping. A nonzero unmapped pointer can fault before a parser error is possible.
- Added ordered validation requirements: alignment and checked physical interval; safely accessible fixed header; bounded total size; full-block accessibility or validated copy/mapping; only then tag dereferences. MAXPHYADDR compliance does not imply current-map accessibility.
- Added boundary/fault-injection cases at 0, 1 GiB, crossing 1 GiB, unmapped-but-in-range, arithmetic overflow, partial accessibility, and the valid native MBI address. Require controlled rejection and unchanged PMM state.
- Also require the end tag to be present, size 8, and exactly final within total_size; reject missing, duplicate, non-final, or trailing-tag layouts.
- Source audit/specification only. No implementation, executable test, build, firmware, or QEMU runtime changed or executed.


### Multiboot2 tag framing, mmap shape, and atomic publication — 2026-11-22
- Confirmed in `kernel/memory.c`: end tag handling is an unconditional break; no size-8 or exact-final-position check. Missing terminator can leave the loop without explicit rejection. A malformed/non-final end tag may be accepted when prior entries already made pages available.
- Confirmed no exactly-one mmap tag requirement. Duplicate mmap tags are processed; missing mmap is detected only indirectly if no pages become free.
- Confirmed mmap entry validation only checks `entry_size >= 24`. `entry_version` is ignored, v0 stride is not fixed to 24, and a trailing fragment smaller than a full entry is silently skipped.
- Confirmed addition-first tag bound check and aligned-next computation should be replaced with subtraction/checked arithmetic; require 8-byte information-block and total-size alignment.
- Confirmed `mark_available` mutates PMM bitmaps/counters during parsing. A malformed later tag returns an error without rolling back prior state. `kernel.c` halts on the error before announcing PMM online, so no continued allocation is claimed; transactional/no-partial-publication remains violated.
- Added acceptance matrix for malformed/missing/duplicate terminators and mmap tags, invalid versions/strides/tails, overflow/alignment boundaries, late-failure injection, and exact PMM-state snapshots on rejection.
- Documentation/source audit only; no implementation, executable test, build, firmware, or QEMU runtime changed or executed.


### Legacy PMM reserved-wins and overflow audit — 2026-11-22
- Confirmed `physical_memory_init()` processes each usable mmap descriptor immediately via `mark_available()`; non-usable/reserved/disabled/unknown descriptors are ignored. Explicit `reserve_range()` calls cover only low memory, kernel image, and MBI, not arbitrary firmware-reserved intervals.
- A page overlapped by usable and reserved/disabled/unknown descriptors can therefore become allocator-managed/free. This violates reserved-wins ownership regardless of descriptor order. Duplicate usable entries are bitmap-deduplicated, but conflicting non-usable overlaps are not handled.
- `mark_available()` treats 64-bit `base + length` wrap as an interval ending at the 1-GiB managed limit, potentially admitting a truncated prefix. Validate full-width addition first and reject overflow; clip only a valid interval to the PMM-managed intersection.
- Keep conservative page rounding: usable ranges round inward; explicit reservations round outward. Normalize all descriptors reserved-wins before candidate PMM publication and include every loader/kernel/module/firmware-owned interval.
- Required tests cover overlap order, nested/partial overlaps, disabled/unknown types, duplicate usable descriptors, page boundaries, 1-GiB intersection, UINT64 overflow, and unchanged PMM state on rejection.
- Source audit only; no implementation, executable tests, build, firmware boot, or QEMU runtime ran.


### Legacy Multiboot2 module and retained-object reservation audit — 2026-11-22
- Confirmed the legacy parser interprets only the mmap tag; all other tags are skipped structurally. It does not parse Multiboot2 module tags or reserve their `mod_start..mod_end` payload intervals.
- The post-parse reservations cover only low memory, linked kernel, and MBI. Framebuffer, ACPI data, loader workspaces, modules and other retained boot objects have no general reservation path. `reserve_range()` only clears pages previously marked managed; it cannot compensate for ownership intervals never supplied to it.
- A module payload overlapping otherwise usable RAM can therefore remain allocatable. This is a source-level gap; the current GRUB configuration has no module/initrd directive, so default-image runtime impact is not claimed.
- Require bounded module-tag validation, checked interval/accessibility, reservation before PMM publication, lifetime ownership, and explicit policy for all retained objects. Unknown ownership-bearing tags must not be silently ignored.
- Tests: module count/size/range/overflow/overlap cases, module payload sentinels under allocation stress, retained-object non-allocatability, and fail-closed behavior for unsupported ownership-bearing tags.
- Source audit only; no implementation, executable tests, build, GRUB boot, or QEMU runtime ran.


### Boot Protocol v1 and legacy PMM conformance cross-check — 2026-11-22
- The documented v1 contract already specifies canonical sorted/disjoint maps, reserved-wins semantics, checked 64-bit intervals, module/retained-object ownership, and validation before PMM publication.
- Current `kernel/memory.c` still accepts a legacy Multiboot2 information pointer; `boot/entry.asm` passes legacy magic/info into `kernel_main`. The inspected candidate paths did not reveal an implemented v1 header/parser/producer. Documentation is not implementation.
- Current legacy path is therefore non-conformant: no v1 dispatch/header validation, no normalized reserved-wins map, no module/retained-object inventory, no ACPI/framebuffer validation, and no transactional PMM publication.
- Ordered migration plan: shared ABI header/assertions; pure host parser and tests; distinct v1 kernel dispatch; temporary validated canonical map and ownership set; atomic PMM initialization; GRUB adapter; native BIOS producer; preserve legacy compatibility until all regressions pass; UEFI producer later as separate work.
- Keep one PMM implementation. Do not expose candidate allocator state until complete handoff validation and all object exclusions pass. Runtime/build gates remain pending while CL is unavailable.
- Source/specification cross-check only; no implementation or executable verification ran.


### Open-source parser reuse screening — 2026-11-22
- Screened OpenCubeOS (Apache-2.0), GatOS (custom non-commercial/no-sublicensing license), and AROS (AROS Public License 1.1) Multiboot2 C parser sources.
- OpenCubeOS contains useful tag-boundary and string-termination patterns but still dereferences the input header before proving accessibility, uses unchecked physical-end addition, breaks rather than rejects malformed/truncated tags, does not enforce an exact final end tag or exact-one/versioned mmap, and does not provide reserved-wins normalization or transactional PMM publication. Do not vendor.
- GatOS has non-commercial-only and no-sublicensing restrictions, and its parser lacks the required source-header accessibility, tag-boundary, and checked memory-interval guarantees. Reject for both licensing and technical reasons.
- AROS is useful as a mature format reference, but the inspected tag loop does not enforce a total-size bound/final terminator locally; its AROS Public License 1.1 needs separate compatibility review. No code copied.
- Keep the project's current MIT license clean. Reuse GRUB as the existing mature Multiboot2 loader, write only a narrow adapter to the ProsenjitOS v1 ABI, and keep the freestanding C v1 validator separate from GRUB internals. Preserve one PMM.
- No source copied, implementation changed, executable tests/build/firmware/QEMU run. Candidate audit only.


### Legacy mmap parser strictness follow-up — 2026-11-22
- Re-read `kernel/memory.c::physical_memory_init` at the current Phase 1 branch.
- Confirmed: mmap accepts entry_size >= 24 and does not validate entry_version; incomplete trailing entry bytes are silently ignored; duplicate mmap tags are processed; missing mmap is detected only indirectly by zero free pages; end tag is accepted without exact size/final-position validation; tag bound expression `current + tag->size > end` lacks checked addition/subtraction-first validation.
- Required adapter/parser behavior: exact expected mmap record size/version, payload divisibility, exactly one mmap, exact final 8-byte end tag, checked range arithmetic before pointer construction, fail closed before PMM publication.
- Source audit only. No code, executable test, build, firmware boot, or QEMU runtime changed or run.


### Shared ABI/header and host-test placement audit — 2026-11-22
- Inventory checked `include/abi/`, `tests/`, `boot/`, and `scripts/build.sh` on the Phase 1 branch.
- Existing ABI style is `include/abi/*.h` with include guards, fixed-width integer types, stable ABI constants, and kernel/user sharing. No boot ABI header currently exists.
- Existing `tests/` inventory has desktop-manager and Security Control Center service tests; no host-side boot parser test target was found. Current build flags are freestanding GCC with `-Wall -Wextra -Werror`, but no explicit `-std=` flag.
- Recommendation: place the eventual shared wire header under `include/abi/boot.h`; implement a pure host-testable validator shared with the kernel, enforce `sizeof`/`offsetof` assertions, and add parser-specific fixtures/target before integrating either producer. This is the next separate implementation PR after #647 specification review.
- Documentation/source inventory only; no code, executable test, build, firmware, or QEMU runtime changed or run.


### Multiboot2 mmap forward-compatible stride correction — 2026-11-22
- Cross-checked the adapter acceptance matrix against the GNU GRUB Multiboot2 specification: source mmap `entry_size` is at least 24 bytes, guaranteed to be a multiple of 8, and may be larger than 24 for future-compatible fields; `entry_version` is currently 0. The first 24 bytes contain the defined base, length, type, and reserved fields.
- Found a contradictory test-matrix phrase that grouped “entry strides greater than 24” with rejected cases, despite the implementation boundary correctly requiring support for specification-permitted larger strides.
- Corrected the matrix: accept 24-byte and larger 8-byte-multiple strides when version is 0 and the mmap payload length is exactly divisible by the stride; parse only the defined 24-byte prefix, ignore extension bytes and the source reserved dword, and reject smaller strides, non-multiple-of-8 strides, unsupported versions, and partial trailing entries. The normalized ProsenjitOS v1 map remains exactly 24 bytes per record.
- This preserves forward compatibility at the Multiboot2 adapter boundary without weakening the fixed v1 wire ABI.
- Documentation-only correction. No adapter/parser implementation, executable tests, build, firmware boot, or QEMU runtime changed or ran.
- Boot architecture documentation commit: `77ab2009c92e0e956cfdcc35e279b7d8d1ef17e2`.
- Source: GNU GRUB Multiboot2 specification, section 3.6.8, Memory map.


### Superseding Multiboot2 source-stride wording audit — 2026-11-22
- Re-scanned the complete current `docs/BOOT-ARCHITECTURE.md` after the source-stride correction. Found three older audit paragraphs that still said the adapter should require an exact 24-byte Multiboot2 source stride or ambiguously described that as a v1 adapter policy.
- Corrected those historical paragraphs: Multiboot2 source entries accept a stride >=24 that is a multiple of 8, require `entry_version == 0` and exact payload divisibility, and parse the first 24-byte defined prefix; compatible extension bytes are skipped. The normalized ProsenjitOS v1 record remains exactly 24 bytes.
- This supersedes the older exact-source-stride wording; it does not change the fixed v1 wire ABI or the separate findings about the current legacy parser.
- Documentation-only consistency correction. No parser/producer implementation, executable test, build, firmware boot, or QEMU runtime was run.


## 2026-11-22 — Native BIOS E820 returned-length audit

- Re-read `boot/native_stage2.asm::collect_e820`: the code requests 24 bytes from INT 15h/E820 but never checks the returned ECX length. Carry and SMAP signature are checked, then the response is counted and the pointer advances by 24 bytes unconditionally.
- The collector preinitializes the extended-attribute dword to 1 to support a 20-byte legacy response, but does not distinguish a complete 20-byte response from a partial 21–23-byte response. It also does not prove that the required first 20 bytes were returned before consuming base/length/type fields.
- The later range validator and Multiboot2 converter consume all 24 bytes of every counted slot. A short/partial firmware response can therefore cause stale or partially overwritten bytes to influence the map. This is a source-level input-validation gap, not a reproduced BIOS/QEMU failure.
- Required correction for a future implementation PR: save and validate returned ECX; reject values below 20 or above the 24-byte supplied capacity. For lengths 20–23, parse only the mandatory first 20 bytes and ignore any incomplete extension tail, using a deterministic synthetic extension default. For length 24, enforce ACPI 6.6 extended-attribute reserved-bit requirements (bit 0 set, bits 2:1 and 31:4 clear); bit 0 is not an enabled/disabled flag.
- Required tests: response lengths 0/1/19/20/21/22/23/24/>24, first and later malformed responses, stale-byte poisoning, and exact 32-entry capacity boundaries. Failure must not count or publish the malformed record.
- Documentation/source audit only. No code, executable tests, build, BIOS boot, or QEMU runtime changed or run.


### E820 response-length policy precision — 2026-11-22
- Tightened the preceding response-length audit against ACPI 6.6: this caller supplies a 24-byte buffer, so the accepted current shapes are exactly 20-byte legacy records and complete 24-byte records. Reject <20, partial 21–23-byte known-extension responses, and any reported length >24 (the supplied capacity).
- For a 20-byte response, the extension is absent and the staging default is synthetic only. For a 24-byte response, validate ACPI 6.6 extended-attribute reserved bits: bit 0 must be 1; bits 2:1 and 31:4 must be zero. Bit 0 is not an enabled/disabled switch. This reinforces the separately documented finding that current native stage 2 misinterprets bit 0.
- Source/specification correction only; no implementation, executable test, build, firmware boot, or QEMU runtime ran.

## 2026-11-22 — GRUB Multiboot2 memory-map request audit

- Inspected boot/multiboot2_header.asm: it currently emits the Multiboot2 fixed header and only the end tag; no type-1 information-request tag is present.
- The current kernel PMM and the planned v1 adapter both require a memory-map tag (type 6), but the image does not explicitly request it from the Multiboot2 loader. This is a protocol-contract gap even if the currently tested GRUB version supplies a map by default.
- Future header correction: add a mandatory (flags bit 0 clear) information request for tag 6, update header length/checksum and alignment, and continue to reject missing/duplicate/malformed map data in the kernel. A request does not guarantee the data is available; the Multiboot2 spec permits the requested tag to be absent when unavailable.
- Do not request module, ACPI, framebuffer, or EFI metadata until their parsers and retained-object ownership paths are implemented.
- Source/specification audit only; no code, build, GRUB boot, or QEMU runtime changed or run.


### E820 21–23-byte response compatibility correction — 2026-11-22

- A fresh ACPI 6.6 Table 15.2/15.3 and ACPI 6.5 section 15.6 example cross-check found the immediately preceding note was too strict when it rejected every returned length 21–23. The specification sets a 20-byte minimum and describes ECX as the number of bytes returned, up to the caller's buffer capacity; it does not require ECX to be exactly 20 or 24. The ACPI 6.5 example rejects only values below 20 or above the supplied descriptor size.
- Corrected policy: reject ECX <20 or >24; for ECX 20–23, consume only the guaranteed 20-byte base/length/type prefix and ignore the incomplete extension tail, retaining a deterministic synthetic extension default; for ECX 24, validate the complete extended-attribute dword including reserved bits. This prevents stale/partial extension bytes from being interpreted while preserving spec-compatible BIOS responses.
- This supersedes the immediately preceding audit sentence that rejected 21–23. No source code or executable tests changed or ran.
- References: ACPI 6.6 Tables 15.2–15.5 and ACPI 6.5 section 15.6 example.


### E820 returned-length compatibility wording reconciliation — 2026-11-22
- Reconciled earlier audit wording that mentioned only exact 20-byte and 24-byte forms. ACPI 6.6 gives a 20-byte minimum and ACPI 6.5's example rejects only below-minimum or above-buffer responses. Accept ECX 20–24 inclusive; for 20–23 consume only the first 20 bytes and ignore partial extension bytes; for 24 validate the complete extension; reject <20 or >24.
- No implementation or executable tests changed or ran.


### GRUB mandatory memory-map request implementation — 2026-11-22
- Updated `boot/multiboot2_header.asm` to add an 8-byte-aligned Multiboot2 information-request header tag (type 1, flags 0, size 12) requesting information tag type 6 (memory map). The final type-0/size-8 end tag remains aligned and present; the fixed header length/checksum are derived from the complete tag sequence.
- Updated `scripts/build.sh` with an independent parser for the linked `.multiboot` section. It checks the exact 40-byte header, magic, architecture, header length, checksum, request-tag type/flags/size/requested type, zero alignment padding, and final end tag. The existing `grub-file --is-x86-multiboot2` check remains in the ISO build path.
- This implements the earlier documentation requirement to explicitly request the mandatory mmap tag. It does not guarantee that the runtime MBI will contain a map when firmware/loader information is unavailable; the kernel must still validate exactly one complete mmap and fail closed when absent or malformed.
- No build or parser test was executed in this session. Do not mark the header/build verification gate PASS until the normal build runs and `grub-file` plus the new section parser both pass on the exact PR head.


### Boot Protocol v1 first implementation slice — 2026-11-22
- Added the packed shared ABI header and compile-time layout assertions; added a pure structural parser and an initial host-side malformed-input test program.
- Build script now compiles/runs the host test and compiles the parser into the kernel object set. This is wiring only; it has not been run in this session.
- Parser checks fixed header identity/size, 1-GiB early source bounds, reserved bytes, array sizing/offset/alignment/overlap, boot-device sentinel semantics, framebuffer geometry and arithmetic, ACPI RSDP range arithmetic, module range/type/flags, and canonical map record shape/order.
- Remaining before production integration: derive/enforce MAXPHYADDR; validate RSDP bytes/checksums; validate external object ownership, reserved-map coverage and all cross-object aliases; implement reserved-wins normalization and temporary candidate PMM publication; add kernel entry magic dispatch and the GRUB/Multiboot2 adapter. Legacy PMM parser remains active.
- No compiler, host test, CI, firmware, ISO, or QEMU test was executed or claimed. PR #647 remains Draft/unmerged; exact-head checks and independent review must be rechecked after these commits.


## 2026-11-24 — Boot Protocol v1 parser work-budget and framebuffer exclusion
- Source audit findings addressed in the PR branch: defined hard maxima of 4096 mmap entries and 256 module entries, checked before count-dependent loops; this bounds the module pairwise alias scan to 32,640 comparisons and the module/map scan to 1,048,576 entry comparisons.
- Added framebuffer-versus-usable-map overlap rejection. MMIO is still not required to be covered by a RAM-map record.
- Added regression source cases for max+1 mmap/module counts and framebuffer wholly-inside, partial-overlap, adjacent, and outside-RAM-map cases.
- Validation status: source edits only. The host parser test and full build have not yet been executed on this exact head; do not infer CI/build/QEMU success.


## 2026-11-24 — ACPI RSDP copied-byte validator
- Added `pros_boot_v1_validate_rsdp()`, a pure validator for copied ACPI RSDP bytes. It checks the 8-byte signature, revision 0's exact 20-byte length and checksum, rejects reserved revision 1, and for revision 2+ requires the declared extended length to equal the supplied size and validates both checksums.
- The helper does not dereference physical addresses. Mapping/copying the RSDP remains the responsibility of a later platform adapter after physical-width and accessibility checks.
- Added host tests for valid v0/v2 objects, truncation/extra bytes, reserved revision 1, bad signature, checksum corruption, and declared-length mismatch.
- Validation status: source/test changes only. Exact-head CI must rerun before claiming the helper tests pass.


## Boot Protocol v1 RSDP host-test build correction — 2026-11-24
- Exact-head Build/boot-test workflow exposed four calls to `make_rsdp_v2()` that omitted the required declared-length argument after the helper was generalized for 36-byte and 40-byte fixtures.
- Corrected those four test call sites to pass the 36-byte fixture length. The 40-byte valid fixture continues to pass 40 explicitly.
- This was a compile-time host-test failure; kernel build and QEMU stages were not reached. Re-run exact-head CI is required before claiming validation.


### ACPI RSDP reserved-byte validation — 2026-11-24
- Cross-check against ACPI 6.5 Table 5.3 found the revision-2+ RSDP reserved field at offsets 33–35 was not checked by the new helper.
- Updated the copied-byte validator to reject any nonzero reserved byte. Added three independent host cases, one per byte; each fixture recomputes the extended checksum after corruption so the test isolates the reserved-field rule.
- ACPI reference: https://uefi.org/specs/ACPI/6.5/05_ACPI_Software_Programming_Model.html (RSDP Structure, Table 5.3; reserved bytes at offset 33).
- This is a source/test hardening follow-up. Exact-head CI must rerun; no validation result is claimed for the new head yet.


### Boot Protocol v1 RSDP extent decision — 2026-11-24

- Resolved the documentation/API ambiguity by defining `acpi_rsdp_size` as the exact copied RSDP structure length, not the size of a larger source container or tag payload.
- Revision 0 therefore publishes exactly 20 bytes. Revision 2+ publishes exactly the ACPI-declared structure length (minimum 36 bytes); the validator's existing equality check is intentional.
- A future producer/adapter may receive a larger source container (for example, a Multiboot2 ACPI tag payload). It must first prove the declared length is within that source container, copy exactly the declared RSDP bytes into the separately owned v1 copy, and publish that exact length. Trailing source-container bytes are not part of the v1 RSDP object and are not included in its ownership range.
- Updated `docs/BOOT-ARCHITECTURE.md` field semantics and acceptance criteria. No executable code or tests changed because the current validator and existing exact-extent fixtures already implement this chosen contract.
- This resolves the mismatch in favor of the strict exact-copy interpretation; the prior phrase “no greater than `acpi_rsdp_size`” was ambiguous and is replaced.


### MAXPHYADDR / 1-GiB parser-boundary audit — 2026-11-24

- Confirmed that the isolated v1 parser currently rejects memory-map records, framebuffer MMIO, and module payloads above the 1-GiB identity-map boundary. This is stricter than the documented contract, which permits high physical memory-map ranges and high framebuffer MMIO while reserving the 1-GiB limit for early dereferenceable objects.
- Confirmed that no CPU-derived MAXPHYADDR is passed to or enforced by `pros_boot_v1_parse()`. The CPUID code in `boot/entry.asm` currently checks the extended leaf only for NX support; it does not decode leaf `0x80000008` or the PAE fallback.
- Confirmed that `paging_map_mmio_region()` uses a fixed 52-bit PTE mask rather than the executing CPU's physical width.
- Updated `docs/BOOT-ARCHITECTURE.md` with the mismatch, a split-limit implementation plan, and required host/boot regression matrix.
- No executable code or tests changed in this audit. Do not claim MAXPHYADDR validation or high-address parser support as implemented. Next implementation must introduce an immutable CPU-derived physical limit, separate it from the early 1-GiB dereference boundary, and apply it consistently to the parser and MMIO mapper.


### MAXPHYADDR decoder implementation slice — 2026-11-24

- Added `pros_boot_v1_decode_maxphyaddr()` as a pure, host-testable decoder. It consumes captured CPUID maximum-extended-leaf, leaf `0x80000008:EAX`, and leaf `0x1:EDX` values; it prefers the advertised extended leaf, otherwise requires PAE and uses the 36-bit fallback.
- Accepted widths are explicitly bounded to 32..52. The decoder returns the exclusive physical limit `1ULL << width` and writes neither output on failure.
- Added host test cases for 32-, 48-, and 52-bit widths, the 36-bit PAE fallback, absent PAE, zero/31/>52 invalid widths, and null/output-preservation failures.
- This is only the CPU-width decoding primitive. It is **not yet wired to boot entry CPUID collection, the v1 parser's physical-range checks, or `paging_map_mmio_region()`**. Existing 1-GiB parser restrictions remain until the full validated-limit plumbing and high-address regression matrix are implemented.
- No compiler, host test, kernel build, CI, or QEMU result is claimed for these commits. Exact-head workflows must run before treating this slice as validated.
- Commits: `b3ceb695add0b9db640fe58c207c6d124bf6e88d`, `c13e13a0fb2315654d8fe7cf82137aa20a03e4e8`, `42229d3caf3ef1f35637a2b430b799e0165b5545`.


### Boot CPU MAXPHYADDR capture and kernel-entry decode — 2026-11-24

- Updated `boot/entry.asm` to capture CPUID maximum extended leaf, leaf `0x80000008:EAX` when available, and leaf `0x1:EDX` before entering C. The raw values are passed through the System V x86-64 argument registers to `kernel_main`.
- Updated `kernel_main` to decode the captured values with `pros_boot_v1_decode_maxphyaddr()`, fail closed if the CPU width cannot be established, and log the width plus exclusive physical limit.
- This establishes boot-CPU capability capture and C-entry validation only. The validated limit is not yet consumed by `pros_boot_v1_parse()` or `paging_map_mmio_region()`; high-address range validation is still pending. The current legacy boot handoff also remains active.
- No compile, host-test, kernel-build, CI, or QEMU result is claimed for this new head. Exact-head workflows must validate the assembly/C ABI change.
- Commits: `6cd2dff7d39b65f4d461e91e825cdb43ace9f11e`, `a40aa98e27eb29959fddc81cb00a7d683c5d7196`.

## 2026-11-24 — MAXPHYADDR-aware boot ranges and MMIO mapping

- Added `pros_boot_v1_parse_with_limit()`, which accepts the boot CPU's decoded exclusive physical limit. The compatibility parser remains restricted to the legacy 1-GiB early identity-map window.
- Kept the 1-GiB restriction only on the handoff allocation that the parser directly dereferences. Framebuffer MMIO, module payload ranges, ACPI RSDP physical ranges, and memory-map entries are now checked against the CPU-derived physical limit instead of being incorrectly capped at 1 GiB.
- Added host regression cases for a framebuffer above 1 GiB accepted under a 36-bit CPU limit, rejected at a 32-bit exclusive limit, and rejected when its range crosses the exclusive limit.
- Added `paging_set_physical_limit()`; kernel entry installs the CPUID-decoded limit before paging setup. `paging_map_mmio_region()` now fails closed until the limit is installed and checks both the CPU limit and the architectural PTE address-field limit.
- The v1 parser is still not wired into the active legacy boot dispatch. Module/RSDP consumers must still map/copy their payloads through a validated access path before dereferencing them. No end-to-end v1 handoff is claimed.
- Exact-head CI for the source changes is running at the current PR head; no result is assumed before completion.



## 2026-11-24 — Boot Protocol v1 active dispatch and PMM integration (initial slice)

- Connected `PROSENJIT_BOOT_V1_MAGIC` to the active `kernel_main()` boot dispatch. The kernel now validates the v1 block with `pros_boot_v1_parse_with_limit()` before accepting the handoff.
- Added `physical_memory_init_from_boot_v1()` and routed v1 handoffs through it. The PMM admits only explicitly usable memory-map records inside its existing 1-GiB managed window, then reserves low memory, the kernel image, the complete handoff allocation, module payloads, copied RSDP storage, and framebuffer storage.
- The legacy Multiboot2 and legacy native handoff paths remain unchanged and continue to use the existing initializer.
- Scope is deliberately limited: this does not implement a v1 producer, GRUB adapter, UEFI loader, or safe high-physical mapping/copy API for module/RSDP consumers. The parser borrows the handoff allocation and it must remain identity-mapped; no module or ACPI payload dereference is claimed.
- Source review caught and fixed a missing closing parenthesis in the new kernel-range reservation before the current branch head was formed.
- Exact-head Build & Boot-test #11428 is still running: architecture contract validation, timer invariants, kernel/artifact build, ISO QEMU boot and exFAT check have passed; native BIOS QEMU is still in progress at the time of this entry. Conditional unrelated/ProsenjitFS checks were skipped, not passed. Security Architecture #10924 passed on the exact head.
- The v1 path itself is not yet exercised by a v1-capable producer/QEMU fixture. Do not describe this as end-to-end v1 boot validation.
- Current implementation head: `a687d68b7032063deb4f9ea953e5fb88e503d1fe`.



### Native BIOS QEMU regression compatibility fix — 2026-11-24

- Exact-head Build & Boot-test #11428 failed only at the native BIOS milestone-string assertion: the legacy handoff log had been renamed from the exact string expected by the existing test. The kernel had already built successfully and the ISO QEMU boot had passed; the failure was a compatibility regression in diagnostic text, not evidence of a bootloader runtime failure.
- Restored the existing externally consumed milestone string `ProsenjitOS: native bootloader handoff accepted` while retaining the new explicit legacy/v1 dispatch behavior.
- Commit: `b3d5a72bfbd8c433219a22c2305abebde354ef41`.
- Fresh exact-head CI is required; no PASS is claimed for this fix until the new native BIOS QEMU run completes.



### Boot Protocol v1 PMM reservation regression fixture — 2026-11-24

- Added `tests/boot_v1_pmm_test.c` to exercise the real `physical_memory_init_from_boot_v1()` implementation on the host using a parser-validated v1 handoff.
- The fixture supplies sorted usable/reserved map records and checks that allocator output is page-aligned, limited to advertised usable ranges, and excludes the kernel image, handoff page, module payload, and copied RSDP page.
- It also mutates a borrowed map view to overlap descriptors and verifies the PMM rejects it before resetting or exposing allocator state.
- `scripts/build.sh` now builds and runs this fixture alongside the existing ABI parser test. The test is part of the build gate; no PASS is claimed until exact-head CI reports it.
- This is host-side PMM integration coverage, not a bootloader-produced v1 QEMU boot. Native BIOS v1 production, GRUB adaptation, UEFI, and safe high-physical payload mapping remain open.
- Implementation commit: `b71e6726a96d3701342df718d6a1cc37086190f9`.



### v1 PMM regression fixture — compile correction and exact-head validation (2026-11-24)

- The first fixture build correctly failed at compile time because the parsed view exposes a const memory-map pointer. The negative test now mutates the backing synthetic wire buffer before invoking the PMM initializer, preserving the production API's read-only view contract.
- On exact head `eb90f123920d0bf02212b6d1563468aa43779286`, Build & Boot-test #11438 (run `45360524100`) passed: parser test, new PMM fixture, full kernel/artifact build, ISO QEMU boot, and native BIOS QEMU boot all succeeded.
- Security Architecture #10934 (run `45360524028`) passed on the same exact head.
- CI conditional unrelated suites and ProsenjitFS block-init diagnostic were skipped; they are not counted as passes.
- This validates the host-side v1 PMM reservation path and existing legacy boots, but still does not exercise a native BIOS-produced v1 handoff in QEMU.



### PMM invalid-map transactional-state regression hardening — 2026-11-24

- Strengthened `tests/boot_v1_pmm_test.c`: it now initializes a valid PMM, keeps free pages outstanding, corrupts the borrowed wire map to create overlapping descriptors, and verifies `physical_memory_init_from_boot_v1()` rejects the input without resetting or changing the live allocator's free-page count.
- It then restores the valid wire block, reinitializes, and exhaustively allocates every managed page while checking that no page escapes usable records or enters the handoff/module/RSDP reservations.
- This closes the weakness in the earlier negative test, which attempted invalid initialization only after exhausting the allocator and therefore did not prove state preservation from a non-empty state.
- Commit: `b7c11da834a9eeaa107f708da0c5ec0ab6be1be1`. Exact-head CI is running; no PASS is claimed for this additional assertion yet.


## 2026-11-24 — Native BIOS Boot Protocol v1 producer and exact-head end-to-end validation

- Added a native BIOS stage-2 producer for Boot Protocol v1. It constructs the v1 handoff from BIOS E820 records at physical address 0x6000, publishes the v1 magic, and passes the handoff address to the kernel.
- The producer validates E820 record lengths and checked range ends, requires sorted/non-overlapping records, normalizes disabled/non-usable entries to reserved, and splits the usable record containing the handoff allocation so the handoff storage itself is reserved. Invalid or ambiguous ownership coverage is rejected rather than silently published.
- The kernel's native ATA PIO real-disk diagnostic now accepts both the legacy native magic and the v1 magic, preserving the storage regression path after the handoff transition.
- Exact tested head: `34760ba4215ea67a2eb9cbe153ccad4753e59e09`.
- Build & Boot-test #11446 (run `45379977810`) completed **success** on that exact head. Security Architecture #10942 (run `45379978212`) also completed **success** on that exact head.
- Native BIOS QEMU log explicitly reported `ProsenjitOS Boot Protocol v1 validated`, PMM initialization and deep invariants, `ATA PIO real-disk block path self-test passed`, `native filesystem LBA boundary diagnostic passed`, and `ATA PIO -> MBR -> ProsenjitFS persistent mount test passed`. It also reached the USB Mass Storage BOT/SCSI, xHCI, ELF userspace, and CPL3 syscall/IPC success markers.
- QEMU was terminated by the workflow's configured timeout after the expected kernel regression markers had completed; the native BIOS boot-test step and overall workflow job concluded **success**. This is a bounded boot/regression test, not a claim that the OS ran indefinitely.
- Conditional tests excluded by the changed-path policy remain skipped, not passed. The passing native BIOS test specifically covers the v1 handoff and persistent ProsenjitFS mount path described above.
- This supersedes earlier entries that said no native BIOS v1 producer or v1 QEMU handoff test existed. Those entries describe earlier branch states only.

## 2026-11-15 — Transactional native process-spawn preparation (PR #642)

- Added a kernel-facing static ELF64 spawn transaction and first-user-thread frame builder.
- Spawn keeps the child unpublished until image load, argv/envp construction, user entry/stack validation, and thread-stack allocation succeed. PID registration precedes run-queue publication; failure before registration rolls back the thread, handles, address space and process object.
- Limited parents cannot request a child with a higher security level.
- Added a malformed-ELF spawn rollback regression. Exact-head build/QEMU verification is pending for this source update.
- The scheduler-created first CPL3 handoff and end-to-end exit/wait/reap test are still outstanding; Phase 1 remains incomplete.


## 2026-11-15 — Scheduler-created CPL3 native process launch

- Reworked the boot CPL3 regression to use `process_spawn()` rather than directly entering a loaded address space with `enter_user_mode()`.
- The boot ELF has separate RX code and RW/NX data PT_LOAD segments plus a loader-built stack. The spawned thread carries a validated first-run CPL3 IRET frame.
- The scheduler switches to the child process and its owned TSS RSP0 stack; an assembly helper restores the user frame and IRETQs to CPL3.
- The user test completes IPC/syscall checks, exits, and is reaped by the parent. Required serial markers verify first launch and exit/wait/reap.
- CPL3 timer preemption and SMP remain disabled/unimplemented. Exact-head Build/ISO QEMU/Native BIOS QEMU and Security checks are pending.


- Added required ISO and Native BIOS QEMU log assertions for invalid-image rollback, loaded ELF mapping/argv/envp, scheduler-created CPL3 first entry, and parent exit/wait/reap. The boot handoff now disables interrupts without retaining an unused flags variable; IRETQ establishes the initial user RFLAGS.


- First CPL3 IRET now explicitly loads user DS/ES selectors and leaves IF clear, preserving the current non-preemptive CPL3 contract. The boot regression checks CS, SS and RFLAGS in the initial user frame before handoff.


- Added public ABI syscall 8 (`PROSENJIT_SYS_EXIT`) with CPL3/current-thread ownership validation and exit-status forwarding. The CPL3 regression now performs a distinct user-test mapping check followed by SYS_EXIT(42); the parent-side trampoline verifies ZOMBIE state and wait/reap cleanup rather than calling process_exit on behalf of the child.


- Added five deterministic spawn transaction failpoints covering address-space initialization, completed ELF mapping/stack construction, initial user-thread allocation, process registration, and run-queue publication. Each QEMU case verifies complete rollback of PID/object/address-space/thread-stack/registry/queue ownership.


- Added a scheduler handoff failure-injection test: temporarily invalidate the child CR3 root, require the failed address-space switch to restore bootstrap RSP0 and requeue the child once, then restore the root and perform the successful CPL3 handoff.


- Fixed the scheduler-test cleanup failure: process thread termination now restores bootstrap TSS RSP0 whenever the current-thread pointer is NULL, including the detached-current edge case. Added serial diagnostics for terminate/reap status, reapability, current thread, run-queue count and TSS RSP0.


## 2026-11-16 — Phase 1 thread-stack lifecycle audit (PR #642)

- Re-fetched and inspected the PR branch's thread-stack allocator/release, page-table translation/unmap, physical-page free, process spawn rollback, and thread-registry paths.
- Confirmed that stack allocation rollback and release use void unmap/free helpers that do not prove expected-PA unmapping or all-or-nothing non-contiguous page release. Confirmed that current page-table walkers dereference intermediate table addresses without allocator-ownership authentication.
- Confirmed that several thread-registry scans are unbounded/cycle-unchecked, thread_manager_init() clears ownership state without a non-empty-state guard, and thread_init_user() publishes its registry node before completing the CPL3 frame unless the caller supplies the critical section.
- Recorded the implementation contract and regression matrix in docs/NATIVE-SPAWN-CONTRACT.md and docs/NATIVE-SPAWN-IMPLEMENTATION-LOG.md. No kernel/test/workflow source was changed.
- Exact existing PR head reviewed: 1fa1687ad870a406faa0c3de208699d9c5d9e41d. Its Build/boot run 43742860484 and Security run 43742860533 report success; no new tests were run for this documentation-only audit.
- PR #642 remains open and has no submitted reviews or inline review threads. Next: implement checked page-table unmap and non-contiguous physical-page batch release, then a bounded global registry snapshot shared by allocation rollback and all reap/abort paths. Do not merge or advance to Phase 2 until the new regression matrix and exact-head checks pass.


## 2026-11-16 — Checked stack release implementation

- Added bounded all-or-nothing physical page batch free and expected-PA page-table unmap primitives, with allocator/paging self-test cases.
- The checked page-table walk authenticates allocator ownership of the root and intermediate table pages before dereference. Stack validation now uses checked translations for guard and data pages.
- Thread-stack rollback/release uses the new batch APIs; uncertain rollback keeps the slot reserved.
- No local compiler/QEMU was run in this session. Exact-head CI evidence is pending; no runtime PASS is claimed.
- Continue with bounded registry snapshot/cycle/alias checks and fail-closed manager initialization, then verify argv/envp contents and the full spawn/wait/reap matrix.


## 2026-11-16 — Checked stack release and registry hardening verification

- Implemented all-or-nothing bounded physical-page batch free and expected-PA page unmap; added rejection/success self-tests.
- Added checked kernel page translation and switched thread-stack guard/data validation away from unchecked translation.
- Integrated checked batch release into stack rollback and normal stack release. Uncertain slots are quarantined.
- Added bounded global registry validation for cycles, repeated nodes, duplicate slots, cross-thread physical-page aliases, and bitmap disagreement; lifecycle traversals validate before iteration.
- Changed thread manager initialization to fail closed instead of clearing live ownership. Added regression checks for cycle, page alias, and reinitialization preservation.
- Updated the stack guard source-invariant script to match the new checked contract.
- Exact tested head: 1f4d2c9ed249855878234a436741dfee926af171. Build/boot run 43865301602 **PASS**; Security architecture run 43865301636 **PASS**. Build included warnings-as-errors compilation, ISO QEMU, and native BIOS QEMU. GitHub-hosted fallback was selected.
- Remaining: enforce atomic CPL3 frame construction before registry publication; complete argv/envp content assertions and wait/reap fault-injection coverage. SMP remains unsupported. Phase 1 remains incomplete.

## 2026-11-17 — Crash-record persistence integration audit (PR #642)

- Re-inspected `kernel/crash_record.c`, its public contract, block-device error paths, health event handling, and the native BIOS storage initialization path.
- Confirmed two separate production-integration gaps in the reviewed PR branch:
  1. `pros_crash_record_attach()` has no production call-site. The native BIOS path probes `native_ata.block`, discovers the ProsenjitFS partition beginning at LBA 2048, and mounts ProsenjitFS, but it never attaches the crash-record store. The default crash-record LBA is 2046 (two sectors); its intended reservation/layout and non-overlap must be explicitly established before using it.
  2. `pros_crash_record_flush_pending()` has no production caller. The only observed flush call is in the crash-record self-test.
- The exception path deliberately captures only to volatile pending memory and then enters a fatal halt for ordinary unhandled exceptions. Therefore, merely adding a later safe-context flush call is not sufficient to persist fatal crashes: the halted CPU never reaches that later context, and pending RAM state is lost on reset. Do not add block I/O to `exception_dispatch()`; it can recurse through storage health reporting and is not a safe device-I/O context.
- A correct design decision is still required for fatal persistence: either a separately proven panic-safe storage path with strict non-recursive/bounded hardware semantics, or a reset/recovery protocol that preserves a crash payload across the transition. The current capture-only implementation must be described as in-memory staging, not durable crash logging.
- Existing retry semantics are partly sound: a failed `pros_crash_record_flush_pending()` leaves `pending_valid` set, so a later retry can attempt the write again. However, the self-test does not inject write or flush failures and does not prove pending-record retention/retry. Add deterministic write-failure and flush-failure fixtures before claiming retry coverage.
- The native BIOS disk layout currently locates the ProsenjitFS partition at LBA 2048. LBA 2046–2047 appears immediately before that partition in this boot fixture, but no production reservation/format contract was found in the reviewed path; do not silently treat this gap as a guaranteed crash-record region.
- No source code was changed, no production storage attachment was added, and no compiler/QEMU/CI test was run for this documentation-only audit. PR #642 remains open/unmerged; Phase 1 remains incomplete.
- Next action: define and document the crash-persistence mechanism and disk reservation contract first; then implement attach/flush integration plus write/flush failure-and-retry regressions as a separately reviewable slice. Keep all block I/O out of the fatal exception handler unless a dedicated panic-safe path is independently validated.

## 2026-11-17 — Crash-record disk-layout contract and persistence decision

- Inspected the native BIOS image builder (`scripts/build.sh`) rather than inferring disk geometry from the kernel's partition probe alone.
- The image builder places stage 1 at LBA 0, stage 2 at LBAs 1–24, the kernel from LBA 25, and the ProsenjitFS MBR partition at LBA 2048 for 512 sectors. It checks only that the kernel ends no later than LBA 2048. The two-sector default crash-record range 2046–2047 is therefore a **candidate gap**, not yet a guaranteed reservation: kernel growth is currently allowed to consume it, and the image-layout verifier does not assert that those sectors are excluded/zero.
- ProsenjitFS is mounted through a partition-relative block view beginning at absolute LBA 2048. Its v1 format reserves filesystem-relative blocks 0 and 1; those filesystem reservations do not reserve absolute disk LBAs 2046–2047. The host formatter operates on the ProsenjitFS partition view, so it does not establish ownership of the preceding disk gap.
- Required layout hardening before any production attachment: define the crash-record extent as exactly [2046, 2048); require the native kernel payload end to be <= 2046; require the ProsenjitFS partition start to be >= 2048; verify the image geometry and that no boot/kernel/partition extent overlaps the crash-record sectors; and document the reservation as part of the native disk-image ABI. Do not assume the default LBA is safe merely because the current partition starts at 2048.
- **Persistence design decision for the current Phase 1 slice:** keep exception dispatch capture-only and do not add ATA/block I/O to the fatal exception handler. All ordinary unhandled exceptions currently halt in that same dispatch path, so a later safe-context flush is unreachable for those fatal crashes. A safe-context flush is useful only for a future recoverable/panic-recovery lifecycle that actually resumes normal kernel execution; it cannot by itself make a fatal halt durable across reset.
- Before claiming durable fatal-crash persistence, the architecture must separately specify a panic-safe write mechanism and its lock/timeout/re-entry behavior, or a platform-supported nonvolatile handoff. The present ATA PIO path uses a fail-fast per-device I/O lock and bounded polling; a crash during an ATA operation may find the device lock already held. A naive call to the normal block API from exception context is therefore rejected.
- The existing “persistent crash record self-test” boot marker is a mock in-memory block-device test. It proves record encoding/slot selection on a test device, not production disk attachment, fatal exception persistence, or physical power-loss durability. Future reporting must state this distinction explicitly; consider renaming the marker to “crash-record mock block-device self-test passed”.
- No source code, disk image builder, test, or workflow was changed in this design pass. No compiler/QEMU/CI result is claimed. Next source slice should first add the explicit two-sector disk-layout reservation and image-verifier assertions; production attach/flush remains blocked on the panic-safe persistence design and deterministic write/flush failure-retry tests.



## Crash-record retry cleanup verification — 2026-11-17

- Source head: `5c0cc17bf06c497932e67b44fa03fb26e2400599` (`test: centralize crash-record selftest cleanup`).
- Centralized crash-record self-test failure cleanup so all assertion failures reset write/flush injection flags and detach the test device.
- Exact-head Build and boot-test workflow: [44087100741](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44087100741) — success.
- Exact-head Security architecture workflow: [44087100999](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44087100999) — success.
- Build job selected the active local runner. Kernel build, ISO QEMU, and native BIOS QEMU completed successfully. Both QEMU paths emitted the required `persistent crash record self-test passed` marker.
- This verifies the in-memory mock-device write/flush retry and cleanup self-test, not physical-media durability or panic-safe exception-time persistence. The native crash-record sectors remain reserved but not attached to production storage.
- PR #642 remains open and unmerged; Phase 1 remains incomplete.

## 2026-11-17 — Wait/reap cross-thread stack-alias regression and disk-layout correction

- Added a second independently allocated process-owned thread to the wait/reap corruption fixture. After both threads enter DEAD state, the test aliases one physical stack page in the peer thread record to a page owned by the first thread.
- `process_wait()` must reject the cross-record alias during the bounded global thread-registry preflight while preserving the child's exit-code output, ZOMBIE state, address-space root, object reference count, and PID registry membership. After restoring the peer page record, the same child is successfully reaped and both thread-stack records are checked for release.
- This exercises the existing global validator's cross-thread physical-page uniqueness invariant; it does not claim SMP safety or arbitrary memory-corruption recovery.
- Exact source head: `b016ae7c299a2d66e9ef6b33ef100926b99ed937`. Build/boot workflow run [44132992103](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44132992103) **PASS**; Security architecture run [44132991876](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44132991876) **PASS**. Build logs include six successful process-lifecycle self-test invocations and the native BIOS disk-image layout/readback verification. No cross-thread-specific serial marker is emitted; the regression is covered by the aggregate process self-test result.
- **Disk-layout audit correction:** the current `scripts/build.sh` now explicitly reserves absolute LBAs 2046–2047, rejects a kernel extent entering that range, verifies non-overlap among stage-1, stage-2, kernel, crash-record reservation and ProsenjitFS extents, checks the reservation is within image geometry and initially zero, and verifies ProsenjitFS formatting leaves those sectors unchanged. The prior audit note describing this as an unprotected candidate gap is superseded for the current source head.
- **Production persistence remains incomplete:** no production `pros_crash_record_attach()` or `pros_crash_record_flush_pending()` call-site exists. The reserved sectors are not yet attached to the ATA block device, and fatal exception handling remains capture-only before halt. Do not describe crash records as durably persisted. A panic-safe write or platform nonvolatile handoff design remains required before production attachment.
- Phase 1 remains incomplete; PR #642 remains open and unmerged.


## 2026-11-18 — Crash-record production binding audit correction

- Rechecked the current PR branch after the disk-layout reservation was added. The image builder now formally reserves LBAs 2046–2047, rejects kernel overlap, validates image bounds/non-overlap, checks the reservation starts zeroed, and verifies the ProsenjitFS formatter preserves it. The earlier 2026-11-17 candidate-gap statements above are superseded by this verified build-script contract.
- Corrected the earlier retry-test note: `kernel/crash_record.c` does inject both write failure and flush failure. Each failed flush must return EIO while preserving the pending record; clearing the injected fault and retrying must succeed. These are mock block-device tests, not physical-disk durability tests.
- The native BIOS runtime path probes the primary ATA master (`drive = 0`) and then locates the fixed ProsenjitFS MBR partition at LBA 2048. The bootloader retains BIOS drive number DL internally for INT 13h reads, but the reviewed handoff does not expose that identity to the kernel or prove that ATA primary-master device is the same physical disk from which firmware booted.
- The current MBR partition parser validates partition geometry and overlap among declared partitions; it cannot prove that unpartitioned LBAs 2046–2047 are unused by vendor metadata, another boot environment, or a different disk layout. The builder's reservation contract is authoritative for images it creates, not arbitrary physical disks.
- Therefore **do not attach crash-record storage to the probed ATA device yet**. A safe production design must bind the kernel to the actual boot device (or use an explicit, validated device identity), establish that the device carries the ProsenjitOS native layout, and verify a versioned reservation descriptor/partition ownership before any write. Unknown or ambiguous media must remain read-only for crash-record purposes.
- Fatal exception dispatch remains capture-only and halts; a normal safe-context flush cannot run after that fatal halt. Do not call the ordinary block API from exception context. Durable fatal-crash persistence needs a separately validated panic-safe bounded I/O path or a platform-supported nonvolatile handoff; this is distinct from the existing mock-device retry test.
- No production attachment or source change was made in this audit. No new Build/QEMU/Security run is claimed. PR #642 remains open/unmerged; Phase 1 remains incomplete.


## 2026-11-18 — BIOS boot-device identity handoff audit

- Inspected the actual BIOS path from `boot/native_stage1.asm` through `boot/native_stage2.asm` to `kernel/kernel.c`. Stage 1 and stage 2 preserve BIOS drive number `DL` in their private `boot_drive` byte and use it for INT 13h reads. At `protected_entry`, stage 2 passes only `EAX = NATIVE_MAGIC` and `EBX = MB2_BUFFER`; the boot-drive byte is not included in the Multiboot2-compatible information block or another documented handoff field.
- Kernel `kernel_main(boot_magic, boot_info)` accepts the native magic and memory-map handoff, but the native storage path independently calls `pros_ata_pio_probe()`, which hard-codes primary ATA master (`drive = 0`). There is no verified mapping from BIOS `DL` to this ATA device.
- Consequence: the current BIOS image builder's LBA 2046–2047 reservation proves ownership only for images produced and laid out by that builder. It does not authorize writing those sectors on an arbitrary physical ATA device discovered independently by the kernel.
- Do not infer equivalence from QEMU's common BIOS/IDE mapping. Real firmware may boot from a different disk/controller or expose devices through a different path.
- Safe next design: version the native boot-info extension (or define a new boot-protocol tag) carrying firmware boot-device identity with explicit source/type and validity flags; validate the complete handoff before use; add an explicit platform mapping layer that can prove which kernel block device corresponds to that identity. If identity cannot be resolved or reservation metadata is absent/invalid, crash-record storage must remain detached/read-only.
- This identity work is a boot-protocol/platform prerequisite, not permission to add ATA writes to the fatal exception path. The current exception path halts after volatile capture; a separate panic-safe persistence design remains necessary.
- No source code was changed and no build/QEMU/CI run is claimed for this audit. PR #642 remains open/unmerged; Master Phase 1 remains incomplete.


## 2026-11-18 — Phase 1 spawn rollback and argv/envp gate closed

- Re-audited `kernel/process.c`, `kernel/elf_loader.c`, `kernel/kernel.c`, the native spawn contract, and the exact PR #642 source head `646388874996d60dc6bfc88457d5d5f26354273a`.
- Confirmed spawn failpoints 1–5 cover the construction/publication stages and failpoints 6–7 prove aggregate rollback-preflight rejection preserves unpublished and registered/queued children until the injected invariant is restored and cleanup retried.
- Confirmed ELF-loader and scheduler-created-child tests inspect the actual mapped initial stack: argc, argv/envp NULL terminators, pointer bounds, 16-byte alignment, and exact NUL-terminated argument/environment bytes. The boot fixture checks `/init`, `elf-runtime`, and `PROS_ELF_RUNTIME=1`.
- Exact source-head Build/boot run [44292223796](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44292223796) and Security run [44292223802](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44292223802) both succeeded. Build merge-checkout verification matched PR head `6463888`; ISO and Native BIOS QEMU emitted all required spawn/argv-envp/CPL3/SYS_EXIT/wait-reap markers. Native BIOS QEMU ended at its bounded timeout (124) after those markers. GitHub-hosted fallback was used; no local-runner pass is claimed.
- Updated `docs/NATIVE-SPAWN-CONTRACT.md` and `docs/NATIVE-SPAWN-IMPLEMENTATION-LOG.md` to remove superseded claims that argv/envp assertions and initial CPL3 construction remain unimplemented.
- This closes the **spawn rollback + initial-stack verification work package**, not Phase 1 as a whole. Remaining gates include the full wait/reap zero-mutation/failure-injection matrix and panic/fault handoff. PR #642 remains open/unmerged; no Phase 2 work or merge was started.
- Source-head evidence is for `646388874996d60dc6bfc88457d5d5f26354273a`. This documentation-only reconciliation creates a newer head and must receive its own exact-head required workflow checks before subsequent implementation work begins.


## 2026-11-18 — End-to-end stack-alias wait/reap zero-mutation snapshot

- Added a read-only `thread_stack_allocator_snapshot()` for the 64-slot allocation/quarantine bitmaps. The helper preserves IF state and intentionally does not validate the registry, allowing the corruption fixture to inspect allocator ownership while a deliberate alias is active.
- Extended the process-owned two-thread physical-stack-page alias regression to snapshot slot allocation/quarantine bitmaps, physical free-page count, all eight thread stack-page records and allocation states, and each corresponding virtual mapping before invoking `process_wait()` and `thread_reap_process()`.
- Both paths must reject with no mutation to those snapshots; the displaced page remains free. The fixture restores a unique allocated page and verifies the process is reapable afterward.
- Exact source head `0168b8bed009efdb824762f5b8b21b8ea97a8397`: Build/boot [44303434840](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44303434840) **PASS**; Security architecture [44303434802](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44303434802) **PASS**. Build merge checkout `11fe330d` matched the head; warnings-as-errors build, ISO QEMU, Native BIOS QEMU, and existing wait/reap marker all passed. Native BIOS QEMU returned bounded timeout 124 after required markers. GitHub-hosted fallback used; local runner not verified.
- This closes the targeted cross-thread alias zero-mutation snapshot gap only. The full wait/reap failure-injection matrix and panic/fault handoff remain open. PR #642 remains open/unmerged.
- Documentation-only reconciliation now creates a new PR head and therefore needs its own exact-head required CI before the next implementation slice.


## 2026-11-18 — Late-target process-thread reap failure atomicity snapshot

- Extended the malformed-second-thread-stack regression to snapshot the stack allocation/quarantine bitmaps, physical allocator free-page count, all eight physical stack-page records and allocated states, and every corresponding stack mapping before injecting the invalid second-thread page record.
- The real `process_wait()` and `thread_reap_process()` calls must both reject without changing those snapshots or the earlier valid thread's stack, TSS RSP0, process ZOMBIE/PID/address-space/handle state, or exit-code sentinel. The fixture restores the corrupted field before later retry/success tests.
- This closes the targeted late-target zero-mutation snapshot gap; it does not close every wait/reap failure boundary or prove arbitrary memory corruption/SMP safety.
- Exact source head `cf7a567fe0eb37ea9fee524e82236e9b6a9a58c3`: Build/boot [44305026983](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44305026983) **PASS**; Security [44305026995](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44305026995) **PASS**. Build merge checkout `7488b105` matched the head; warnings-as-errors build, ISO QEMU and Native BIOS QEMU passed. Native BIOS QEMU ended at bounded timeout 124 after required markers. GitHub-hosted fallback used; no local-runner pass claimed.
- PR #642 remains open/unmerged; Phase 1 remains incomplete. The documentation-only update creates a new head requiring its own exact-head required CI before the next implementation slice.


## 2026-11-18 — Wait/reap live-stack context fault injection

- Refactored the read-only process-reap eligibility check into `thread_process_reapable_with_context(process, rsp, active_tss_stack)`; the production wrapper supplies the actual current RSP and TSS.RSP0, so production semantics remain the same.
- Added a deterministic boot self-test that injects a synthetic current RSP inside each target thread's kernel stack, then injects TSS.RSP0 inside that stack (including the stack-top boundary). Both must be rejected; the same zombie process must remain reapable with both pointers outside its stacks. No real stack switch or ownership mutation is performed by the fixture.
- Hooked this self-test into `process_selftest()` before the existing destructive wait/reap corruption matrix.
- Exact PR head: `131eecf015f877e9ed22a1627bd025464f2e4d3d`. Build and boot-test [run 44311155682](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44311155682) — **success**; Security architecture [run 44311155718](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44311155718) — **success**. Both run records confirm this exact head SHA. Build included warnings-as-errors kernel/artifact build, ISO QEMU boot and Native BIOS QEMU boot; all required steps succeeded.
- Runner selector used GitHub-hosted fallback; no local-runner execution is claimed. PR #642 remains open and unmerged.
- This closes the synthetic live-RSP/RSP0 preflight test gap only. The broader Phase 1 wait/reap work remains open for additional release-plan/allocator/rollback failure coverage; panic/fault handoff and final Phase 1 acceptance remain outstanding.

## 2026-11-18 — IPC waiter-count and address-space physical-alias hardening

- `kernel/ipc.c`: `ipc_channel_valid()` now rejects `waiter_count` values above `PROSENJIT_IPC_CAPACITY` before send, receive, wait, cancel, wake or count operations can index the fixed-size waiter array. Added `ipc_channel_integrity_selftest()` with an over-capacity corruption fixture that exercises all public operations and is invoked during boot.
- `kernel/address_space.c`: generic `address_space_map_user_page()` now rejects a physical user page already mapped at another virtual address before creating any page-table nodes. This aligns map-time admission with `destroy_table_preflight()`'s existing one-physical-page/one-leaf invariant; the self-test now exercises alias rejection through the generic mapper, not only the owned-page wrapper.
- Latest exact source head `b51c436bec7991a42e7b2b5bfc9c60e23f05a003`: Build/boot [run 44319913608](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44319913608) **PASS**; Security [run 44319914111](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44319914111) **PASS**. Warnings-as-errors build, ISO QEMU and Native BIOS QEMU completed successfully. Runner selection used GitHub-hosted fallback; no local-runner execution is claimed.
- These close the specific IPC waiter-count validation gap and address-space duplicate-leaf admission gap. They do not establish complete IPC lifecycle verification, all PMM/VMM failure-injection coverage, panic/fault handoff, or Phase 1 exit-gate completion. PR #642 remains open/unmerged; Phase 2 remains blocked.

## 2026-11-18 — Exception entry preserves interrupted state and C ABI

- `kernel/idt.asm`: `isr_common` now saves/restores all 15 general-purpose registers around `exception_dispatch()`. It dynamically aligns the temporary C stack, passes the original raw exception-frame pointer at the saved-prefix offset, restores the original stack, discards only vector/error words, and returns through the untouched hardware IRET frame. This preserves the recoverable user-copy #PF RIP fixup while preventing C caller-saved register clobber from leaking into interrupted code.
- `isr128`, `isr32`, and `isr_common` now execute `cld` before any C handler call. The original DF state remains in the hardware-saved RFLAGS and is restored by IRET; C handlers therefore receive the SysV-required clear direction flag.
- `scripts/test_timer_irq_assembly.sh` checks the exception GPR save/restore set, raw-frame offset, dynamic stack alignment, return cleanup, and DF clearing before all three assembly-to-C entry paths.
- Exact source head `15a1db46c21daacd3f34c73540b1748f23533c92`: Build/boot [run 44321691845](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44321691845) **PASS**; Security [run 44321691841](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44321691841) **PASS**. The warnings-as-errors build, assembly regression, ISO QEMU and Native BIOS QEMU completed successfully. Native BIOS QEMU reached the scheduler-created CPL3 launch, SYS_EXIT and wait/reap pass markers before its bounded observation timeout. GitHub-hosted fallback was selected; no local-runner pass is claimed.
- This closes the identified exception register-preservation, dynamic C-stack-alignment and DF-entry ABI gaps. It does not implement the normalized panic-frame producer/consumer, dedicated panic-stack switch, first-owner/nested-fault fail-stop, or recoverable-usercopy panic-handoff regression. Phase 1 remains open; PR #642 remains unmerged.
## 2026-11-20 — Process PID reservation through final registry unlink

- Source audit found that `process_lookup()` intentionally hides `PROS_PROCESS_DEAD` records, while `process_register()` and `process_create()` used lookup visibility as their PID-uniqueness check. A DEAD process that remained registered after a failed final teardown could therefore stop being discoverable but still occupy the registry, allowing a duplicate PID lifetime to be published.
- `kernel/process.c` now uses `process_pid_registered()` for registration and creation admission. It validates the registry and checks every registered entry regardless of lifecycle visibility; a PID remains reserved until `process_unregister()` removes the record.
- Added a boot self-test that marks an existing registered child DEAD without unlinking it, attempts to create a second process with the same PID, and verifies rejection plus preservation of the original registry record. The fixture restores the child's original READY state immediately.
- Commit: `d8968660bee8c1e98d66b099ac832976ec38232e`. Build/Security verification is pending for this exact head. PR #642 remains open and unmerged; this finding does not close the wider Phase 1 audit or acceptance gates.


## 2026-11-20 — PMM mutation serialization against local preemption

- A source audit found that physical-page allocation/free operations changed shared allocator bitmaps, page-type metadata, and the global free-page counter without owning interrupt exclusion. On the supported single-CPU scheduler, a timer-driven context switch could interleave two allocator callers between bitmap observation and mutation, permitting duplicate page allocation or inconsistent accounting. This was a source-level concurrency finding; no runtime corruption was claimed or reproduced.
- `kernel/memory.c` now wraps page allocation, page-table allocation/free, contiguous allocation/free, user-page allocation, single-page free, and batch-free/preflight entry points in save/disable/restore interrupt-state sections. Compound helpers preserve the outer disabled state across nested public calls. The allocator self-test now verifies that the IF bit observed at entry is unchanged at successful exit.
- The exclusion is explicitly limited to the existing single-CPU model. It is not an SMP lock and does not claim cross-CPU safety. `physical_memory_init()` remains an early-boot-only initializer and must run before concurrent allocator use.
- New source commit: `dc7c563fe8a9cf9948e995ffa42579053d69562e`; follow-up assembly correction: `3b2d4108a775a41e1a3f989e506d8435e79371a6`. Exact-head Build/boot and Security workflows have not yet been run for the corrected head; no verification pass is claimed.
- PR #642 remains open/unmerged. Continue auditing PMM/VMM call-site assumptions and run the required exact-head CI before treating this slice as closed.


## 2026-11-20 — PMM query-side consistency

- Follow-up caller audit found that allocator mutations were now protected, but public state-query helpers still read multiple ownership bitmaps and counters without the same local exclusion. A preemption between `managed_bitmap`, allocation/type bitmap, and counter reads could expose a mixed allocator snapshot to stack ownership checks, user-page admission, or health reporting.
- Serialized `physical_page_is_page_table()`, `physical_page_is_allocated()`, `physical_page_is_user_mappable()`, `physical_memory_free_pages()`, and `physical_memory_failed_allocations()` with the same save/disable/restore mechanism. These wrappers are nest-safe for the current single-CPU design because they restore the caller's prior IF state. Immutable `total_pages` remains a direct read after early-boot initialization.
- Cross-checked callers: thread stack ownership validation, address-space user-page admission, USB DMA accounting tests, and health snapshots. No caller requires SMP semantics; this remains a single-CPU exclusion mechanism, not a multiprocessor lock.
- Source commit: `24b31f3c2c9ef2913920b77fe0f33ab8474fa44d`. Exact-head Build/QEMU and Security workflows are required after this follow-up; no CI result is claimed here.


## 2026-11-20 — Address-space teardown enforces global thread-stack ownership

- Follow-up API-boundary audit found that `process_wait()` and `process_release_resources()` explicitly called `thread_address_space_disjoint_preflight()`, but direct callers of `address_space_destroy_preflight()` / `address_space_destroy()` could bypass that cross-subsystem ownership check.
- A corrupted or aliased user-owned-page record could therefore pass the address-space-local page-table/allocator checks while naming a physical page still owned by a registered kernel thread stack. A direct destroy caller could then free a page still required by the stack owner. This is a source-level API-contract gap; no runtime corruption was claimed.
- `kernel/address_space.c` now invokes `thread_address_space_disjoint_preflight()` inside the locked address-space destruction preflight, after validating the address-space's own owned-page records. This makes the cross-subsystem invariant mandatory for every destroy caller, not only process wait/release callers.
- The check runs under the same local interrupt exclusion as the address-space preflight and relies on the existing bounded/identity-authenticated thread registry validator. This remains single-CPU protection, not SMP synchronization.
- Source commit: `7a24e6ab937d4e5b13c34bdc3390f35745cafbb2`. Exact-head Build/QEMU and Security workflows are pending; no CI pass is claimed yet.
- PR #642 remains open and unmerged pending exact-head CI and independent source review. This closes only the API-boundary bypass; it does not complete Phase 1.


## 2026-11-20 — Reject process creation into already-registered storage

- Source audit found that `process_create()` checked PID uniqueness but did not prove that its destination `struct pros_process` was unpublished before calling `process_init()`. Passing an already-registered process object (including `child == parent`) could overwrite its object/refcount, handle table, address-space fields and parent metadata before the later `process_register()` membership check rejected publication. Its error cleanup could then destroy the newly initialized address space while the old registry node still pointed at that storage.
- `kernel/process.c` now rejects `child == parent` and requires `process_registry_validate(child, 0)` to prove the destination object is absent from the process registry before any initialization or resource allocation. The same pre-init membership guard is applied to `process_spawn_internal()`, which has a separate direct `process_init()` path.
- Added boot regressions for both self-aliasing the registered parent and reusing a different registered child object with a fresh PID through `process_create()`. Each case must reject and preserve the original PID, lifecycle state, address-space root, object reference count, parent relationship and registry lookup. A separate spawn-path regression is being added to exercise the same pre-init membership gate through `process_spawn_internal()`.
- Source commit: `1c4bf2501467b51965ed7eda14f35cda5c04f268`. Exact-head Build/QEMU and Security checks are required; no pass is claimed until both workflows complete on the resulting head.
- This is a source-confirmed API admission bug, not a reported ordinary-path runtime failure. PR #642 remains open/unmerged; Phase 1 is not complete.

## 2026-11-20 — checked heap-growth cleanup when page mapping fails

A focused source audit found one remaining cleanup path in `heap_grow()`: after allocating a heap data page, a failed `paging_map_page()` called the legacy void `physical_page_free()`. That API cannot report whether the allocated page was actually returned to the PMM, so the heap could continue after an unobservable cleanup failure.

The failure path now uses `paging_unmap_pages_expected_and_free()` with zero mapped leaves and the one allocated-but-unmapped page. This runs the checked page-table hierarchy and PMM batch-free preflights before returning the page. If cleanup rejects, the heap is marked poisoned and growth returns a distinct cleanup error instead of allowing future allocations to proceed.

Added a boot regression that injects page-table allocation failure at the next 2 MiB heap page-table boundary after earlier data pages have been mapped. It requires the allocation to fail, the committed heap frontier and usage to remain unchanged, the PMM free-page count to return to its snapshot, and the first heap leaf to remain unmapped.

This is a source/test hardening change; no runtime failure was previously claimed. Exact-head Build/Boot and Security CI are pending for commit `af79023a271dac60ae45412223ff2f21d83e091a`.

## 2026-11-20 — include thread-stack PMM/page-table release in wait preflight

A follow-up transaction audit found that `thread_process_reapable()` previously checked registry integrity, dead/unqueued state, stack mappings, and RSP/TSS exclusion, while the later `thread_reap_process()` still performed a separate fallible page-table-hierarchy and PMM batch preflight after `process_wait()` had released handles and the address space. That left a late rejection path which could restore the process to ZOMBIE after its other resources were already gone.

Added `paging_unmap_pages_expected_and_free_preflight()`, a read-only half of the checked paging/PMM release transaction. It validates kernel page-table hierarchy uniqueness, every expected VA-to-PA leaf, complete allocation membership, duplicate mappings, and the full PMM free batch without changing PTEs or allocator state.

The process-thread reapability gate now builds the complete bounded stack-page release plan and invokes that read-only preflight while holding the single-CPU interrupt exclusion. The same stack-page preflight is included in spawn rollback validation before an unpublished/registered child is mutated. The eventual release path still reruns the checked commit helper.

Added a corruption regression which temporarily aliases a present kernel PML4 subtree into an unused high-half slot. Each target stack mapping remains valid, but the global hierarchy is no longer unique; the aggregate reapability gate must reject, preserve the PMM free-page count, and pass again after the root entry is restored.

This closes the source-identified late page-table/PMM rejection window for process wait and spawn rollback under the existing single-CPU exclusion model. It does not claim SMP safety. Exact-head CI is pending for the current source/doc commits.

## 2026-11-20 — preflight IPC waiter unlink before process termination

A process/thread lifecycle audit found that `thread_terminate_process()` ignored the return value from `ipc_channel_cancel_waiter()` and cleared `thread->wait_channel` regardless. If a channel's waiter array was malformed, had a duplicate entry, or no longer contained the blocked thread, termination could proceed without proving the external waiter reference had been removed.

Added `ipc_channel_cancel_waiter_preflight()` to validate the bounded waiter array, require non-null unique active entries, require a zeroed inactive tail, and require exactly one occurrence of the target thread. The IPC integrity self-test covers valid membership, missing membership, duplicate membership, stale tail entries, and an invalid waiter count.

`thread_terminate_process()` now owns save/restore interrupt exclusion, validates all process-owned wait-channel links before its first run-queue mutation, and only then performs cancellation. Dead threads carrying a stale wait-channel pointer or stale run-queue links, and non-blocked threads carrying a wait-channel pointer, are rejected before mutation. The commit path checks cancellation success rather than discarding the result.

A follow-up process-exit audit also found that the old ordering switched CR3 and cleared `current_process` before `thread_terminate_process()` could reject a bad waiter link. Added a separate read-only `thread_terminate_process_preflight()` and call it before the CR3 transition, so a failed IPC/thread preflight leaves the current process and address space unchanged. The commit path repeats the same gate under interrupt exclusion. Added a process self-test with a deliberately missing IPC waiter entry while the child is temporarily designated as `current_process`; rejection must preserve the child state, blocked thread/wait-channel metadata, current-process pointer, and CR3 value.

A follow-up audit tightened the waiter-array contract further: a non-null, unique pointer is not necessarily a live registered thread. Added `thread_ipc_waiter_validate()` to authenticate every waiter against the bounded thread registry and require `BLOCKED` state plus an exact channel back-pointer before process termination can cancel any entry. The process regression now places an unregistered synthetic pointer beside the valid target and proves preflight rejects it without dereferencing it; it separately proves a valid registered waiter passes, then verifies missing target membership blocks process exit without changing CR3/current-process state.

This is source-level fail-closed hardening; no runtime dangling waiter or failed CR3 rollback was claimed or reproduced. Exact-head Build/Boot and Security CI are pending for the current source/doc commits.

## 2026-11-20 — authenticate current-thread and thread-owner registry identities

A bounded thread-registry audit found that the validator authenticated registered node addresses and stack ownership but did not prove that the scheduler's `current_thread` pointer was one of those registered nodes. Lifecycle helpers subsequently dereference `current_thread` when checking whether a process is current, so a corrupted pointer could bypass the registry gate and fault during process unregister/reap.

The validator now compares `current_thread` against the already authenticated bounded node snapshot before returning success. It also validates each node's owner kind and the owner/process nullability contract: process-owned threads require a non-null process pointer, while kernel-owned threads require a null process pointer.

The registry integrity self-test now injects a forged current-thread pointer, an invalid owner kind, and an owner-kind/process-pointer mismatch. Each corruption must be rejected without dereferencing the forged pointer, and the original registry must validate after restoration.

This is a source-level identity-contract hardening; no runtime invalid-current-thread fault was claimed or reproduced. Exact-head Build/Boot and Security CI are pending for the current source/doc commits.

## 2026-11-20 — direct process unregister preflights thread-stack reclamation

A direct-entry audit of `process_unregister()` found that it checked for live/current threads but did not run the aggregate dead-thread stack-reap preflight before switching away from `current_process`. If a dead thread stack failed the later RSP/TSS or mapping ownership checks, the unregister call could reject only after the CR3 transition.

`process_unregister()` now requires `thread_process_reapable()` to pass as part of its read-only admission gate, before `paging_switch_kernel()`. `thread_reap_process()` repeats the check during commit.

Added a direct API regression: a child with a dead registered thread has its address space released, then a synthetic TSS.RSP0 alias is pointed into that thread's stack. `process_unregister()` must reject while preserving current_process, CR3, registry membership, object reference, and stack ownership. After restoring TSS.RSP0, a retry must successfully reap and unregister the child.

The first regression assertion incorrectly used `process_lookup()` to prove that a `DEAD` process remained registered. Since lookup intentionally hides `DEAD` entries, the test was corrected to use `process_registry_validate(&child, 1)` for exact registry membership. This changes the assertion, not production lookup semantics. The regression now also preserves distinct failure-stage diagnostics so future boot failures identify the failing fixture step.

This is source-level transactional hardening with a deterministic boot regression; no naturally occurring TSS alias was claimed or reproduced. Build/Boot and Security both passed on exact source/test head `5a97f4e499d2a7ac6ea012a75bc1901d5038034a` (ISO QEMU and Native BIOS QEMU included).


## 2026-11-20 — bind published process objects to private registry identities

- The process registry previously validated mapped supervisor storage and object fields but had no private record binding a published node to its exact caller-owned storage address. A copied `struct pros_process` could therefore imitate the fields of a registered object if substituted into the registry links.
- Added a private kernel-heap sidecar record per successful `process_register()`. Process-list and sidecar-list publication/removal occur under the same local interrupt exclusion. The validator checks both chains against the trusted cardinality and walks them in lockstep, requiring each sidecar's owner pointer to equal the exact process node before reading lifecycle fields. This introduces no fixed process-count cap.
- `process_unregister()` removes and frees the matching sidecar only after thread/resource teardown and final object-reference release. If sidecar allocation fails during `process_create()`, registration remains unpublished and the existing creation rollback releases the address space and initial object reference.
- Added QEMU regressions for copied-object substitution at the same list position, a cyclic identity-sidecar chain, and injected sidecar allocation failure with no PID publication or retained address-space root. The allocation-failure fixture was moved to static storage after the first QEMU attempt exposed test-stack exhaustion from an additional large process object; the corrected fixture passes ISO and Native BIOS QEMU.
- Source commits: `e8d9e866222373690daa2d03a18c5dd89fe57dfe`, `2b66838047aa3ce922082ef9ce1ac586aadf5585`, `982b79ea25851cdd49972526ac2c492f72520322`, and `491bd960cccb9b470f4a9030e89dc8766516add5`. Exact-head Build/boot-test and Security architecture workflows both passed on `491bd960cccb9b470f4a9030e89dc8766516`; see the checks attached to PR #642.
- This is exact-address registry membership evidence, not cryptographic authentication against arbitrary corruption of privileged kernel memory. Caller-owned storage must remain stable until unregister. No SMP safety is claimed. Phase 1 remains open for the other documented exit gates.


## 2026-11-20 — authenticate thread registry descriptors before dereference

- A follow-up thread-registry audit found that registry links were authenticated by pointer equality against `thread_registry_slots[]`, but the validator did not independently prove that the complete descriptor storage was mapped supervisor memory before reading its fields. If both the list head and its matching slot entry were corrupted to the same non-canonical address, the identity comparison alone would not prevent a fault.
- Added `thread_registry_node_readable()`, which validates overflow-safe coverage of every page occupied by the descriptor through `paging_query_page()` and rejects absent or user-mapped pages before any descriptor-field access.
- Hardened `thread_reap_kernel()` and `thread_set_state()` so the candidate pointer must be a member of the already validated bounded registry before it is dereferenced. `thread_set_state()` now holds the existing nest-safe local interrupt exclusion across validation and state mutation.
- Extended `thread_registry_integrity_selftest()` to corrupt both the registry head and its corresponding trusted slot to the same non-canonical pointer, require bounded rejection, restore the original registry, and verify that the public state/reap APIs reject an unregistered invalid pointer.
- Source/test commit: `52a330ca72e7fc4ccc3a8a176d6b49427b1a5855`. Exact-head Build/boot-test [run 44709994378](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44709994378) and Security architecture [run 44709994421](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/44709994421) both completed successfully. Build/boot included warnings-as-errors compilation, ProsenjitFS/exFAT checks, ISO QEMU, and Native BIOS QEMU. Both boot paths reached the existing process wait/reap, scheduler-created CPL3 launch, and isolated panic fail-stop assertions.
- GitHub-hosted fallback was selected for this run; no local-runner pass is claimed. This remains a single-CPU/interrupt-exclusion design, not SMP safety. PR #642 remains open/unmerged; reviewer approval and the broader production panic-routing, boot-device identity, and Phase 1 architecture exit gates remain outstanding.


## 2026-11-24 — Phase 1 CPL3 exception-policy dispatch correction

- Cross-checked the production exception dispatcher against the shared exhaustive vector classifier and the canonical panic/fault disposition contract.
- Found that a broad CPL3 vector-range condition could route reserved/unsupported vectors 9, 15, 22–27 and 31 into process termination even though the classifier marks them fail-stop.
- Changed production CPL3 routing to enter process-exit/scheduler handoff only for `PROS_EXCEPTION_USER_FAULT_PENDING`; all other dispositions continue to the fatal path.
- Strengthened the source regression script to require the classifier call and explicit disposition gate. Existing classifier self-tests cover reserved-vector classification at both CPL0 and CPL3.
- Parent source head: `228113c28715e35f818108b87a92496fdcbb4392`. This is source-level work only. Exact-new-head Build/QEMU and Security checks, compiler/runtime execution, and independent review remain pending. No merge or runtime PASS is claimed.


## 2026-11-24 — panic capture versus crash-record persistence boundary audit

- Traced the production fatal-exception path from `exception_dispatch()` through `pros_crash_record_capture()`, `pros_panic_frame_normalize()`, and `pros_panic_handoff_enter_production()`.
- Confirmed `pros_crash_record_capture()` only fills the bounded static `pending_record`, computes CRC32C, and publishes the pending RAM record. It does not call block-device read/write/flush, ATA, or filesystem code. The exception path then enters the non-returning assembly panic continuation.
- The persistent operations are isolated in `pros_crash_record_flush_pending()` via `crash_slot_write()`; the latter calls block-device write and flush. Those functions must remain outside exception/panic entry and may only run from a later controlled recovery context.
- Confirmed `timer_ticks()`, used to timestamp the RAM capture, is a direct monotonic-counter read; it does not perform device I/O.
- No source change was required: this audit found no accidental storage persistence in the current exception capture path. This is a source call-graph review, not proof against faults inside the RAM capture itself, lock/driver state corruption, or runtime timing. Phase C panic-safe persistence remains a separate gate and is not enabled by this result.


## 2026-11-24 — nested exception and first-owner handoff ordering audit

- Traced the IDT exception gates, `isr_common`, `exception_dispatch_active`, and the production assembly handoff as one sequence.
- All exception gates 0..31 are interrupt gates; `isr_common` executes `cli` before saving/calling C. NMI remains non-maskable and uses its dedicated IST1 stack; #DF uses IST2; #PF uses IST3; other exceptions use IST4.
- Before the production owner claim, a nested exception reaching C is rejected by `exception_dispatch_active` and immediately enters a CLI/HLT fail-stop. After the owner claim, `isr_common` checks `pros_panic_handoff_owner_state` in assembly and fail-stops before re-entering C. The production claim is atomic (`lock cmpxchg`), and the production continuation is non-returning on the dedicated panic stack.
- The NMI/DF/PF IST assignments match the raw-frame normalizer's documented vector/stack contract and the IDT contract selftest. The synthetic INT 8 test remains explicitly distinct from a genuine double-fault event.
- No new source-confirmed race or first-owner ordering defect was found under the documented single-CPU model. This does not establish SMP safety, stack-canary integrity, or real hardware NMI/double-fault behavior under QEMU; no runtime test was run in this audit.


## 2026-11-24 — panic stack boundary/mapping and stale-comment audit

- Cross-checked `kernel/linker.ld`, `kernel/paging.c`, `kernel/panic_handoff.asm`, and the production exception route. The panic stack is a 16 KiB linker-owned BSS reservation with linker ASSERTs; paging validates BSS containment, exact size/alignment, supervisor RW+NX mapping, and both endpoint translations.
- Production handoff validates and atomically claims, copies the 128-byte normalized frame, switches to the reserved stack, and jumps to the assembly-only terminal `cli; hlt` loop. It does not call C or grow the stack after the switch.
- Confirmed limitation: no unmapped guard page or canary currently protects the panic stack. Since the current terminal path consumes only the fixed 16-byte top adjustment and does not perform nested calls, this is recorded as a future requirement before introducing any C/deeper panic continuation—not represented as a current runtime overflow test.
- Corrected a stale `kernel/paging.c` comment that said no exception path used the panic resources; that statement was obsolete after production routing integration.
- No runtime or compiler verification was run. Source review only; exact-head Build/QEMU and Security remain separate required evidence.


## 2026-11-24 — crash-record pending-buffer integrity and nested-capture audit

- Source audit found two concrete hardening gaps in `kernel/crash_record.c`: the pending RAM record was copied by `peek`/`consume` and persisted by `flush_pending` without revalidating its checksum/header; and capture used a check-then-set re-entry flag, leaving a narrow NMI preemption window before the flag was published.
- Updated capture to claim `crash_capture_active` with an acquire-release atomic exchange before inspecting pending state, releasing it on the already-pending and successful paths. A nested NMI capture now fails closed rather than entering record construction concurrently.
- `peek`, `consume`, and `flush_pending` now run the complete record validity check (magic, version, size, committed marker and CRC32C) before exposing, consuming or persisting the RAM copy. Corrupt pending data returns `PROS_CRASH_RECORD_ECORRUPT` and is retained for explicit recovery/clear rather than silently consumed or written.
- Extended `pros_crash_record_selftest()` with in-memory checksum corruption checks across peek/flush/consume and a simulated nested-capture owner test. Existing disk-slot corruption fallback and write/flush retry cases remain.
- Source changes committed; no compiler, boot self-test, QEMU, hardware or CI result is claimed. The runtime self-test is wired into kernel startup, so exact-head Build/QEMU must execute it before this gate can be marked verified.


## 2026-11-24 — crash-record sequence exhaustion and attach lifecycle

- The sequence assignment previously used `crash_sequence + 1` without guarding `UINT64_MAX`, allowing wraparound to sequence zero. Zero is now rejected by the on-disk/in-memory record validator, and capture returns the explicit `PROS_CRASH_RECORD_EOVERFLOW` result before modifying the pending record when the sequence space is exhausted.
- Attach now rejects a second attach while the crash-record service is already attached, while a pending record exists, or while capture ownership is active. This prevents silently replacing the backing device/slot cursor underneath an active service instance; callers must detach explicitly before attaching a different device.
- Added a startup self-test case that forces the sequence to `UINT64_MAX`, verifies overflow rejection and that no pending record is published, then restores the saved sequence for the remaining tests.
- Source-level change only. The startup self-test has not been executed on this commit; no compiler, QEMU, or CI PASS is claimed.


## 2026-11-24 — crash-record device geometry and lifecycle cross-check

- Rechecked the crash-record two-slot LBA arithmetic against `pros_block_device`: attach requires 512-byte sectors and reserves two consecutive sectors only after subtraction-based bounds validation, so `first_lba + slot` remains within the device and cannot overflow for an accepted attachment. The block layer independently validates every read/write range.
- Added startup self-test coverage for a two-slot reservation that crosses the end of the device and for a second attach attempt while a device is already attached. The latter must be rejected without displacing the original live attachment.
- Confirmed that the current panic exception route only captures into bounded RAM. No production attach/flush caller is present in the searched source call sites, consistent with the panic design document's explicit exclusion of persistent storage I/O from the panic continuation. Durable crash persistence is therefore not marked integrated or complete by this audit.
- Detach intentionally resets the complete crash-record service state, including pending RAM data; no production hot-unplug/detach caller was found. A future storage-lifecycle integration must define how pending records survive device removal before adding such a caller.
- Source/test fixture update only. Startup self-test, compiler, QEMU and CI have not been run.


## 2026-11-24 — crash-record self-test source correction

- During the follow-up exact-head source audit, the newly inserted geometry/double-attach fixture was found to have displaced the opening `if (` token of the existing first capture assertion in `pros_crash_record_selftest()`. This would make the translation unit syntactically invalid.
- Restored the complete `if (pros_crash_record_capture(...)` condition and re-fetched the exact changed line range to confirm the original capture/peek/flush/consume assertion is again a single well-formed conditional.
- This was a source inspection finding and source correction, not a compiler result. The branch still requires an actual build and execution of the startup self-test when the authorized runner is available. No CI/QEMU PASS is claimed.


## 2026-11-24 — process-exit multi-waiter IPC regression

- Audited the process termination path from `process_exit()` through `thread_terminate_process_preflight()`, `ipc_channel_cancel_waiter_preflight()`, and the destructive waiter removal in `thread_terminate_process()`.
- Under the documented single-CPU/local-interrupt-exclusion model, the per-channel waiter checks and cancellation run within the caller's outer IRQ-disabled lifecycle transaction. The channel validator checks the complete waiter array, verifies every waiter is a registered BLOCKED thread pointing back to that channel, and rejects duplicates or invalid unused slots. No new production ordering defect was confirmed in this scope.
- The existing boot regression covered only one blocked process thread on a channel. Expanded it in `kernel/kernel.c` to place two blocked threads from the same process in one channel, terminate the process, and assert both waiter entries are removed, both thread records become DEAD, both wait-channel/syscall references are cleared, and both stacks are reclaimed by wait/reap.
- Source-level regression added in commit `05ced0da19a9b485a78f8990628c9d2b8ce6a020`. Exact-head source re-fetch is still required; no compiler, boot self-test, QEMU, or CI result is claimed. This remains single-CPU coverage; no SMP guarantee is implied.

- 2026-11-25: Added a versioned native BIOS boot-device Multiboot2 tag and kernel-side bounded parser/self-test. The tag preserves BIOS DL as metadata only; it is not mapped to ATA primary-master. EDD device-path resolution and exact-head Build/QEMU/Security verification remain pending.

- 2026-11-25: Extended native boot-device descriptor to v2 using EDD AH=48 Device Path Information. Stage 2 validates EDD signature/length/checksum, ISA/ATA identifiers, standard primary/secondary legacy channel and master/slave path; kernel accepts only those normalized mappings and ATA PIO probes the resolved device. Missing/unsupported EDD path fails closed for native storage. Runtime BIOS/QEMU verification pending.

- 2026-11-25: EDD resolver now handles Phoenix EDD 3.0 (length 36 / 66-byte result) and T13 EDD 3.0 (length 44 / 74-byte result), with format-specific reserved-byte and checksum validation; fixed success-path fall-through that cleared a valid path. Source audit also found existing native QEMU test uses default PC PCI IDE, while current resolver only accepts ISA host-bus paths. PCI IDE compatibility-mode verification is the next required implementation slice; exact-head build/QEMU still pending.

- 2026-11-25: Added descriptor v3 carrying PCI BDF/channel and normalized legacy ATA ports. Stage 2 now accepts EDD ISA or PCI ATA paths; kernel verifies exact PCI function class/subclass, selected channel compatibility-mode ProgIF bit, and I/O decode before using legacy PIO ports. Parser self-test includes PCI path and invalid mapping cases. Exact-head build/QEMU and runtime verification pending.


- 2026-11-25: Corrected a critical EDD AH=48 result-size assumption. The first WORD is caller capacity on entry, but SeaBIOS returns the legacy size 30 while still filling EDD 3.0 path data beyond offset 30. Stage 2 now checks the returned legacy minimum, then validates the EDD signature, 36/44-byte path format, reserved bytes and checksum. The request capacity remains 74. Source-only correction; exact-head assembly/QEMU runtime pending.


### 2026-11-25 continuation — process object and filesystem identity integrity

- Exposed a reusable complete object-header validator and added a process-integrity boundary that proves the entire caller-owned process structure is effectively supervisor-writable before reading metadata.
- The process-integrity check now rejects a malformed object header, nonzero filesystem/security reserved bytes, and fs_identity_valid values outside the canonical 0/1 range.
- Applied the check to registered-process registry validation, process publication, resource-release preflight, and unpublished spawn rollback before destructive lifecycle operations. Registered spawn rollback, unregister, exit and wait inherit the registry validation gate.
- process_init() now checks the full process storage mapping before initialization and explicitly zeroes security_reserved[].
- Security hardening reuses the process-integrity check before examining policy or handle entries. VFS credential extraction now requires fs_identity_valid == 1, not merely a truthy value.
- Added source-level regression fixtures for dirty security_reserved[] initialization; malformed object/fs/security reserved metadata at process publication; resource-release rejection without changing the address-space root or object reference; security-hardening rejection of corrupt process metadata; and VFS rejection of a noncanonical identity-valid flag.
- Verification boundary: source edits and exact-branch re-fetch only. No compiler, startup self-test, QEMU, local runner, Build/QEMU workflow, Security workflow, or runtime PASS is claimed. Keep PR #642 open and unmerged until the exact current head has required checks and independent review. Single-CPU/interrupt-exclusion scope only; no SMP guarantee is claimed.


### 2026-11-25 follow-up — registered process teardown corruption coverage

- Extended the process lifecycle selftests to corrupt a registered zombie's own object-header reserved field immediately before `process_wait()`. The test requires rejection before changing exit status, zombie state, address-space root, object refcount, thread-stack ownership, or registry membership; it restores the field before later positive-path retry.
- Added a DEAD registered process fixture with resources already released. A corrupt object-header reserved field must make `process_unregister()` reject while preserving its final object reference and registry membership; restoring the header must allow the normal unregister path.
- These are source-level regression additions only. They have not been compiled or executed; no boot/selftest/QEMU/CI PASS is claimed.


### 2026-11-25 continuation — effective permission validation for thread descriptors

- The thread-registry node validator previously used the leaf-only `paging_query_page()` result and rejected USER mappings, but it did not require WRITABLE permission and did not account for restrictive RW bits in upper page-table levels.
- Thread descriptors are modified by lifecycle operations after registry validation. A descriptor whose leaf PTE is writable but whose PML4E/PDPTE/PDE is read-only could therefore pass the pointer gate and fault on a later kernel metadata write (subject to the architecture's supervisor write-protect configuration).
- Updated `thread_registry_node_readable()` to use `paging_query_effective_page()` and require PRESENT + effective WRITABLE + supervisor-only permissions across the complete page-table walk.
- This is a source-level correction. No compiler, startup self-test, QEMU, or CI run was performed. The dedicated upper-level-read-only corruption fixture and exact-head required checks remain outstanding; no runtime PASS is claimed. PR #642 remains open and unmerged.



### 2026-11-27 — PR #642 crash persistence call-graph audit

- Rechecked `pros_crash_record_attach()`, `pros_crash_record_flush_pending()`, and `pros_crash_record_capture()` across the PR branch. The exception/panic reporting path calls capture only; no production attach or deferred flush caller is wired. Attach/flush references are limited to module declarations/definitions and self-test use.
- The flush routine performs block-device writes and must remain outside exception/panic, IRQ/timer, and storage-fault handling contexts. Current in-memory capture must not be described as durable persistence.
- Added the complete finding and a fail-closed next-step design to `docs/CRASH-RECORD-PERSISTENCE-INTEGRATION-AUDIT.md`: first prove BIOS boot-device to block-device identity and reserved-LBA ownership, then design safe normal-context deferred work, then test flush/retry/reboot readback and storage-fault suppression.
- No source implementation or runtime PASS is claimed. Existing PR #642 exact-head CI passes do not cover this missing persistence integration. Phase 1 remains open.


### 2026-11-27 — PR #642 wait/reap commit-phase source audit

- Traced `process_wait()` -> handle-table close-all -> address-space destroy -> `process_unregister()` -> thread-stack reap -> object release/registry unlink.
- On the supported single-CPU model, the outer process lifecycle path holds local interrupts disabled across this sequence. Nested guards preserve the disabled IF state.
- Handle close-all repeats whole-table validation before mutation; object release is a bounded refcount decrement/type transition with no destructor callback. Address-space destroy validates all leaf/table ownership and active-CR3/thread-stack exclusions before one mixed PMM bitmap commit. Thread reap validates and stages every stack mapping/page before one combined paging-unmap/PMM-free transaction; registry/slot cleanup follows the successful commit.
- This source trace did not establish a confirmed commit-phase defect. However, the boot regression still lacks demonstrated failure injection at every commit boundary and a late-target failure after earlier targets pass. Existing active-CR3, handle-refcount, owned-page, cross-thread-alias, and TSS/RSP corruption fixtures cover selected preflight failures only.
- Updated `docs/NATIVE-SPAWN-IMPLEMENTATION-LOG.md` with the full source trace and precise remaining evidence gap. Do not equate source-level determinism with runtime-proven atomicity. Full wait/reap failure-injection matrix and exact-head CI/QEMU remain open; Phase 1 is not complete.


### 2026-11-27 — invoke process reap context regression during CPL3 boot test

- Found that `thread_process_reap_context_selftest()` existed in `kernel/thread.c` and was declared in `thread.h`, but had no caller in the boot path.
- Wired it into `user_mode_test_complete()` after verifying the spawned child is ZOMBIE and its thread DEAD, immediately before `process_wait()`. It exercises synthetic RSP/TSS.RSP0 rejection plus duplicate page-table subtree rejection/restoration using the same aggregate read-only preflight used by wait/reap.
- Source commit: `48ea4d3ed4049c1c91e8e2f89c0813ee08d95ccf`. Added a dedicated success/failure serial marker for CI/QEMU observability.
- No runtime PASS is claimed until exact-head Build & Boot-test/QEMU completes. Other wait/reap commit-boundary failure-injection gaps and crash-record persistence remain open; Phase 1 remains incomplete.


### 2026-11-27 — exact CI outcome for reap-context boot integration

- Source commit `48ea4d3ed4049c1c91e8e2f89c0813ee08d95ccf` wired the existing synthetic RSP/RSP0 and page-table-alias regression into the CPL3 boot path.
- Security Architecture #11130 (`45921863747`) passed on that source commit.
- Build & Boot-test #11642 (`45921863739`) was cancelled before a job started. No compile or QEMU result exists for the new call site.
- Later documentation commits have no PR-triggered workflow runs. Current head at this note: `fbc38ed4052c66894c150b9af5e8d94b77468c26`; no exact-head Build PASS. Do not describe the regression as executed/passed.


### 2026-11-27 — correction: native EDD boot-device resolver already exists

- A deeper trace of `boot/native_stage2.asm` and `kernel/kernel.c` corrected the previous next-step wording: the native BIOS EDD resolver is already implemented. Stage 2 captures BIOS DL, queries EDD AH=48, validates the EDD 3.0 path signature/format/checksum and supported ATA interface, and serializes descriptor v3 (ISA or PCI IDE compatibility path, normalized I/O ports, ATA device selector, and PCI BDF/channel when applicable).
- The kernel validates the descriptor, verifies PCI IDE class/channel/ProgIF/I/O-decode when applicable, probes ATA PIO using the resolved port/device tuple, and proceeds through MBR, partition and LBA-boundary checks. BIOS DL is metadata and is not blindly treated as ATA primary-master.
- This resolver and native storage boot path have existing source and QEMU evidence. They do not yet provide a retained IDENTIFY serial/model fingerprint or prove exclusive ownership of crash LBAs. The current `native_ata` context is still automatic storage, not a persistent crash-service-owned object.
- The fatal panic continuation is terminal and does not return to `kernel_main()`; a normal deferred main-loop worker cannot persist a fatal record after handoff. The correct next prerequisites are static device-context lifetime + retained IDENTIFY identity/geometry, complete MBR/GPT/reserved-region ownership proof, then a separately bounded raw panic writer with lock/fault exclusion and reboot/readback tests.
- Updated `docs/CRASH-RECORD-PERSISTENCE-INTEGRATION-AUDIT.md` to replace the obsolete “complete the EDD resolver” step with the remaining identity, reservation and panic-writer gates. No production source change or durable-persistence PASS is claimed. Phase 1 remains open.


### 2026-11-27 — ATA IDENTIFY identity metadata

PR #642 now retains validated ATA serial, firmware, and model strings in the
ATA PIO object. The decoder handles ATA word byte order, trims ASCII spaces,
rejects blank/non-printable fields, and has boot-invoked self-tests. This does
not yet create a persistent ATA service or enable crash-record writes; those
remain explicitly incomplete in
`docs/CRASH-RECORD-PERSISTENCE-INTEGRATION-AUDIT.md`.


### 2026-11-27 — static ATA context lifetime

The native BIOS storage path now uses a kernel-static ATA PIO object rather
than a block-local stack object. The boot path checks one-time lifecycle,
block-device private_data self-reference, required callbacks, sector geometry,
and capacity before partition access. This preserves the ATA object's address
for callbacks for the kernel lifetime; it does not yet enable crash-record
persistence. See
`docs/CRASH-RECORD-PERSISTENCE-INTEGRATION-AUDIT.md` for remaining gates.


### 2026-11-29 — PR #642 exact-head verification and Phase 1 gate refresh

- Current PR head: `ea1eddc3eeef428985ca3ad4273492490177ac7a`.
- Exact-head Build/Boot run `46129397871`: PASS. Build, ISO QEMU, native BIOS QEMU, production fatal vector-6 raw ATA write+flush, and second-QEMU-process crash-record recovery all completed successfully.
- Exact-head Security Architecture run `46129397868`: PASS.
- Re-read the current thread/process lifecycle source: bounded thread registry validation authenticates registry nodes against the trusted slot table before dereference, rejects cycles/duplicate nodes and duplicate stack physical pages, and is consumed by the aggregate process-reap and spawn-rollback preflights. The wait/reap path performs handle-table, address-space, cross-subsystem stack ownership, and thread-stack preflight before destructive release.
- No new confirmed safe-to-separate defect was established in this audit slice; no speculative source patch was made.
- The Phase 1 native process-execution exit gate in `docs/COMPATIBILITY-FIRST-IMPLEMENTATION-MODEL.md` is evidenced as met on PR #642's branch. PR remains Draft/Open/Unmerged; Phase 2 remains blocked pending explicit owner authorization to integrate.
- Scope limitations remain single-CPU only; SMP, public application-launcher syscall ABI, dynamic ELF, full userspace microkernel service separation, Windows/Linux compatibility, and physical power-loss durability are not claimed complete.


## 2026-11-29 — Phase 1 lifecycle graph snapshots and exact-head verification

- PR #642 source head: `ad8b468f031fde475103b63c8e8f3f4ee8137578`.
- Added full process/thread graph comparisons around deterministic spawn rollback peer/descendant rejection and wait/reap/process-exit rejection fixtures. Compared process descriptor bytes/identity records, child owned-page chain and complete user page-table graph, thread descriptor bytes/identity slots/run-queue topology/TSS RSP0, all stack-arena leaf mappings and PMM allocation state, plus external IPC channel/object bytes.
- Exact-head Build/boot run [46223016123](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46223016123): **SUCCESS**. Security architecture run [46223016152](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46223016152): **SUCCESS**.
- QEMU logs confirm process lifecycle self-test, scheduler-created CPL3 native process launch, native SYS_EXIT, spawn exit/wait/reap, CPL3 fault isolation and wait/reap, and production crash-record write/flush + two-boot recovery PASS.
- Re-audited teardown order: process wait performs complete read-only process/handle/address-space/thread preflight; handle close is preflighted and object release is a plain checked refcount decrement; address-space destruction repeats preflight before its batch commit; thread reap validates all stack mappings/PMM ownership before one batch unmap/free and performs only bounded metadata unlink after commit. No fallible callback occurs between those gates under the single-CPU interrupt-excluded contract.
- Phase 1 native process-execution exit gate is evidenced as met on PR #642's branch. PR #642 remains Draft/Open/Unmerged. SMP, public general-purpose launch ABI, dynamic ELF, full user-space microkernel service separation and compatibility runtimes are not claimed complete.


### 2026-11-29 — panic-stack persistence ordering correction

- PR #642 exact head: `c4529dcfb74527650df3b9a51db24914197cbe4b`.
- Removed the crash-record flush call from the fatal exception dispatcher so storage I/O does not run on the interrupted exception stack.
- Moved the bounded flush invocation to the assembly continuation after switching to the dedicated panic stack. NMI (2), double fault (8) and machine check (18) skip persistence and halt.
- Corrected the early-boot timestamp assertion: zero is valid while timer IRQ delivery has not occurred; the controlled UD2 path still requires CR2=0.
- Corrected NASM BSS alignment to `alignb`.
- Build/Boot run [46225338279](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46225338279): **SUCCESS**; Security Architecture run [46225338313](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46225338313): **SUCCESS**.
- Build/Boot completed kernel build, ProsenjitFS block-init diagnostic, ISO QEMU, native BIOS QEMU and production crash-record write/flush + second-process recovery.
- Physical ATA hardware and actual power-loss durability remain untested. PR #642 remains Draft/Open/Unmerged; merge still requires explicit owner authorization.


### 2026-11-29 — scheduler/IPC/quarantine exact-head verification

Source head `b16cb7a1917e48f5df20527f8c4379463d21caa8` passed Build/Boot run [46280563600](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46280563600) and Security Architecture run [46280563596](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46280563596).

The scheduler regression now models CPL3 USER frames with a user-entry thread and uses interrupt-frame handoffs for synthetic scheduler transitions. Synthetic frames are cleared before the later security/quarantine self-tests. The quarantine IPC test fixture also sets a valid user entry for its USER frame waiters. This was test-fixture hardening; the quarantine-aware IPC implementation was already present.

The exact-head Build passed warnings-as-errors compilation, ISO QEMU, native BIOS QEMU, and the production crash-record write/flush plus two-boot recovery test. Boot 2 recovered sequence 1/vector 6 and preserved the reserved record sectors byte-for-byte. Security Architecture passed on the same source head. PR #642 remains Draft/Open/Unmerged; broader Phase 1 closure is not claimed.


### 2026-11-29 — native BIOS E820 and complete kernel-memory boundary closure

- Implementation and 1-GiB linker-boundary verification was completed at head `733f1cc4bca8586ac97033198fb11db758ac9417`; a follow-up added the explicit 22-byte ECX regression and corrected the E820 comments at head `236c263771eeaec369e3fe9c4a046afaa5af6a6d`. PR #642 remains Draft/Open/Unmerged.
- `scripts/build.sh` resolves `__kernel_start`, `__kernel_bss_start`, `__kernel_bss_end`, and `__kernel_end` from the same linked ELF. It checks symbol ordering, file-end/BSS-start ordering, sector-rounded transfer containment, and the full kernel memory extent. The linker and native build both enforce `__kernel_end <= 1 GiB`, matching the bootstrap identity map and current PMM window.
- Native stage-2 validates the complete linked kernel interval through `__kernel_end` against the ACPI-valid usable E820 map before loading; the existing entry path clears the full linker BSS before BSS-backed stack/global use. The current range checker remains intentionally conservative: one usable descriptor must cover each requested interval, reserved/error-log overlap is rejected, and unsorted/overlapping source maps fail closed. It does not yet merge adjacent usable descriptors or implement general reserved-wins normalization.
- E820 extended attributes now follow ACPI 6.6 Table 15.5: bit 0 must be 1; bits 2:1 and 31:4 must be zero; bit 3 (AddressRangeErrorLog) is classified reserved. The stage-2 startup self-test exercises usable, reserved, error-log, and malformed attributes.
- E820 response lengths 20..24 are accepted. For 20..23 bytes, the incomplete extension is discarded and reset to the legacy value 1; only a complete 24-byte response is interpreted as an attribute word. Lengths below 20 or above 24 fail closed. Self-tests cover 19, 20, 21, 22, 23, 24, and 25 bytes.
- A carry-set E820 follow-up call is accepted as the documented terminal completion form only after at least one valid descriptor; first-call CF remains fatal. The caller preserves BP across the BIOS interrupt, and a startup self-test covers zero/nonzero prior-record counts.
- Implementation-head Build/Boot run [46295600158](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46295600158) and Security Architecture run [46295600077](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46295600077) passed. The exact current head `236c263771eeaec369e3fe9c4a046afaa5af6a6d` also passed Build/Boot [46295974003](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46295974003) and Security Architecture [46295974011](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46295974011). The follow-up adds the 22-byte ECX case and comment corrections; both current-head workflows passed.
- QEMU validation is not physical BIOS/ATA hardware validation. Physical-media behavior, real power-loss durability, and firmware-specific E820 terminal-CF/partial-length behavior remain hardware/firmware acceptance items.


### 2026-11-29 — security execution admission and signer-trust boundary

- PR #642 head `6dd9263636d91aeb9baa03338afbe69a8a388d14` remains Draft/Open/Unmerged.
- `pros_security_exec_admit()` now clears its output quarantine ID before every return and refuses to let a later ALLOW file record override an already-quarantined process. Startup regression covers stale output IDs and the attempted ALLOW bypass.
- `pros_security_quarantine_add()` clears its output ID on failure. Invalid-owner and full-table regressions verify that stale IDs are not returned.
- Ed25519 verification is now explicitly separated from signer trust. The repository has no trusted-key registry/provisioning path, so a mathematically valid signature from an untrusted caller-supplied key produces VERIFIED/QUARANTINE, not ALLOW. Only an explicit local-trust policy input can authorize it; local deny and reputation-malicious decisions remain higher priority. The generic metadata API cannot claim signature validity.
- Signed-admission regressions cover unknown signer, explicit local trust, explicit local deny, invalid signature, and invalid signature with local deny.
- Exact-head Build/Boot run [46297127898](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46297127898) and Security Architecture run [46297127909](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46297127909) both SUCCESS. Build includes DML tests, Security Control Center validation, kernel build, ISO QEMU, native BIOS QEMU, and production crash-record two-boot recovery.
- A trusted signer registry and key provisioning/revocation lifecycle remain unimplemented. Until that exists, signature-only automatic authorization stays disabled. Physical hardware and broad fuzzing remain separate acceptance gates.
