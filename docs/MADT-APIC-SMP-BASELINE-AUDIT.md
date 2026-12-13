# MADT / APIC / SMP Baseline Audit

Audit ref: PR #789 head `6db956f5be394683b3dd42724587c88b5381e55e`
Base implementation: PR #787 head `64dd6a60a52f107891568b800c31ed1510aa491f`
Audit boundary: GitHub source inspection and recorded GitHub Actions results. No physical hardware test is claimed.

## Corrected baseline

The ACPI/MADT and first xAPIC/BSP integration are not blank or wholly missing. The following foundations already exist on the PR #787 base and must be reused rather than recreated:

- Multiboot2 ACPI old/new RSDP tag extraction and validation in `kernel/acpi_boot.c`.
- Native boot-protocol RSDP handling and EBDA/BIOS-ROM fallback scan in the boot integration.
- Bounded RSDT/XSDT discovery with a physical-reader callback in `kernel/acpi_root.c`.
- MADT parsing in `kernel/acpi_madt.c`, including LAPIC address override, legacy/x2APIC CPU records, IOAPIC entries, ISA interrupt-source overrides, checksums, bounds, duplicate checks and unknown-entry skipping.
- IA32_APIC_BASE decoding, physical-width and topology validation, LAPIC register decoding, GSI range validation, ISA IRQ resolution, and vector ownership in `kernel/apic.c`.
- Guarded IA32_APIC_BASE MSR access, LAPIC initialization/EOI/ESR handling, IOAPIC discovery, mask-all, masked route programming and readback in `kernel/apic_hw.c`.
- PIC/PIT fallback remains present in `kernel/pic.c`; APIC bring-up is BSP-only and keeps the legacy timer path.
- The controlled RTC IRQ8/GSI route and exactly-once EOI round-trip are documented in `docs/ACPI-MADT-IMPLEMENTATION.md` and `docs/APIC-IOAPIC-IMPLEMENTATION-DESIGN.md`.

Existing host coverage includes:
- `tests/acpi_boot_test.c`
- `tests/acpi_root_test.c`
- `tests/acpi_madt_test.c`
- `tests/apic_base_test.c`

These tests cover parser bounds/checksums, RSDP precedence, RSDT/XSDT discovery, MADT entry validation, APIC-base decoding, topology, ISO polarity/trigger, GSI ownership, masked redirection construction and vector lifecycle. Host tests do not prove privileged MMIO/MSR behavior.

## Exact-head CI evidence

For PR #789 head `6db956f5be394683b3dd42724587c88b5381e55e`:

- Build and Boot workflow run 14957: overall SUCCESS.
- Kernel/artifact build: SUCCESS.
- exFAT formatter test: SUCCESS.
- ISO QEMU boot: SUCCESS.
- Native BIOS QEMU boot: SKIPPED by path selection on this test-only commit; this is not a pass.
- Security Architecture workflow run 14444: SUCCESS.
- Architecture/documentation contract and timer assembly invariant steps were SKIPPED by path selection; do not count them as passes.

Earlier PR #787 documentation records exact-head ISO and Native BIOS QEMU validation, including RTC GSI delivery and exactly-once EOI. That historical evidence must not be represented as a Native BIOS run on this PR #789 head.

## Remaining implementation gates

1. **SMP per-CPU architecture:** per-CPU data and lookup, per-CPU GDT/IDT/TSS, IST and privilege stacks, and AP-local interrupt initialization.
2. **AP startup:** low-memory trampoline lifetime/ownership, INIT/SIPI sequencing, bounded startup timeout, APIC-ID verification, failure cleanup, and QEMU multi-vCPU coverage.
3. **SMP safety:** per-CPU scheduler/current-thread/runqueues, stack and physical allocator synchronization, object/IPC lifetime safety, interrupt-safe locks, IPI support, and TLB shootdown.
4. **Runtime x2APIC:** safe indexed MSR access/fixups, mode transition policy, x2APIC ID/ICR semantics, and xAPIC fallback tests.
5. **MSI/MSI-X:** reuse existing PCI capability discovery; validate MSI message formats and MSI-X BAR/table/PBA bounds, mapping lifetime, masking, readback, rollback, teardown and device-level QEMU coverage.
6. **Final validation:** run both ISO and Native BIOS QEMU on the final exact head, plus multi-vCPU tests, all host regressions, architecture/security contracts and timer/interrupt invariants.

## Explicit constraints

- Do not remove or regress the working BSP PIC/PIT fallback.
- Do not enable AP execution before per-CPU architectural state and scheduler/allocator synchronization are ready.
- Do not enable MSI/MSI-X before vector, handler, mask, EOI and teardown lifecycles are stable.
- Do not claim physical-hardware validation; it is unavailable in this environment.
- Keep PR #789 draft/unmerged until all implementation and exact-head validation gates pass.
