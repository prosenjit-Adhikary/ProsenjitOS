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
| 9 | 1 | EDD version | at least 0x21 (EDD 1.1; AH=41h reports 0x21) |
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

The Phoenix EDD 3.0 AH=48h parameter buffer is 0x42 bytes when the full path block is requested. The path-information length is 0x24 bytes, not 0x42; 0x42 is the full parameter-buffer size. Stage-2 requests 0x42 only when AH=41h reports EDD 3.0 or later and feature bit 2; otherwise it requests the bounded 0x1E-byte BED1 prefix. It publishes EDP3 only for a fully validated PCI host path with an ATA, ATAPI, or SCSI interface. Other path variants, short responses, checksum failures, and unsupported labels fall back to BED1 when the base prefix is valid.

## Native BIOS producer sequence (implemented)

1. Preserve the incoming BIOS `DL` value for this boot session.
2. Call INT 13h AH=41h with the required signature and validate carry, returned signature, and extended-disk-access capability.
3. Call INT 13h AH=48h with a bounded, zero-initialized parameter buffer; validate the returned structure length before reading any optional field.
4. Validate nonzero total sectors and a supported logical sector size before constructing the typed record.
5. Publish the record in the existing bounded Boot Protocol allocation and set the three header presence fields atomically.
6. If EDD is unavailable or the returned structure is malformed, leave all three fields zero. The boot path may continue without a locator; native root discovery must then remain unavailable rather than guessing a disk.

The producer validates the returned parameter length before reading the base prefix, then validates the complete 36-byte EDD 3.0 path block (signature, exact length, reserved bytes, checksum, fixed-width labels, PCI B/D/F bounds, and supported ATA/ATAPI/SCSI path fields) before copying it into EDP3. If the EDD 3.0 path is absent, malformed, unsupported, or incomplete, the producer emits BED1 instead. The kernel independently revalidates EDP3; producer validation is not a trust grant.

## Required follow-up before root integration

- Native BIOS QEMU exercises the firmware path supplied by its BIOS implementation and requires the corresponding kernel validation marker. EDP3 is conditional: firmware that does not expose a supported PCI + ATA/ATAPI/SCSI path safely publishes BED1. Unsupported/carry/bad-signature/short-parameter and malformed-path fallback branches remain without dedicated firmware-emulation runtime fixtures; add those before treating firmware diversity as fully verified.
- Parser tests for every field, reserved bytes, exact payload size, and malformed header presence sentinels.
- Independently enumerate operational storage transports and retain immutable transport identity (e.g. PCI BDF plus controller/port/LUN where applicable); registry indices are not identities.
- Match the BIOS locator to exactly one enumerated device; reject absent, unsupported, zero-match, and ambiguous-match cases.
- Keep UEFI device-path production separate; do not claim UEFI support until a real loader producer exists.
- Only after matching is independently tested may the resolved device be passed to bounded MBR/GPT and ProsenjitFS root candidate selection.

## Current implementation boundary

The shared ABI defines the 32-byte BED1 record and a separate 60-byte EDP3 path-bearing record. Native BIOS Stage-2 probes AH=41h/AH=48h, requests the 0x42-byte result only for advertised EDD 3.0 path capability, and publishes EDP3 only after producer-side validation of the supported PCI + ATA/ATAPI/SCSI subset. It falls back to BED1 when the base EDD prefix is valid but the path is unavailable or unsupported; if even the base prefix is invalid, it publishes no locator and continues boot. The kernel independently validates either record. PR #820 adds a 15-case Stage-2 firmware-response fixture covering valid EDP3, BED1 fallback, EDD 1.0 rejection, EDD 1.1 acceptance, and malformed AH=41h/AH=48h responses. PR #829 adds PCI IDE PIO discovery and a fail-closed locator-to-ATA candidate resolver; root-selection authorization and mounting remain separate work.


## Native QEMU EDD 3.0 path observation (2026-12-22)

At PR #819 exact head `5e4b0f9071b1931c9c81333fbbdd9b232c1f16d1`, the native BIOS QEMU debugcon trace showed the EDD 3.0 capability path being selected (`f`), the AH=48h minimum response accepted (`h`), and the returned structure-length byte `0x1E`. Sector-size and nonzero-capacity checks then passed (`v`, `n`), but the 0x42-byte full-table threshold did not (`1` denotes BED1 publication). The producer therefore correctly emitted BED1 and did not attempt to read or validate a path block that the firmware did not return. This observation is specific to the tested QEMU BIOS configuration; it does not establish that all SeaBIOS versions behave identically or that EDP3 is unsupported generally. EDP3 runtime publication still needs a controlled firmware/emulation fixture that supplies a valid 0x42-byte AH=48h table and exercises malformed/short fallback cases.


## Kernel-side matching policy

- **EDP3:** The kernel matches the validated PCI bus/device/function tuple and ATA master/slave number against probed PCI IDE devices. The supported Phoenix 36-byte path does not encode the IDE channel. If the same controller has multiple matching devices across channels, resolution returns an ambiguity error; capacity is not used to guess the channel.
- **BED1:** The record has no PCI/device path. The kernel may identify one ATA candidate only when sector size and total-sector count match exactly one discovered device. Zero or multiple matches fail closed. This is an untrusted boot hint, not proof of device identity and not authorization to mount a root filesystem.
- PCI IDE discovery enables I/O-port decoding and disables bus mastering before ATA PIO probing. It does not enable DMA.
- This implementation currently resolves PCI IDE/ATA PIO devices only. AHCI, NVMe, ATAPI, SCSI, and non-PCI ISA device resolution are not implemented here.
- A resolved block device is not yet the native root. Bounded partition discovery, unique ProsenjitFS root selection, mount activation, VFS/process root publication, and trusted `/init` admission remain separate v1.0 gates.


## Native ProsenjitFS candidate discovery boundary

- After a unique EDD-to-PCI/ATA match, the kernel runs the fail-closed native-root candidate selector against that one matched block device.
- The selector parses MBR/GPT and accepts exactly one usable ProsenjitFS partition; no candidate, multiple candidates, or I/O failure do not fall back to another disk or compatibility filesystem.
- This is diagnostic candidate discovery only. The EDD locator remains an untrusted device hint, not an authorization token. This change does not mount ProsenjitFS, publish a global VFS root, attach a process root, or launch /init.


## ATA PIO device-selection ordering — 2026-12-22

- PCI IDE discovery probes both master and slave devices on a channel. Probing an absent slave can leave that channel's Device/Head register selected to the absent device.
- ATA PIO read/write task-file preparation now reselects the intended device before polling the Status register; otherwise a valid master may be misclassified as absent and the first MBR read fails with ENODEV.
- Host-side ATA self-test checks selection-before-status for LBA48 master and slave commands. Native BIOS QEMU remains the runtime acceptance gate for EDD-matched partition probing.
