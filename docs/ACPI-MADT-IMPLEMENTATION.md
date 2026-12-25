# ACPI MADT Discovery Foundation

**Status:** the bounded MADT decoder, Multiboot2 RSDP capture, and bounded RSDT/XSDT-to-MADT discovery are implemented and tested. Native BIOS RSDP discovery, publishing parsed MADT entries as live CPU/APIC topology, and APIC activation remain out of scope.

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
prefers the XSDT for ACPI revision 2+ when its address is nonzero. If that
XSDT cannot be read or fails root-table signature, length, checksum, entry
width, or bounded-entry validation, it falls back to the RSDT when present.
A structurally valid XSDT remains authoritative while its entries are
searched for the APIC (MADT) signature. The MADT header/table is also mapped and checksum
validated, and its physical address and declared length are returned.

All physical access is delegated to a platform-supplied bounded reader
callback. The parser never casts firmware physical addresses into pointers.
Its result is committed only after complete successful discovery. A host test
covers valid XSDT discovery, malformed RSDP, root checksum failure, and an
unmapped firmware address. The root parser and test are built into the normal
kernel/host validation path.

The root-table decoder is called during kernel startup only after the final
paging root and physical-memory admission are ready. Multiboot2 RSDP tags are
extracted and copied into kernel-owned storage; native Boot Protocol v1 RSDP
fields are consumed only when the validated RSDP range lies inside the early
identity window. Root and child tables are then mapped through the bounded
physical reader, subject to the CPU-reported physical-address limit, x86-64
PTE address width, and the admitted firmware memory map; ACPI tables are not
restricted to the first GiB.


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

## Kernel boot integration delivered by PR #831

Kernel entry preserves the original Multiboot2 magic and information pointer
across the GRUB-to-Boot-Protocol-v1 adapter. After the translated boot block
has passed validation, the kernel calls
`pros_acpi_rsdp_from_multiboot2()` on the original Multiboot2 information
structure and copies the validated RSDP into kernel-owned storage. If the
optional ACPI tag is absent or malformed, capture fails closed and startup
continues without ACPI topology discovery.

For a native Boot Protocol v1 handoff, kernel entry consumes the RSDP fields
only when they are present, within the existing first-GiB early identity
window, within the destination capacity, and accepted by the RSDP validator.
The current native BIOS stage-2 path does **not** independently scan firmware
memory for an RSDP, populate these fields, or reserve a copied RSDP range in
its E820-derived handoff map. Therefore this native path is not yet a complete
firmware RSDP handoff.

The kernel copies the bounded Boot Protocol v1 metadata needed by ACPI
discovery into kernel-owned BSS before the later full `paging_init()` call;
the original handoff allocation is not dereferenced after paging removes its
identity mapping. Physical-memory admission completes first. After
`paging_init()` and `paging_selftest()` publish and validate the final page
tables, kernel startup calls `pros_acpi_find_madt()` through a bounded
physical reader. Each requested physical interval must be wholly covered by
the normalized usable/ACPI-reclaim/ACPI-NVS admission map, fit the CPU
physical-address limit, and be mapped read-only, NX, and write-back. Generic
E820 type-2 reserved ranges and MMIO are denied; there is no adjacent-RAM,
alignment, or size heuristic. Invalid/unreadable XSDT root tables fall back
to a valid RSDT when present. Reader aliases are released after discovery and
MADT parsing. A successful discovery logs the RSDT/XSDT and MADT physical
address/length.

Kernel startup passes the admitted MADT bytes to `pros_acpi_madt_parse()`
and retains the bounded decoded CPU, I/O APIC, and interrupt-override records
in kernel-owned state. This is parser integration only: decoded records are
not yet published as live scheduler CPU topology, and there is no LAPIC or
IOAPIC MMIO activation, interrupt routing/EOI, AP startup, or SMP scheduler
enablement in this integration. Firmware-table mappings remain bounded by
the CPU-derived physical-address limit, the x86-64 PTE address field, the
ACPI reader's per-table length/entry/mapping budgets, and the validated
firmware memory map. Host parser tests and a GRUB QEMU boot that deliberately
rejects SeaBIOS's generic-reserved RSDT do not establish successful physical
firmware MADT discovery on that machine, native BIOS RSDP discovery, or
operational APIC/SMP support.
