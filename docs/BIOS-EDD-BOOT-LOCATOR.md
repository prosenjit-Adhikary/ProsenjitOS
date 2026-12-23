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

## Separate EDD 3.0 path-bearing record (kernel validator implemented)

The EDD 3.0 record is a distinct Boot Protocol device kind (`PROSENJIT_BOOT_DEVICE_BIOS_EDD_PATH_V1`) with its own 60-byte `EDP3` wire record. It does not change the 32-byte `BED1` layout above. The record carries the same bounded capacity/sector-size hints plus the original 36-byte EDD path-information block returned by INT 13h AH=48h beginning at parameter-buffer offset 0x1E.

| Record offset | Width | Field | Validation |
|---:|---:|---|---|
| 0 | 4 | EDP3 magic | exact |
| 4 | 2 | record size | exactly 60 |
| 6 | 1 | record version | exactly 1 |
| 7 | 1 | source | BIOS EDD |
| 8 | 1 | BIOS drive | firmware-local only |
| 9 | 1 | EDD revision | at least 0x30 |
| 10 | 2 | logical bytes/sector | power of two, 512..4096 |
| 12 | 2 | AH=41h feature bitmap | bits 0 and 2 required |
| 14 | 2 | reserved | zero |
| 16 | 8 | total sectors | nonzero |
| 24 | 2 | path signature | 0xBEDD |
| 26 | 1 | path information length | exactly 0x24 (36 bytes) |
| 27 | 3 | reserved | zero |
| 30 | 4 | host bus | ASCIZ `PCI` or `ISA` |
| 34 | 8 | interface type | ASCIZ `ATA`, `ATAPI`, `SCSI`, `USB`, `1394`, or `FIBRE` |
| 42 | 8 | interface path | PCI B/D/F or ISA base address; reserved bytes zero |
| 50 | 8 | device path | interface-specific encoding |
| 58 | 1 | reserved | zero |
| 59 | 1 | checksum | 8-bit sum of path bytes 24..59 equals zero |

The kernel validator checks the complete 36-byte path checksum, fixed-string termination/padding, supported host/interface labels, PCI slot/function bounds and reserved bytes, ISA path reserved bytes, and ATA/ATAPI/SCSI device-path reserved fields. EDD 3.0 defines the USB device-path encoding as undetermined; the parser preserves those bytes but they cannot be used as identity. Unknown host/interface encodings fail closed.

The Phoenix EDD 3.0 AH=48h parameter buffer is 0x42 bytes when the full path block is requested. The path-information length is 0x24 bytes, not 0x42; 0x42 is the full parameter-buffer size. The current Stage-2 producer still requests only 0x1E bytes and publishes only BED1. It does not yet emit EDP3.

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

The shared ABI defines the 32-byte BED1 record and a separate 60-byte EDP3 path-bearing record validator. Native BIOS Stage-2 currently probes AH=41h/AH=48h and publishes BED1 only after validating EDD support, returned parameter length, nonzero capacity, and a supported power-of-two sector size. The kernel handoff path dispatches EDP3 to its strict validator, and host adversarial tests cover that validator. The Stage-2 producer has not yet been extended to request or publish the 0x42-byte EDD 3.0 result. Unsupported/malformed firmware fallback is not yet separately emulated, and no firmware locator-to-kernel-device match or root-selection authorization is implemented.
