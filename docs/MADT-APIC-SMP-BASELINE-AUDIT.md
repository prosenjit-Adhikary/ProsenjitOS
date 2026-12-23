# MADT / APIC / SMP Baseline Audit

Audit ref: PR #789 source snapshot `fbc1e103f4ceabe618ca9c09654021dd25cdc028` (the source snapshot reviewed for this audit)
Base implementation: PR #787 head `64dd6a60a52f107891568b800c31ed1510aa491f`
Audit boundary: GitHub source inspection and recorded GitHub Actions results. No physical hardware test is claimed.

## Corrected baseline

The ACPI/MADT and first xAPIC/BSP integration are not blank or wholly missing. The following foundations already exist on the PR #787 base and must be reused rather than recreated:

- Multiboot2 ACPI old/new RSDP tag extraction and validation in `kernel/acpi_boot.c`.
- Native boot-protocol RSDP handling and EBDA/BIOS-ROM fallback scan in the boot integration.
- Bounded RSDT/XSDT discovery with a physical-reader callback and generic, checksum-validated SDT lookup by signature (including FADT/FACP discovery groundwork) in `kernel/acpi_root.c`.
- MADT parsing in `kernel/acpi_madt.c`, including LAPIC address override, legacy/x2APIC CPU records, IOAPIC entries, ISA interrupt-source overrides, checksums, bounds, duplicate checks and unknown-entry skipping.
- IA32_APIC_BASE decoding, physical-width and topology validation, LAPIC register decoding, GSI range validation, ISA IRQ resolution, and vector ownership in `kernel/apic.c`.
- Guarded IA32_APIC_BASE MSR access, LAPIC initialization/EOI/ESR handling, IOAPIC discovery, mask-all, masked route programming and readback in `kernel/apic_hw.c`.
- PIT is initialized first through `kernel/timer.c`; on the ExtINT-compatible BSP path, the scheduler clock now hands off to fixed LAPIC vector `0x40` and masks PIC IRQ0. Legacy PIC/PIT remains the rollback path and the reserved-LINT0 compatibility path.
- The controlled RTC IRQ8/GSI route and exactly-once EOI round-trip are documented in `docs/ACPI-MADT-IMPLEMENTATION.md` and `docs/APIC-IOAPIC-IMPLEMENTATION-DESIGN.md`.

Existing host coverage includes:
- `tests/acpi_boot_test.c`
- `tests/acpi_root_test.c` (including generic FADT/FACP lookup, duplicate-signature rejection, checksum validation, and unchanged-output-on-failure)
- `tests/acpi_madt_test.c`
- `tests/apic_base_test.c`

These tests cover parser bounds/checksums, RSDP precedence, RSDT/XSDT discovery, MADT entry validation, APIC-base decoding, topology, ISO polarity/trigger, GSI ownership, masked redirection construction and vector lifecycle. Host tests do not prove privileged MMIO/MSR behavior.

## Exact-head CI evidence

For PR #789 head `6db956f5be394683b3dd42724587c88b5381e55e`:

- Build and Boot workflow run `49116051900`: overall SUCCESS.
- Kernel/artifact build: SUCCESS.
- exFAT formatter test: SUCCESS.
- ISO QEMU boot: SUCCESS.
- Native BIOS QEMU boot: SKIPPED by path selection on this test-only commit; this is not a pass.
- Security Architecture workflow run `49116051912`: SUCCESS.
- Architecture/documentation contract and timer assembly invariant steps were SKIPPED by path selection; do not count them as passes.

Earlier PR #787 documentation records exact-head ISO and Native BIOS QEMU validation, including RTC GSI delivery and exactly-once EOI. That historical evidence must not be represented as a Native BIOS run on this PR #789 head.

## Additional foundational gaps confirmed by source inspection

The LAPIC timer now has both a **diagnostic calibration path** and a **validated-by-QEMU scheduler-clock handoff** on the ExtINT-compatible BSP path:

- `kernel/timer.c::timer_init()` still initializes PIT channel 0 and `pic_init_for_timer()` as the boot-time reference source. After successful handoff, the same `timer_dispatch()`, `timer_ticks()`, and `timer_should_preempt()` path is driven by the fixed LAPIC timer ISR instead.
- `kernel/kernel.c::apic_test_lapic_timer()` calibrates the LAPIC down-counter against PIT ticks on the ExtINT-compatible path using a temporary diagnostic vector and probe callback. It verifies periodic delivery and exactly-once EOI before attempting scheduler-clock handoff.
- The fixed local timer vector `0x40` has a dedicated scheduler-aware `isr_apic_timer` entry and a pre-registered `timer_dispatch` callback. The new handoff masks and verifies PIC IRQ0 first, then unmasks the fixed LAPIC timer; both sources therefore cannot increment the monotonic counter concurrently. It preserves the existing tick counter and verifies at least three fixed-vector timer IRQs with exactly-once EOI.
- If fixed-vector activation or delivery fails, the handoff masks/stops the LAPIC timer, drains any accepted vector, and only then restores and verifies PIC IRQ0. Stop/drain/PIT rollback failures fail-stop rather than running with two clock sources or no known clock.
- On firmware where BSP LINT0 is reserved for NMI, the current compatibility path still defers BSP NMI activation and disables LAPIC delivery so legacy PIC/PIT remains the clock. The new PIT-calibrated migration is not attempted on that branch because its reference IRQ path is unavailable without borrowing the reserved LINT0. A separate reference clock (e.g. validated ACPI PM timer/HPET/TSC source) is still needed to support both LINT0 NMI and LAPIC scheduler timing there.
- **LINT0/NMI versus PIT/ExtINT interlock (fallback implemented; reserved-LINT0 migration remains open):** `apic_enable_bsp_lint_nmis()` now checks the BSP's MADT LINT0 NMI reservation before running the self-NMI test or enabling any firmware LINT NMI route. If LINT0 is reserved, NMI activation is deferred. The following PIC compatibility stage masks LAPIC delivery and requires a verified IA32_APIC_BASE global-disable readback before clearing the live LAPIC pointer; all IOAPIC routes remain masked, so the legacy 8259/PIT path is restored. A failure to disable the APIC stops boot rather than continuing without a timer. Firmware's NMI reservation is never overridden. This is a fail-safe compatibility fallback, not the final solution: the preferred completion remains a validated scheduler-clock handoff to the fixed LAPIC timer, after which firmware LINT0 NMI can be enabled without borrowing LINT0 for ExtINT.
- The assembly invariant script checks source ordering and frame shape; it is not a substitute for QEMU IRQ delivery, timer drift/monotonicity tests, exact-once EOI checks, or interrupt-controller hardware behavior.

These are remaining implementation gaps, not merely CI-selection gaps. The default ExtINT-compatible BSP path now has a QEMU-validated LAPIC scheduler-clock handoff. The reserved-LINT0/NMI path still uses the legacy PIC/PIT fallback because a separate calibration reference is not yet implemented; do not claim that branch supports simultaneous firmware LINT0 NMI and LAPIC scheduler timing.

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


## LINT0/PIT interlock implementation follow-up (2026-12-14)

- Implemented a BSP MADT LINT0 NMI preflight before the self-NMI smoke test. When LINT0 is reserved, no BSP LINT NMI route is unmasked.
- The PIC compatibility stage now fail-closes by masking LAPIC delivery, verifying IA32_APIC_BASE global disable, clearing the active LAPIC pointer, and returning to the legacy PIC/PIT interrupt path. A global-disable/readback failure halts rather than leaving the scheduler without a clock.
- Added source-contract checks for preflight ordering and fallback behavior in `scripts/test_timer_irq_assembly.sh`.
- This commit is not yet validated by exact-head build, ISO QEMU, Native BIOS QEMU, or security workflow. The LINT0 NMI path is deferred until a scheduler-clock handoff exists; this does not complete the LAPIC scheduler timer migration.


## LAPIC scheduler-clock handoff implementation follow-up (2026-12-14)

- Added a real BSP scheduler-clock handoff on the validated LINT0-ExtINT-compatible path. The temporary vector remains a calibration/diagnostic probe only and never increments scheduler ticks.
- The scheduler source is the pre-registered fixed LAPIC vector `0x40`, whose dedicated ISR invokes `timer_dispatch()`, `timer_should_preempt()`, and the APIC dispatcher's single LAPIC EOI path.
- Handoff order is break-before-make: configure fixed LAPIC timer masked; mask and read back PIC IRQ0; unmask LAPIC timer; verify at least three timer IRQs and exact EOI accounting. The existing monotonic `timer_ticks()` counter and 100-Hz target are preserved.
- Failure path stops/masks the LAPIC timer, waits for vector quiescence, then unmasks and verifies PIC IRQ0. Any inability to stop/drain/restore fail-stops rather than allowing simultaneous clock sources or an unclocked scheduler.
- Added source-contract checks for fixed-vector registration, PIT-before-LAPIC ordering, delivery/EOI accounting, and stop-before-PIT-rollback ordering in `scripts/test_timer_irq_assembly.sh`.
- The BSP LINT0-NMI-reserved branch remains on legacy PIC/PIT and defers NMI/APIC delivery. It needs an independent, validated calibration reference before a future LAPIC timer handoff can preserve both firmware NMI and scheduler timekeeping.
- This implementation has not yet passed exact-head Build/Boot, ISO QEMU, Native BIOS QEMU, and Security validation. No physical hardware validation is claimed.


## Exact-head scheduler-clock handoff validation (2026-12-14)

- Code head: `06bee079c8eac2e1b6bf43de17c7ac5439d64ae7`.
- Build/Boot workflow run `49219736910`: SUCCESS. Kernel/artifact build, timer IRQ assembly/source-contract checks, ISO QEMU boot, and Native BIOS QEMU boot all passed.
- Security Architecture workflow run `49219736936`: SUCCESS.
- Both ISO and Native BIOS serial logs show the temporary diagnostic timer test passing with exactly-once EOI, followed by `LAPIC fixed-vector scheduler clock active; PIT IRQ0 masked; monotonic tick counter preserved` with three fixed-vector deliveries and exactly-once EOI.
- Both boot paths subsequently passed the thread lifecycle/run-queue scheduler test and CPL3 user-mode/IPC syscall test.
- This proves the default ExtINT-compatible QEMU boot path only. The MADT BSP LINT0-NMI-reserved branch remains on PIC/PIT fallback and is not exercised by default QEMU firmware. Physical hardware validation remains outstanding.


## ACPI FADT discovery groundwork (2026-12-14)

- Added `pros_acpi_find_table()` to the bounded RSDT/XSDT reader. It resolves exactly one requested four-byte SDT signature, validates candidate length/checksum, rejects duplicate matching signatures, and leaves output unchanged on failure.
- Kept `pros_acpi_find_madt()` as a compatibility wrapper over the generic lookup so existing MADT boot flow and tests continue using the same API.
- Expanded `tests/acpi_root_test.c` with FADT/FACP lookup, absent-signature behavior, candidate checksum rejection, duplicate FADT ambiguity, and output-preservation checks.
- Exact tested code head: `21b16109e8747cb1e7e4ec17d857893c3742ae9c`.
- Build/Boot workflow `49220757219`: SUCCESS — ACPI root-table host tests, kernel/artifact build, timer source-contract checks, ISO QEMU boot, and Native BIOS QEMU boot all passed.
- Security Architecture workflow `49220757260`: SUCCESS.
- QEMU logs also reconfirm fixed LAPIC scheduler-clock activation and CPL3 user-mode/IPC milestones on both boot paths.
- This is discovery groundwork only. FADT PM timer block decoding, I/O-port validation, PM timer monotonic-read self-test, and PM-timer-calibrated LAPIC handoff for the BSP LINT0-NMI-reserved branch remain unimplemented. Do not claim the reserved-LINT0 branch is solved.


## FADT PM timer descriptor parser (2026-12-14)

- Added `pros_acpi_fadt_decode_pm_timer()` in `kernel/acpi_fadt.c`. It validates FADT signature, declared bounds, checksum, PM_TMR_LEN, legacy I/O port range, and X_PM_TMR_BLK GAS address space/range.
- Honors `TMR_VAL_EXT` to distinguish 24-bit and 32-bit PM timer counters and returns the corresponding wrap mask. X_PM_TMR_BLK takes precedence when it is usable; unsupported GAS spaces may fall back to a valid legacy PM_TMR_BLK.
- Decodes System I/O and System Memory GAS descriptors without performing hardware access. Runtime MMIO mapping and timer reads are deliberately not claimed yet.
- Added host tests for legacy I/O, 24/32-bit width, extended I/O and memory GAS, precedence/fallback, unsupported spaces, invalid address/length, missing timer, malformed signature, short table, checksum, and null arguments.
- Exact tested code head: `50d25eb7184a6cc707889f16c423eee7d9289868`.
- Build/Boot workflow `49221349937`: SUCCESS — FADT and root-table host tests, kernel build, ISO QEMU, and Native BIOS QEMU.
- Security Architecture workflow `49221349969`: SUCCESS.
- The descriptor parser is groundwork only. FADT discovery integration in the boot path, bounded PM timer I/O/MMIO reads, monotonic/wrap self-test, and PM-timer-calibrated LAPIC handoff for reserved BSP LINT0 NMI remain outstanding.


## Reserved-LINT0 PM-timer scheduler handoff (2026-12-14)

- Boot now discovers FADT/FACP through the generic validated SDT lookup, decodes the PM timer descriptor, maps System Memory GAS only through the MMIO mapping API, and performs a bounded monotonic-read self-test before marking the reference usable.
- When BSP LINT0 is firmware-reserved for NMI, PIC ExtINT is withheld. If the FADT PM timer passed validation, the LAPIC remains available and its down-counter is calibrated against the independent 3,579,545 Hz PM timer. Otherwise APIC delivery is disabled and legacy PIC/PIT IRQ0 is restored with readback verification.
- The scheduler handoff masks PIC IRQ0, activates fixed LAPIC vector 0x40, verifies delivery and exactly-once EOI, and only then allows BSP firmware LINT NMI activation. RTC GSI testing runs after the clock handoff; per-vector LAPIC timer EOI accounting prevents scheduler ticks from being mistaken for RTC EOIs.
- Corrected LAPIC period arithmetic for unequal reference and target frequencies. The old expression happened to work only when both frequencies matched (the PIT diagnostic case); PM timer calibration now uses `elapsed_counts * reference_hz / (reference_ticks * target_hz)`. Host regressions cover the 3.579545 MHz to 100 Hz conversion.
- Added a test-only compile-time MADT LINT0-NMI injection. The normal kernel is built without this define; a second test kernel injects an all-processors LINT0 NMI record after the production MADT parser and exercises the reserved-LINT0 branch in QEMU with the real FADT PM timer.
- QEMU test script `scripts/test_lint0_nmi_pm_timer_qemu.sh` requires PM-timer calibration, fixed-vector scheduler activation, BSP LINT NMI activation, RTC GSI exactly-once EOI, and CPL3/IPC markers. It also fails if LINT0 ExtINT is configured in the reserved-NMI test boot.
- Exact tested code head: `ea47cd48bdc4a1e61ceb96649b85e84279fb800a`.
- Build/Boot workflow `49225000403`: SUCCESS — host tests, normal ISO QEMU, dedicated reserved-LINT0 PM-timer QEMU, and Native BIOS QEMU.
- Security Architecture workflow `49225000495`: SUCCESS.
- The PM-timer runtime branch is now software/QEMU validated. Physical hardware behavior and actual firmware-provided BSP LINT0 NMI tables still require hardware testing. AP INIT/SIPI startup, AP-local architecture setup, and SMP-safe scheduler/allocator/locking remain separate incomplete milestones.
