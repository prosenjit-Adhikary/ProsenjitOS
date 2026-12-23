# ACPI table discovery and MADT parsing

This change adds a bounded, side-effect-free ACPI discovery layer for the later APIC/AP-startup work.

## Data path

1. `pros_acpi_rsdp_from_multiboot2()` scans a bounded Multiboot2 information block for the ACPI old/new RSDP tags. It validates tag sizes, alignment, checksums, duplicates, and output capacity before committing the copied RSDP.
2. `pros_acpi_find_madt()` accepts only a kernel-owned RSDP copy and a platform-supplied physical-memory reader. It validates the RSDP, chooses RSDT/XSDT, checks table bounds/checksums, and locates exactly one MADT and rejects duplicate MADT root entries. Firmware physical addresses are never cast directly to virtual pointers.
3. `pros_acpi_madt_parse()` parses a copied MADT with strict entry bounds and count limits. It records LAPIC address/flags, enabled or online-capable local APIC/x2APIC processors, IOAPICs, interrupt-source overrides, and processor-scoped or all-processor Local APIC/x2APIC NMI records. Duplicate processor IDs/UIDs, overlapping NMI routes, and malformed entries fail closed; unknown entry types are skipped.

## Limits and ownership

- Parser limits are explicit: 1 MiB maximum ACPI table length, 4096 root/MADT entries, 64 CPUs, 8 IOAPICs, 16 interrupt-source overrides, and 64 NMI records.
- The physical reader owns the mapping policy and must prove the entire requested range is accessible. These parsers do not map MMIO or dereference firmware physical addresses themselves.
- Output structures are committed only after full validation; malformed or ambiguous firmware data does not leave partially updated results.
- No APIC MSR/MMIO access, interrupt routing, AP startup, CPU-online publication, or scheduler operation is performed by this change.
- Native BIOS Stage-2 now scans the EBDA/BIOS window, validates the RSDP checksums, proves the complete range is reserved in E820, and publishes the physical range through Boot Protocol v1. The kernel revalidates the RSDP while it is still inside the early identity map.
- Full RSDT/XSDT/MADT runtime discovery and APIC initialization are still separate integration gates; the parser is not yet called during boot.

## Validation

The build runs the same parser sources in host-side tests:
- Multiboot2 ACPI RSDP tag extraction and malformed/duplicate tag rejection.
- RSDP/RSDT/XSDT checksum, range, length, and duplicate-MADT rejection using a bounded synthetic physical reader.
- MADT entry bounds, CPU/x2APIC identity, IOAPIC, ISO, local APIC/x2APIC NMI routing, duplicate, and invalid-record coverage.
- Duplicate MADT discovery through an XSDT is rejected without modifying the caller's output.

The ACPI source files are also compiled and linked into the kernel image. Both ISO QEMU and Native BIOS QEMU remain required because the parser is part of the shared kernel build, even though this PR does not yet activate it at runtime.
