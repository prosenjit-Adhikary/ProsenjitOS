# FatFs vendored source provenance

- Upstream: ChaN, FatFs Generic FAT Filesystem Module
- Upstream integration mirror: https://github.com/zephyrproject-rtos/fatfs
- Pinned commit: 4f60a12c58c3de4246857ad87c40239ecd93349b
- Upstream release: R0.16 (July 22, 2025)
- Source baseline: R0.16 with upstream patch-1 and patch-2 applied by the Zephyr mirror.
- Security review: the mirror documents the 2026 R0.16 issues CVE-2026-6682, CVE-2026-6683 and CVE-2026-6687 as fixed by upstream patch-2; it also documents the downstream zero-fill hardening for CVE-2026-6686 and the CVE-2026-6685 readability-only change. See https://elm-chan.org/fsw/ff/patches.html and the pinned mirror README.
- FatFs source license: source redistribution must retain the copyright notice, license condition and disclaimer. The original notice is retained verbatim in each upstream source file.
- exFAT note: FatFs documentation notes that Microsoft exFAT patent/licensing requirements may apply depending on product destination and distribution. Review before shipping binaries or products.
- Local files: `ff.c`, `include/ff.h`, `include/diskio.h`, `include/ffconf.h`, and `option/ffunicode.c`.

## Source comparison against the pinned commit

The following files were fetched from both ProsenjitOS `main` and the exact pinned Zephyr mirror commit and compared by Git blob SHA:

| File | ProsenjitOS blob | Pinned upstream blob | Result |
|---|---|---|---|
| `include/ff.h` | `ef678fb7a685d6bf0da807f0edbdec8b45b47250` | `ef678fb7a685d6bf0da807f0edbdec8b45b47250` | Byte-identical |
| `include/diskio.h` | `c3cda9661e5f9f1b5d3080dd3cb4692896ee8549` | `c3cda9661e5f9f1b5d3080dd3cb4692896` | Byte-identical |
| `option/ffunicode.c` | `54ad526710595e64716d0bc6d01e8461e1b3821d` | `54ad526710595e64716d0bc6d01e8461e1b3821d` | Byte-identical |
| `ff.c` | `11f923df56e81c022e164229c147136a4e6e8de7` | `739077c068e298eb96e40b40de53b1710c988cc1` | Intentional downstream delta |

Do not attribute the CVE-2026-6686 `f_lseek()` zero-fill implementation to a ProsenjitOS-only patch: that implementation is already present in the pinned Zephyr mirror source. The ProsenjitOS-specific `ff.c` delta is broader than the mount checks. Cross-reviewed changes include: (1) preserving the dirty FAT window and returning an error if either FAT mirror write fails; (2) retaining pending FSInfo/PercentInUse metadata until metadata writes and `CTRL_SYNC` succeed; (3) checking exFAT allocation-bitmap bits during cluster traversal and before data I/O, including contiguous-file paths; (4) rejecting reserved FAT directory attribute bits; (5) validating exFAT bitmap byte length, cluster-heap capacity, contiguous backing-chain capacity, and allocation bits for the root/bitmap clusters; (6) validating exFAT sector/cluster shift fields before shifting; and (7) rolling back a newly allocated tail cluster and restoring allocation metadata after a failed multi-sector write, with rollback errors propagated. The CVE-2026-6686 `f_lseek()` zero-fill code is already in the pinned Zephyr mirror and is not a ProsenjitOS-only delta. Review the complete `ff.c` diff before changing the pin.

## ProsenjitOS integration contract

- Configuration: `include/ffconf.h` is ProsenjitOS-specific: FAT32 + exFAT, 64-bit LBA, UTF-8 LFN, 255 UTF-16 code-unit LFN capacity, 1020-byte UTF-8 `FILINFO` buffer, variable 512–4096-byte sectors, formatting disabled, no trim, no RTC dependency, `FF_FS_NOFSINFO=3`, and `FS_FATFS_WINDOW_ALIGNMENT=16`. The alignment macro is required by the unchanged upstream `ff.h` declaration of `FATFS.win`.
- `FF_FS_REENTRANT=0`: non-reentrant FatFs calls must be serialized by the provider-wide `fatfs_enter()` gate.
- One logical FatFs drive is bound per storage partition slot. Disk I/O must remain inside the mounted partition view with checked bounds.
- The provider accepts FAT32 and exFAT only; FAT12/FAT16 are rejected after FatFs classification.
- The pinned library is integrated by `kernel/fatfs_disk.c` and `kernel/fatfs_provider.c`; it is not a custom filesystem implementation.

## Validation status

`pros_fatfs_provider_selftest()` is part of kernel initialization and includes probe, synthetic exFAT mount/I/O, FAT32 mount/I/O, corrupt-chain, and corrupt-directory-entry tests. The current audit found the required self-test marker in both ISO and native-BIOS QEMU logs for main commit `7bb921612a22a831d659875987a459d54be884aa`; the associated build/boot-test and security-architecture workflows completed successfully.

QEMU virtual USB mass-storage persistence was exercised for two partitions. Physical removable-media hardware validation remains outstanding.
