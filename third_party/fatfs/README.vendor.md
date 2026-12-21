# FatFs vendor snapshot

- Project: ChaN FatFs, Generic FAT Filesystem Module
- Version: R0.16 with upstream patch-1 and patch-2, plus the downstream security hardening present in the pinned Zephyr mirror.
- Source repository: https://github.com/zephyrproject-rtos/fatfs
- Pinned commit: 4f60a12c58c3de4246857ad87c40239ecd93349b
- Commit author date: 2026-08-27; committer date: 2026-08-28
- Upstream README identifies the source release as R0.16 and documents its patch/security state.
- Imported source files: `ff.c`, `include/ff.h`, `include/diskio.h`, and `option/ffunicode.c`.
- Local configuration: `include/ffconf.h` (FAT32 + exFAT at the provider boundary, UTF-8 LFN API, 64-bit LBA, variable 512–4096-byte sectors, no formatting API).
- License: retain the copyright notice and disclaimer in every imported source file. FatFs permits source redistribution provided the source notice and disclaimer are retained. No warranty is provided.
- This is a pinned source snapshot, not a git submodule. Re-baseline only after reviewing upstream release notes, patches, CVEs, and the local diff.

## Security provenance

The pinned Zephyr mirror states that its `ff.c` contains R0.16 patch-1 and patch-2, plus a downstream zero-fill hardening for CVE-2026-6686 (zeroing the newly exposed region when `f_lseek()` extends a file). That zero-fill code is already in the pinned mirror; it is not unique to ProsenjitOS. The mirror also documents the CVE-2026-6685 range-check expression as intentional and harmless. ProsenjitOS has additional downstream changes documented in `UPSTREAM.md`. Preserve this provenance and review the exact source diff before upgrading.

## ProsenjitOS integration and policy

- The upstream library contains FAT12/FAT16 parsers, but the ProsenjitOS provider accepts FAT32 and exFAT only and rejects FAT12/FAT16 after filesystem classification.
- `FF_USE_MKFS=0`: no formatting API is built or exposed.
- `FF_FS_NOFSINFO=3`: do not trust free-cluster or next-cluster hints from FAT32 FSInfo.
- `FF_FS_REENTRANT=0`: FatFs calls are serialized by the provider-wide `fatfs_enter()` gate because no kernel mutex interface is available yet.
- The FatFs disk-I/O API is an adapter boundary; it maps I/O to the mounted partition view, not the parent disk, with checked partition bounds.
- The pinned library is integrated through `kernel/fatfs_disk.c` and `kernel/fatfs_provider.c`, with FAT32/exFAT probing, mount, VFS file/directory operations, and synthetic filesystem fixtures.

## Verified self-test coverage

`pros_fatfs_provider_selftest()` is called from kernel initialization. It runs the provider registration/probe tests, a synthetic exFAT mount/I/O fixture, the FAT32 mount/I/O fixture, and corrupt-chain and corrupt-directory-entry tests.

The exFAT fixture exercises mount, file creation, write/readback, truncate, rename, directory and file operations, malformed metadata/fault-injection checks, close/flush handling, unmount, read-only remount, and persisted readback. The FAT32 fixture separately exercises mount, file I/O, and remount behavior.

## CI verification snapshot

Cross-verified against `main` commit `7bb921612a22a831d659875987a459d54be884aa` on 2026-12-03:

- GitHub Actions workflow **Build and boot-test ProsenjitOS** completed successfully.
- Its ISO and native-BIOS QEMU serial logs both contained the required `FAT32/exFAT provider mount/I/O/remount self-test passed` marker.
- The QEMU smoke boots are intentionally bounded by a timeout after the kernel reaches its test milestones; the workflow checks the required serial markers before accepting the run.
- The same run exercised the virtual xHCI USB mass-storage path and logged successful write/flush/unmount/remount/readback for two partitions.
- **Security architecture checks** also completed successfully for this commit.

This is CI/QEMU evidence, not proof of testing on physical removable-media hardware. A real USB/storage-device compatibility pass remains outstanding.
