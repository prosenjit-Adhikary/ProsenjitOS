# ACPI MADT Discovery and xAPIC Boot Integration

**Status:** ACPI RSDP capture, bounded RSDT/XSDT discovery, MADT parsing, xAPIC/LAPIC initialization, IOAPIC discovery and masked routing are integrated into the x86-64 kernel on PR #787. Exact-head ISO and native BIOS QEMU validation passes, including a live RTC IRQ8/GSI interrupt and exactly-once EOI round-trip. Physical-device validation remains a separate outstanding gate.

## Scope delivered

- Parses a caller-supplied, already copied ACPI MADT byte range.
- Validates the APIC signature, declared table length, 1 MiB work bound, full-table checksum, fixed header, Local APIC base alignment, and reserved MADT flags.
- Decodes legacy Local APIC processor entries and x2APIC processor entries without truncating 32-bit APIC IDs.
- Decodes I/O APIC records, ISA interrupt source overrides, and the 64-bit Local APIC address override.
- Validates known entry lengths, reserved bytes, interrupt polarity/trigger encodings, duplicate processor identities/APIC IDs, duplicate I/O APIC identities/addresses/GSI bases, and duplicate ISA source overrides.
- Skips unknown length-delimited entry types for forward compatibility.
- Uses bounded fixed-capacity arrays; output is committed only when the entire table validates.

## Kernel boot integration delivered

- Multiboot2 ACPI old/new RSDP tags are requested as optional tags, bounded, checksum-validated, and copied into kernel-owned storage.
- Native Boot Protocol RSDP is validated and copied when supplied; otherwise the kernel scans the EBDA first KiB and BIOS ROM window on 16-byte boundaries.
- RSDT/XSDT and child-table physical addresses are treated as byte addresses. Firmware physical reads reuse the early identity map when possible and temporary bounded RAM mappings for higher physical addresses; acquired mappings are released after parsing.
- The boot path validates MADT topology against physical-address width, IA32_APIC_BASE, BSP identity, LAPIC address and IOAPIC ranges before enabling xAPIC delivery.
- When no valid MADT is available, x2APIC is active, APIC MSR access is unavailable, or topology validation fails, APIC routing is withheld and the existing PIC/PIT path remains active.
- The first milestone is xAPIC/BSP-only. x2APIC processor records are parsed without truncating IDs but are not started or enabled. No AP startup/SMP scheduling, MSI/MSI-X, or xHCI interrupt enablement is claimed.
- Physical firmware/chipset behavior remains unverified until physical hardware testing.

## Not included in this MADT parser

- The parser itself does not perform MMIO, modify APIC registers, or deliver interrupts; those operations are implemented by the separate APIC hardware integration layer.
- PCI MSI/MSI-X programming and xHCI interrupt delivery are separate future milestones.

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

**Integration status:** the kernel entry now calls this extractor on the
Multiboot2 path and passes the kernel-owned RSDP copy into
`pros_acpi_find_madt()`. Native BIOS boot consumes the Boot Protocol RSDP
when valid and otherwise performs the EBDA/BIOS-ROM scan before discovery.
The firmware physical-reader callback uses the existing bounded early
identity window or temporary RAM mappings for higher physical ranges and
releases those mappings after MADT parsing. QEMU logs on the current PR head
confirm MADT discovery and parsing for both ISO and native BIOS boots.
