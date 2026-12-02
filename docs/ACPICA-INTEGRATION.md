# ACPICA Source Integration

## Pinned upstream

- Project: ACPICA (ACPI Component Architecture)
- Upstream: https://github.com/open-acpica/acpica
- Pinned commit: `dee9a9e3c7979750d377995e6d58ffcc30c0d55d`
- Local path: `third_party/acpica` (Git submodule)
- Source selection policy: select only files covered by BSD-3-Clause; preserve original copyright/SPDX notices. Do not import GPL-only files.

## Existing discovery and mapping foundation

- Native BIOS stage-2 scans EBDA and the 0xE0000..0xFFFFF BIOS region on 16-byte boundaries, validates RSDP signature/length/checksums/reserved bytes, and publishes only an E820-covered firmware object.
- Multiboot2 accepts the validated ACPI RSDP tags and parses the type-6 memory map with strict tag/entry bounds.
- The kernel copies the RSDP into a page-aligned kernel-owned buffer and exposes its physical address/length through `pros_acpi_get_boot_rsdp()`.
- RSDT/XSDT/MADT discovery uses bounded map/unmap callbacks. Low identity reads are admitted by the active boot map. Any WB high-memory alias requires the entire page-rounded span to be ACPI reclaimable/NVS: Boot Protocol v1 types 5/6 or Multiboot2 types 3/4. Generic reserved type 2 is excluded from WB aliases because it can include MMIO.
- The high-memory firmware window is read-only, NX and default-WB; it is distinct from the uncached device-MMIO window. The mapper checks CPU MAXPHYADDR and PTE width, supports unaligned/multi-page intervals, rolls back partial mappings and has explicit unmap. PR #698 adds bounded first-fit virtual-range reuse and is required before ACPICA core repeatedly maps/unmaps high-memory tables.

## OSL adapter foundation

PR #699 adds a small ProsenjitOS-specific ACPICA OSL adapter compiled against the pinned upstream headers:
- A reproducible local platform shim selects ProsenjitOS in ACPICA's `acenv.h`; `scripts/prepare_acpica.sh` verifies the exact upstream pin before applying it.
- Root-pointer, map/unmap, allocation/free/zeroed allocation, physical translation, page-table-backed readable/writable checks, monotonic timer and bounded serial diagnostics are implemented. High-memory firmware aliases remain read-only/NX; the trusted kernel-owned RSDP copy is correctly reported writable.
- PCI configuration reads reuse the existing serialized mechanism-1 accessor for segment zero; PCI writes remain unsupported.
- Unsupported locks/semaphores/caches, worker execution, interrupt registration, port I/O, operation-region memory access, calibrated stalls and debugger input return `AE_SUPPORT` or null handles. `AcpiOsSleep()` is currently a timer-based busy wait, not a blocking scheduler sleep, and must not be treated as general AML sleep support.
- `ACPI_SINGLE_THREADED` is a compile-time guard for this early adapter stage. It is not an SMP-safe synchronization implementation.

The boot-time OSL contract self-test checks the kernel-owned root-pointer mapping, physical translation, writable permission of the trusted RSDP copy, allocator zeroing/free, timer monotonicity, and representative unsupported-service rejection. Existing paging self-tests separately cover read-only/NX high-memory firmware aliases.

## Integration sequence

1. Keep the upstream submodule pinned; preserve per-file BSD-3-Clause notices for any future imported source.
2. Reuse the existing RSDP capture, table discovery and mapping; do not add a second scanner or MADT decoder.
3. Complete exact-head Build, Security Architecture, ISO QEMU and native BIOS QEMU validation for the OSL adapter.
4. Implement scheduler-aware semaphores/mutexes, safe lock semantics and bounded worker queue drain/cancel before ACPICA namespace initialization.
5. Compile only the required BSD-3-Clause ACPICA core source manifest; add a link-time OSL symbol-completeness check.
6. Expose a read-only ACPICA table inventory and compare it with the existing RSDT/XSDT/MADT parser.
7. Add SCI/APIC interrupt services only after routing, EOI, callback quiescence and teardown are validated.
8. Enable AML and hardware operation regions only behind explicit address/width/resource policy.

## Current implementation boundary

The OSL adapter object is compiled and linked, but ACPICA core source files are **not** compiled or linked. The kernel does not call `AcpiInitializeSubsystem()`, initialize an ACPICA namespace, evaluate AML, or expose ACPI operation regions. Semaphore/mutex/cache/worker/interrupt/port/memory-write services remain unsupported. UEFI handoff, SCI, LAPIC/IOAPIC activation, MSI/MSI-X, power management and sleep remain unsupported.

See [ACPICA OSL readiness audit](ACPICA-OSL-READINESS-AUDIT.md) for the detailed interface mapping, unsupported contracts, and acceptance gates.
