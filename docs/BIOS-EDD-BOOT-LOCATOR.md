# BIOS EDD Boot-Device Locator ABI

## Status

This document defines the first typed Boot Protocol v1 BIOS EDD locator record and its kernel-side structural validation. It does **not** implement BIOS EDD collection in `boot/native_stage2.asm`, storage enumeration, firmware-to-device matching, native-root selection, or root publication.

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
| 9 | 1 | EDD version | at least 0x21 (EDD 1.1; AH=41h reports 0x21) |
| 10 | 2 | bytes per sector | power of two, 512..4096 |
| 12 | 2 | EDD features | extended disk access bit 0 must be set |
| 14 | 2 | reserved0 | zero |
| 16 | 8 | total sectors | nonzero |
| 24 | 8 | reserved | all zero |

The header's `boot_device_offset`, `boot_device_size`, and `boot_device_kind` must be present together. For this typed kind, size must be exactly 32. Existing opaque kind 1 remains available for legacy opaque payloads.

## Intended BIOS producer sequence (not yet implemented)

1. Preserve the incoming BIOS `DL` value for this boot session.
2. Call INT 13h AH=41h with the required signature and validate carry, returned signature, and extended-disk-access capability.
3. Call INT 13h AH=48h with a bounded, zero-initialized parameter buffer; validate the returned structure length before reading any optional field.
4. Validate nonzero total sectors and a supported logical sector size before constructing the typed record.
5. Publish the record in the existing bounded Boot Protocol allocation and set the three header presence fields atomically.
6. If EDD is unavailable or the returned structure is malformed, leave all three fields zero. The boot path may continue without a locator; native root discovery must then remain unavailable rather than guessing a disk.

The producer must not copy an unbounded BIOS structure or trust optional EDD path bytes before validating their declared extent. If future matching requires interface/device path information, it needs a separately versioned record extension and tests.

## Required follow-up before root integration

- BIOS producer tests for AH=41h unsupported, bad signature, carry failure, AH=48h short/oversized response, zero capacity, invalid sector size, and valid record.
- Parser tests for every field, reserved bytes, exact payload size, and malformed header presence sentinels.
- Independently enumerate operational storage transports and retain immutable transport identity (e.g. PCI BDF plus controller/port/LUN where applicable); registry indices are not identities.
- Match the BIOS locator to exactly one enumerated device; reject absent, unsupported, zero-match, and ambiguous-match cases.
- Keep UEFI device-path production separate; do not claim UEFI support until a real loader producer exists.
- Only after matching is independently tested may the resolved device be passed to bounded MBR/GPT and ProsenjitFS root candidate selection.

## Current implementation boundary

The shared ABI now defines this 32-byte record and the kernel has a host-testable decoder for its structure and limits. The native BIOS stage-2 producer still publishes no boot-device payload. No firmware locator is currently available at runtime, and no root-selection authorization is implied by this record.
