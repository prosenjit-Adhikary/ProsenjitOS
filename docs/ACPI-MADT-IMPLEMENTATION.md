# ACPI MADT Discovery Foundation

**Status:** bounded MADT decoder and RSDT/XSDT discovery implemented; Multiboot2 and native BIOS Boot Protocol v1 RSDP ingestion are wired. APIC activation and interrupt routing remain unimplemented.

## Scope delivered

- Parses a caller-supplied, already copied ACPI MADT byte range.
- Validates the APIC signature, declared table length, 1 MiB work bound, full-table checksum, fixed header, Local APIC base alignment, and reserved MADT flags.
- Decodes legacy Local APIC processor entries and x2APIC processor entries without truncating 32-bit APIC IDs.
- Decodes I/O APIC records, ISA interrupt source overrides, and the 64-bit Local APIC address override.
- Validates known entry lengths, reserved bytes, interrupt polarity/trigger encodings, duplicate processor identities/APIC IDs, duplicate I/O APIC identities/addresses/GSI bases, and duplicate ISA source overrides.
- Skips unknown length-delimited entry types for forward compatibility.
- Uses bounded fixed-capacity arrays; output is committed only when the entire table validates.

## Not included / not a completion claim

- LAPIC/IOAPIC MMIO mapping, register access, timer/vector setup, APIC ID validation, interrupt routing, or EOI.
- PCI MSI/MSI-X programming.
- No xHCI interrupt is enabled by this parser.

## Reuse and provenance

This parser is a small freestanding decoder for the ACPI MADT wire format; no third-party kernel, scheduler, driver manager, or ACPI implementation code is copied in this change. The later USB host-class stage is planned to reuse selected TinyUSB host class sources under their upstream MIT licensing, with an xHCI HCD adapter over the existing ProsenjitOS controller. Per-file license/provenance review remains mandatory before vendoring.

TinyUSB upstream references:
- https://github.com/hathach/tinyusb
- https://docs.tinyusb.org/en/latest/reference/class/host.html
- https://github.com/hathach/tinyusb/blob/master/src/host/hcd.h

## Verification required

- Host adversarial parser test is run by `scripts/build.sh`.
- Kernel object is compiled and linked by the normal freestanding build.
- Kernel source/header change selects the ISO QEMU integration gate under `scripts/classify_ci_changes.sh`.
- A passing host parser test does not prove firmware table discovery or interrupt delivery.


## RSDT/XSDT discovery foundation

The next increment adds `kernel/acpi_root.c` and its public contract in
`kernel/include/acpi_root.h`. Given a copied, checksum-validated RSDP, it
selects the XSDT for ACPI revision 2+ when its address is nonzero, otherwise
uses the RSDT. It validates the selected root table's signature, declared
length, checksum, entry width, and bounded entry count before searching for
the APIC (MADT) signature. The MADT header/table is also mapped and checksum
validated, and its physical address and declared length are returned.

All physical access is delegated to a platform-supplied bounded reader
callback. The parser never casts firmware physical addresses into pointers.
Its result is committed only after complete successful discovery. A host test
covers valid XSDT discovery, malformed RSDP, root checksum failure, and an
unmapped firmware address. The root parser and test are built into the normal
kernel/host validation path.

The root-table decoder is now called during kernel startup after the paging
layer establishes its existing 0..1-GiB identity window. Multiboot2 RSDP tags
are extracted and copied into kernel-owned storage; native Boot Protocol v1
RSDP fields are consumed only when the validated physical range lies inside
that early window. The callback rejects any root/child table outside the
window. This does not yet support ACPI tables above 1 GiB.


## Multiboot2 RSDP tag request and decoder

The Multiboot2 header now requests ACPI old/new RSDP information tags (types
14 and 15) in a separate **optional** information-request tag. This does not
make GRUB boot contingent on firmware exposing either tag.

`kernel/acpi_boot.c` provides a bounded extractor for the Multiboot2
information structure. It validates total size, reserved header word, every
tag's size and alignment, the mandatory terminal end tag, a 4096-tag work
budget, and the RSDP signature/revision/checksums. It rejects duplicate ACPI
tags and prefers the extended tag when both old and new tags are present.
Output is copied only after the complete tag stream validates.

Host tests cover old/new RSDP, precedence, malformed lengths, duplicate tags,
checksum failures, missing end tag, and output preservation on failure.
The parser is compiled and linked into the kernel and its test selects the
kernel/ISO QEMU CI path.

**Native BIOS handoff integration (PR #686):** stage-2 scans the first 1 KiB
of the EBDA and then the 0xE0000..0xFFFFF BIOS window on 16-byte boundaries.
It accepts only revision-0 20-byte RSDPs or revision-2+ extended RSDPs whose
length, legacy checksum, extended checksum, and reserved bytes validate.
Before publishing the physical address and exact length in Boot Protocol v1,
stage-2 proves that the complete RSDP range is contiguously covered by
non-usable E820 descriptors. The kernel independently validates and copies
the RSDP into kernel-owned storage before final paging; RSDT/XSDT and MADT
discovery then use the bounded early identity reader.

If no valid reserved RSDP is found, ACPI remains optional and the BIOS boot
continues without ACPI topology. The handoff does not copy firmware tables in
stage-2 and does not reserve or relocate them; it only publishes the original
firmware-owned RSDP range after the E820 reservation proof.

**Remaining integration boundary:** the UEFI loader does not yet exist, and
the firmware physical-reader is limited to the current 0..1-GiB early identity
window. Firmware ACPI tables above that window remain unsupported. LAPIC/
IOAPIC mapping and initialization, vector allocation, EOI handling, PCI
MSI/MSI-X programming, and xHCI interrupt delivery remain unimplemented.
