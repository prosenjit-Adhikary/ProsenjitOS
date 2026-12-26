# Local APIC and IOAPIC Implementation Design

Status: **Stage A1 implemented in PR #691; APIC MSR discovery and all hardware initialization remain unimplemented**. This document retains the original APIC design audit at PR #689 head `6a0541acda6a94baf3ffe8544c0f6804bff7ac3c`; its ACPI dependency references are updated to PR #831 (bounded discovery/parser) and PR #687 (kernel-path MADT parse). PR #691 adds only the Stage A1 CPU-feature snapshot decoder; APIC MSR access and hardware initialization remain future stages.

## 1. Existing foundations to reuse

- ACPI RSDP/root-table/MADT discovery is provided by PR #831; PR #687 connects the validated MADT parser to the kernel boot path. Both remain outside main until the dependency stack is integrated.
- `struct pros_acpi_madt_info` already carries LAPIC physical address, CPU/APIC IDs, IOAPIC physical addresses/GSI bases, and interrupt-source overrides.
- `paging_map_mmio_region()` / `paging_unmap_mmio_region()` already provide uncached high-half MMIO mapping. Do not create a second MMIO mapper.
- IDT setup, PIT timer ISR, PIC remap/mask policy, and master PIC EOI already exist. Keep the PIC/PIT path operational during APIC bring-up.
- `pci_find_capability()` and `pci_get_interrupt_capabilities()` already provide bounded read-only MSI/MSI-X capability discovery. Do not duplicate capability parsing.
- Existing PCI BAR mapping is available for later MSI-X table mapping, but BAR bounds, table size, alignment, and device interrupt programming still require validation.

## 2. Explicit non-goals for the first APIC milestone

- No AP startup, SMP scheduling, or secondary CPU enablement.
- No x2APIC mode in the first milestone.
- No PIC disable/remap removal and no PIT timer migration.
- No MSI/MSI-X enablement and no xHCI interrupt enablement.
- No IRQ unmasking until vector ownership, handler registration, EOI, masking, and rollback are implemented and tested.
- No physical-hardware success claim based only on host tests or QEMU.

## 3. Stage A — CPU capability and APIC base discovery

1. Completed in PR #691: reuse the CPUID.01H:EDX value already captured by boot/entry.asm and passed to kernel_main. No second CPUID instruction or alternate feature source is introduced.
2. Completed in PR #691: decode MSR, PAE, and APIC feature bits through kernel/cpu_features.c; host tests cover each bit independently, combined bits, zero bits, and null output. Kernel boot logs the snapshot. Missing APIC support is informational and does not stop legacy PIC/PIT boot.
3. Pending: check MSR support before reading IA32_APIC_BASE (MSR 0x1B). Do not execute RDMSR until a fault-safe policy is defined; unsupported hardware must remain a recoverable unavailable status.
4. Pending: read the APIC base and enable bit. Validate the physical base against the CPU physical-address width and the kernel's configured physical limit.
5. Pending: first hardware milestone supports xAPIC MMIO mode only. Detect x2APIC mode and return an explicit unsupported status without writing mode-changing MSR bits.
6. Pending: if MADT reports the PCAT-compatible flag, preserve the legacy PIC path. The flag is a platform hint, not permission to disable PIC before APIC setup is complete.

## 4. Stage B — Local APIC mapping and safe minimal initialization

1. Use MADT's 64-bit Local APIC Address Override when present; otherwise use the validated MADT LAPIC address. Cross-check it against IA32_APIC_BASE. Any disagreement must be handled by an explicit policy and diagnostic; do not silently map one arbitrary address.
2. Map the page-aligned LAPIC physical region with the existing uncached MMIO mapper. Validate overflow, alignment, physical width, mapping result, and required register offsets.
3. Read the LAPIC ID and version registers before writes. Validate the version and maximum-LVT information before accessing optional LVT registers.
4. Program a reserved spurious-interrupt vector only after an IDT gate and handler are registered. Set the software-enable bit only after this prerequisite is true.
5. Add a bounded register access layer with documented register offsets, read/write semantics, reserved-bit masks, and compiler/memory ordering. Never perform arbitrary read-modify-write on registers with write-one-to-clear or reserved fields.
6. Keep the PIC/PIT timer running. No IOAPIC route is unmasked in Stage B.

## 5. Stage C — IOAPIC discovery and masked redirection programming

1. For each MADT IOAPIC entry, validate nonzero/aligned MMIO address, unique ID, GSI base, and non-overlapping GSI range.
2. Map each IOAPIC through the existing uncached MMIO mapper. Read IOAPIC version to determine the redirection-entry count; bound all register indices.
3. Serialize selector/window register access. The IOREGSEL/IOWIN pair is shared state and must not be accessed concurrently without a lock or an interrupt-safe serialization policy.
4. Build an explicit GSI ownership map. Reject ambiguous overlapping ranges and reject an ISO whose GSI is not covered by exactly one IOAPIC.
5. Decode MADT ISO polarity and trigger fields according to ACPI-defined encodings. Reject reserved encodings; do not assume all IRQs are active-high/edge.
6. Program a redirection entry masked first. Validate vector, delivery mode, destination APIC ID, polarity, trigger mode, and reserved bits. Read back and verify the masked entry before any later unmask.
7. Keep all entries masked until a registered handler, vector allocation, destination CPU, and EOI path are available.
8. Preserve rollback: on any failure, leave affected routes masked, retain PIC/PIT operation, and release only mappings/resources acquired by the failed attempt.

## 6. Stage D — interrupt vector ownership and EOI

1. Audit all IDT vectors and exception/syscall reservations before selecting an APIC vector range. Do not hard-code a range until the complete IDT layout and future ABI reservations are documented.
2. Introduce one allocator/registry for external interrupt vectors. Allocation must reject reserved vectors and duplicate ownership.
3. Require handler registration before route activation. The dispatcher must validate the vector and use the established interrupt-frame ABI.
4. Implement LAPIC EOI in the common APIC interrupt exit path. Ensure exactly one EOI for each accepted APIC interrupt; do not send PIC EOI for APIC-delivered interrupts.
5. Spurious interrupts must follow the APIC-defined no-EOI rule. Error and spurious vectors need dedicated handlers and tests.
6. Keep PIC IRQ EOI behavior unchanged for the existing PIT path.

## 7. Stage E — controlled GSI routing

1. Start with one explicitly selected, non-critical test GSI. Do not route legacy timer IRQ0 away from PIC in the initial test.
2. Resolve ISA IRQ-to-GSI mappings using MADT ISO entries and their decoded electrical attributes.
3. Route to the BSP APIC ID only after APIC ID and IOAPIC destination-field width are validated.
4. Program masked, read back, then unmask only after the handler and EOI path are ready.
5. Provide disable/mask and rollback operations. Device removal must mask its route before releasing handler/vector ownership.

## 8. Stage F — later MSI/MSI-X and xHCI work

- Reuse existing PCI MSI/MSI-X capability metadata. Add only programming code after APIC vector/EOI and device lifecycle APIs are stable.
- MSI must validate supported vector count, 32/64-bit message format, address/data constraints, and masking capability before changing config space.
- MSI-X must validate BIR, BAR extent, table/PBA offsets, table size, alignment, and mapping lifetime. Keep Function Mask set while entries are initialized; read back before enabling.
- Keep INTx disabled only after the replacement interrupt mechanism is verified. Preserve a rollback path.
- xHCI event-ring interrupt delivery must defer work to the existing/approved worker context; do not perform heavy event processing in a hard IRQ handler.

## 9. Verification gates

### Host/unit tests
- CPUID maximum-leaf and feature-bit cases.
- MSR unsupported, x2APIC active, invalid base, and physical-width overflow cases.
- LAPIC register access bounds and reserved-bit handling.
- IOAPIC version bounds, GSI range overlap, selector/window serialization, ISO polarity/trigger decoding, masked programming/readback, and rollback.
- Vector reservation, duplicate allocation, handler-before-unmask, exactly-once EOI, and spurious-no-EOI behavior.

### QEMU
- Keep existing PIC/PIT timer and legacy boot tests passing.
- Add an APIC-capable machine profile and test both ACPI MADT and no-MADT fallback.
- Verify LAPIC software enable and IOAPIC masked-route programming before testing any real interrupt delivery.
- Only later test a dedicated non-critical GSI and APIC EOI.
- Native BIOS and Multiboot2 boot paths must both be exercised for changes to shared kernel entry or early memory setup.

### Hardware
- Physical hardware testing is a separate gate. QEMU success does not prove firmware routing, chipset IOAPIC behavior, MSI/MSI-X delivery, USB hotplug, or real pendrive operation.

## 10. Implementation order and stop conditions

1. Completed in PR #691: audited the integration candidate; no kernel CPUID/MSR helper or IA32_APIC_BASE handling existed. Reused the existing boot-captured CPUID.01H:EDX snapshot; no duplicate CPUID capture was added.
2. Completed in PR #691: added a pure, freestanding decoder for MSR/PAE/APIC capability bits, kernel boot diagnostics, host unit tests, and changed-path coverage. This is feature discovery only; it does not read or write any MSR.
3. Next: design a safe IA32_APIC_BASE read policy. MSR capability bit is a prerequisite, but a recoverable #GP/fault policy and privilege context must be settled before RDMSR is attempted.
4. Add/test LAPIC xAPIC read-only discovery and mapping.
4. Add/test LAPIC software-enable and spurious-vector handler.
5. Add/test IOAPIC read-only discovery and GSI range map.
6. Add/test masked redirection programming and readback.
7. Add vector allocator/handler/EOI path before enabling any route.
8. Add one controlled non-critical GSI test.
9. Only then design MSI/MSI-X programming and xHCI interrupt integration.

At every stage, failure must leave the legacy PIC/PIT boot path intact. If a dependency is missing, stop at that stage rather than adding a partial interrupt path.


## 11. 2026-12-26 — LAPIC scheduler-timer policy foundation

The current-main CPL3 timer-preemption path is validated on the BSP through the legacy PIC/PIT IRQ0 path (PR #888). The LAPIC scheduler timer remains a separate, disabled delivery path.

This increment adds hardware-independent policy helpers only:

- The scheduler timer uses the fixed reserved vector `0x40`; it is not available to the IOAPIC/GSI allocator.
- `pros_apic_encode_lapic_timer_lvt()` builds the fixed-vector LVT value and validates the periodic/mask booleans.
- `pros_apic_calculate_lapic_timer_count()` uses bounded reference/target frequencies, 64-bit intermediate arithmetic, nearest-integer rounding, and rejects zero or out-of-range counts without modifying the caller's output on failure.
- Host regression tests cover periodic/masked encoding, invalid booleans, normal calibration, rounding, zero inputs, frequency bounds, and UINT32 overflow.

**No LAPIC timer delivery is enabled by this increment.** The current hardware initializer deliberately keeps SVR software delivery disabled and the timer LVT masked; the current APIC-base write gate remains fail-closed. This is intentional because the current-main IDT still lacks the dedicated scheduler-aware LAPIC timer entry and common APIC dispatcher/EOI contract.

Next required integration steps, in order:

1. Add the dedicated fixed-vector `0x40` IDT entry and assembly frame path, reusing the already-tested typed scheduler ABI and GS/SWAPGS rules.
2. Add a bounded APIC dispatcher with exactly-once LAPIC EOI for accepted non-spurious vectors and no EOI for spurious delivery. Do not call PIC EOI from the LAPIC timer path.
3. Add read-only LAPIC MMIO discovery/mapping and calibration reference selection. Preserve PIT/PM-timer operation until the LAPIC timer has been calibrated and proven.
4. Add a masked timer-LVT setup/readback operation, then a fail-closed activation/handoff protocol. Keep the PIC/PIT fallback available until a real QEMU timer-preemption test proves LAPIC delivery and scheduler handoff.
5. Test ISO QEMU and Native BIOS QEMU, including no-APIC fallback, and assert exactly-once LAPIC EOI plus at least two real CPL3 USER-to-USER handoffs under the LAPIC timer.

Do not copy the old #866 ISR or enable SVR delivery as a standalone change. That branch is based on a substantially divergent scheduler/CPU architecture; only its pure helper algorithms were selectively re-derived here.


## 12. 2026-12-26 — Dedicated APIC entry and EOI dispatch foundation

The BSP APIC IDT/dispatch plumbing is now implemented as a disabled foundation:

- IDT vectors `0x40` (fixed LAPIC scheduler timer), `0xFE` (LAPIC error), and `0xFF` (spurious) have dedicated entries.
- The timer ISR builds the same synthetic vector/error + saved-GPR + IRET frame contract as the PIC timer path, establishes kernel GS for CPL3-origin interrupts, and passes the saved privilege level to the typed scheduler ABI.
- The timer ISR calls the APIC dispatcher before asking the scheduler to preempt. It never sends PIC EOI.
- The dispatcher invokes the existing timer callback with the saved-GPR frame, then owns exactly one LAPIC EOI for accepted non-spurious vectors.
- The error vector reads/clears ESR and sends one EOI. The spurious vector increments its counter and sends no EOI. Unexpected valid external vectors are counted and retired with one EOI; non-APIC/system vectors are rejected without EOI.
- The kernel binding entry requires IF=0, an aligned LAPIC MMIO pointer, a BSP-only runtime online count of one, no AP in STARTING/ONLINE/STOPPING, all three IDT gates present, SVR software delivery disabled, and timer/error LVTs masked. Before a controller is bound, spurious delivery safely returns without EOI while any other APIC delivery fail-stops rather than returning with an unretired in-service vector.
- The dispatcher rejects the reserved syscall vector `0x80`; it never treats a syscall IDT gate as an APIC device interrupt.
- Host tests use a fake LAPIC register page to verify timer callback frame offset, error ESR clearing, exactly-once EOI, spurious no-EOI, and rejection of system vectors.

**Still disabled:** no current boot path calls the binding entry; no LAPIC MMIO mapping, IA32_APIC_BASE write, SVR software enable, timer LVT unmask, or APIC timer calibration/handoff is performed. APs remain offline. The existing PIC/PIT remains the only active scheduler timer.

Next: add the read-only BSP LAPIC MMIO mapping and APIC-base admission proof, then implement calibration against a stable PM-timer/PIT reference. Only after readback and masked-state verification may a later change bind the dispatcher, unmask the timer, and perform a tested PIT-to-LAPIC break-before-make handoff.


## 13. 2026-12-26 — BSP LAPIC discovery and masked admission

The kernel now performs a bounded BSP-only LAPIC probe after paging, validated ACPI/MADT discovery, IDT installation and BSP CPU-local bootstrap:

1. Read IA32_APIC_BASE through the existing exact-site #GP-contained RDMSR helper; no MSR write is attempted.
2. Decode the base against the boot CPU's CPUID-derived MAXPHYADDR. Require globally enabled xAPIC mode and the BSP bit; reject disabled APIC, x2APIC mode and non-BSP state.
3. Validate MADT LAPIC/IOAPIC address ranges and require the MSR physical base to match the MADT LAPIC address.
4. Reject any overlap between the 4-KiB LAPIC MMIO page and the validated usable/ACPI-reclaim/ACPI-NVS memory union. This check catches partial overlaps, malformed maps and arithmetic overflow.
5. Map the page through the existing UC/NX MMIO mapper, read LAPIC ID/version, and require the hardware APIC ID to match CPUID's BSP xAPIC ID.
6. While IF=0, call the existing LAPIC initializer to clear SVR.SW_ENABLE, mask all supported local LVT sources, clear stale ESR, and program the reserved error/spurious vectors.
7. Bind the already-installed BSP APIC dispatcher only after it verifies the sole-BSP runtime state, IDT gates and masked SVR/LVT readback.

If any admission or readback step fails, the mapping is released and the kernel logs the reason while retaining the PIC/PIT fallback. On success, the UC/NX mapping is retained by the dispatcher.

**Still disabled:** this stage does not write IA32_APIC_BASE, enable SVR software delivery, unmask the LAPIC timer, program an initial count, calibrate the timer, or hand scheduler timekeeping away from PIT/PIC. APs remain offline. The active scheduler clock is unchanged.


**Current QEMU fixture limitation:** the standard SeaBIOS ISO fixture exposes an RSDP whose RSDT is in generic E820-reserved memory, which the existing ACPI provenance policy correctly rejects; the Native BIOS fixture currently supplies no boot RSDP; and the explicit no-APIC fixture clears CPUID.APIC. Therefore these QEMU runs are expected to exercise and assert the fail-closed PIC/PIT fallback, not successful LAPIC mapping/binding. Host tests cover the base-MSR decoder, MADT topology, LAPIC ID/version decoder, and RAM-disjoint MMIO admission. A positive hardware-path test still requires a trusted ACPI fixture with the MADT in admitted ACPI memory; do not weaken the reserved-memory policy to manufacture one.
