# ACPICA Source Integration

## Pinned upstream

- Project: ACPICA (ACPI Component Architecture)
- Upstream: https://github.com/open-acpica/acpica
- Pinned commit: `dee9a9e3c7979750d377995e6d58ffcc30c0d55d`
- Local path: `third_party/acpica` (Git submodule)
- Source selection policy: import only files explicitly covered by BSD-3-Clause; preserve original copyright/SPDX notices. Do not import GPL-only files.

## Existing ACPI discovery foundation

PR #686 already supplies the firmware handoff and bounded discovery foundation:
- Native BIOS stage-2 scans EBDA and the 0xE0000..0xFFFFF BIOS region on 16-byte boundaries.
- It validates RSDP signature, exact legacy/extended length, checksums and reserved bytes.
- It publishes the RSDP only when E820 proves complete reserved coverage.
- Kernel copies and validates the RSDP into kernel-owned storage.
- The existing read-only RSDT/XSDT reader discovers MADT through the bounded early identity reader.
- ACPI table reads are now admitted only when the complete physical interval is covered by non-usable entries in the active boot memory map: explicitly reserved type-2 Boot Protocol v1 descriptors for native boot, or a strictly parsed Multiboot2 memory-map tag (type 6) for GRUB (types 2/3/4 only). Only Multiboot2 memory types 2 (reserved), 3 (ACPI reclaimable), and 4 (ACPI NVS) are admitted; type 1 (available), type 5 (bad RAM), unknown types, gaps, duplicate map tags, malformed entries, and range overflow fail closed.

This is **not** ACPICA runtime integration. The native BIOS path and GRUB/Multiboot2 path have an RSDP/table-discovery foundation; no ACPICA OSL or namespace/AML interpreter is initialized.

## ACPICA integration sequence

1. Keep the upstream submodule pinned; verify per-file BSD-3-Clause coverage before importing any source.
2. Reuse the existing RSDP capture and table discovery; do not implement a second RSDP scanner or duplicate MADT decoder.
3. Reuse the kernel-owned `pros_acpi_get_boot_rsdp()` physical accessor; add a bounded firmware-RAM mapping contract where needed by ACPICA.
4. Implement a minimal OSL for allocator, physical mapping, PCI configuration, monotonic time and diagnostics, with unsupported services explicitly rejected.
5. Add scheduler-aware semaphores/mutexes and worker queue drain/cancel before namespace loading or AML execution.
6. Add SCI/APIC interrupt services only after routing, EOI, callback quiescence and teardown are validated.
7. Expose read-only table inventory before enabling AML or hardware operation regions.

## Current implementation boundary

The submodule is a source dependency only. ACPICA is not yet compiled into the kernel, linked, initialized, or used to evaluate AML. Existing table-discovery code remains the active non-ACPICA path. The high-memory mapping and map/unmap reader path are being introduced in PR #697 and require exact-head CI before verification. ACPICA OSL/namespace/AML, UEFI handoff, SCI, LAPIC/IOAPIC activation, power management and sleep remain unsupported.

See [ACPICA OSL readiness audit](ACPICA-OSL-READINESS-AUDIT.md) for the primitive-by-primitive reuse map and staged acceptance gates.
