# BIOS EDD Boot-Device Locator ABI

## Status

This document defines the typed Boot Protocol v1 BIOS EDD locator record, its kernel-side structural validation, and the native BIOS Stage-2 producer. It does **not** implement storage enumeration, firmware-to-device matching, native-root selection, or root publication.

## Trust boundary

The record is a firmware-session locator hint only:

- BIOS drive number (`DL`) is firmware-local and is not a PCI BDF, ATA channel/device identity, USB identity, global disk ID, or authorization token.
- Capacity and logical sector size are consistency hints, not proof that a kernel block device is the firmware boot device.
- The kernel must independently enumerate supported block devices and resolve the locator to exactly one device using transport-specific evidence. Zero or multiple matches must fail closed.
- A match must never be inferred from registry order, primary ATA master, removable status, or capacity alone.
- The native root selector may inspect only the uniquely resolved boot device. FAT/exFAT remain external-storage filesystems and cannot become root.

## Wire record

When `boot_device_kind = PROSENJIT_BOOT_DEVICE_BIOS_EDD_V1`, the payload is exactly 32 bytes, little-endian, packed, and aligned as required by the containing Boot Protocol v1 region.

| Offset | Width | Field | Required validation |
|---:|---:|---|---|
| 0 | 4 | magic | `PROSENJIT_BOOT_BIOS_EDD_MAGIC` (`BED1`) |
| 4 | 2 | size | exactly 32 |
| 6 | 1 | version | exactly 1 |
| 7 | 1 | source | `PROSENJIT_BOOT_DEVICE_SOURCE_BIOS_EDD` |
| 8 | 1 | BIOS drive | raw firmware-local drive number |
| 9 | 1 | EDD version | at least 0x21 (EDD 1.1; AH=41h returns 0x21 for EDD 1.1) |
| 10 | 2 | bytes per sector | power of two, 512..4096 |
| 12 | 2 | EDD features | extended disk access bit 0 must be set |
| 14 | 2 | reserved0 | zero |
| 16 | 8 | total sectors | nonzero |
| 24 | 8 | reserved | all zero |

The header's `boot_device_offset`, `boot_device_size`, and `boot_device_kind` must be present together. For this typed kind, size must be exactly 32. Existing opaque kind 1 remains available for legacy opaque payloads.

## Native BIOS producer sequence (implemented)

1. Preserve the incoming BIOS `DL` value for this boot session.
2. Call INT 13h AH=41h with the required signature and validate carry, returned signature, and extended-disk-access capability.
3. Call INT 13h AH=48h with a bounded, zero-initialized parameter buffer; validate the returned structure length before reading any optional field.
4. Validate nonzero total sectors and a supported logical sector size before constructing the typed record.
5. Publish the record in the existing bounded Boot Protocol allocation and set the three header presence fields atomically.
6. If EDD is unavailable or the returned structure is malformed, leave all three fields zero. The boot path may continue without a locator; native root discovery must then remain unavailable rather than guessing a disk.

The producer currently copies only the bounded 0x1A-byte EDD 1.1 parameter prefix it needs, after requesting a 0x1E-byte buffer and validating the returned length. It consumes total sectors and logical sector size only; optional interface/device path bytes are not copied or trusted. If future matching requires path information, it needs a separately versioned record extension and tests.

## Required follow-up before root integration

- Native BIOS QEMU currently exercises the valid EDD producer/consumer path and requires the kernel validation marker. The unsupported/carry/bad-signature/short-parameter fallback branches are fail-open-to-boot in assembly but do not yet have dedicated firmware-emulation runtime fixtures; add those before treating firmware diversity as fully verified.
- Parser tests for every field, reserved bytes, exact payload size, and malformed header presence sentinels.
- Independently enumerate operational storage transports and retain immutable transport identity (e.g. PCI BDF plus controller/port/LUN where applicable); registry indices are not identities.
- Match the BIOS locator to exactly one enumerated device; reject absent, unsupported, zero-match, and ambiguous-match cases.
- Keep UEFI device-path production separate; do not claim UEFI support until a real loader producer exists.
- Only after matching is independently tested may the resolved device be passed to bounded MBR/GPT and ProsenjitFS root candidate selection.

## Current implementation boundary

The shared ABI defines this 32-byte record; native BIOS Stage-2 probes AH=41h/AH=48h and publishes it only after validating EDD support, returned parameter length, nonzero capacity, and a supported power-of-two sector size. The kernel validates the present record. Native BIOS QEMU verifies the supported EDD path. Unsupported/malformed firmware fallback is not yet separately emulated, and no firmware locator-to-kernel-device match or root-selection authorization is implemented.
