# ACPI MADT Discovery Foundation

**Status:** bounded MADT table decoder implemented and host-test wired; firmware discovery and APIC activation are not implemented by this change.

## Scope delivered

- Parses a caller-supplied, already copied ACPI MADT byte range.
- Validates the APIC signature, declared table length, 1 MiB work bound, full-table checksum, fixed header, Local APIC base alignment, and reserved MADT flags.
- Decodes legacy Local APIC processor entries and x2APIC processor entries without truncating 32-bit APIC IDs.
- Decodes I/O APIC records, ISA interrupt source overrides, and the 64-bit Local APIC address override.
- Validates known entry lengths, reserved bytes, interrupt polarity/trigger encodings, duplicate processor identities/APIC IDs, duplicate I/O APIC identities/addresses/GSI bases, and duplicate ISA source overrides.
- Skips unknown length-delimited entry types for forward compatibility.
- Uses bounded fixed-capacity arrays; output is committed only when the entire table validates.

## Not included / not a completion claim

- Locating RSDP from Multiboot2 or the native Boot Protocol v1 handoff.
- Mapping and validating RSDT/XSDT and child SDT physical ranges.
- Selecting the MADT from XSDT/RSDT.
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

**Still not implemented:** neither boot producer currently supplies a copied
RSDP to this API. The Multiboot2 information-request header still requests
only the memory map, and the native BIOS stage-2 still advertises no ACPI
copy. There is no firmware physical-memory mapper, no RSDT/XSDT discovery
caller, and no LAPIC/IOAPIC initialization or interrupt routing. The new code
is a tested decoder foundation, not proof of firmware discovery on hardware.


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

**Remaining integration boundary:** kernel entry does not yet call this
extractor or pass the copied RSDP into `pros_acpi_find_madt()`. Native BIOS
stage-2 still does not scan/copy an RSDP or reserve that copied range in its
E820-derived handoff map. The firmware physical-reader callback is not yet
wired to an approved mapped window. Therefore neither boot path is yet
claiming operational ACPI discovery.
