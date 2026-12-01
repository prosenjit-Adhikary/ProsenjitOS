# Local APIC and IOAPIC Implementation Design

Status: **Stage A1 implemented in PR #691; APIC MSR discovery and all hardware initialization remain unimplemented**. This document is based on the source audit at PR #689 head `ed3307812ecffa64112be890a75154656bd65ba2`, stacked on PR #688, #687 and #684. It must be re-audited against the final integration base before implementation.

## 1. Existing foundations to reuse

- ACPI MADT parser and bounded root-table discovery are introduced by PR #684; PR #687 connects the parser to the kernel boot path. These PRs are still unmerged.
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

### Required #GP-safe MSR access policy (source-audited)

- The current IDT assembly already installs the CPU-error-code ISR for vector 13 (#GP) and routes it through `isr_common` to `exception_dispatch`.
- The existing C exception path has one narrowly scoped recoverable page-fault mechanism for active user-copy operations. Other kernel exceptions, including #GP, are logged and halt the machine.
- Therefore the presence of an #GP gate is **not** evidence that an RDMSR fault can be recovered.
- Before any RDMSR/WRMSR helper is added, define a kernel-only, single-operation fault-fixup contract: an explicitly armed per-CPU (initially BSP-only) recovery record, exact faulting instruction range, fixup RIP, result/status destination, and guaranteed disarm on both success and fault.
- The #GP handler may redirect RIP only when the saved CS is kernel privilege, the recovery record is armed, and saved RIP lies within the exact expected instruction range. All other #GP cases must retain current fatal behavior.
- Avoid a global unprotected boolean or a broad "skip next #GP" flag: nested faults, interrupts, stale state, or unrelated faults could be misclassified.
- The initial implementation must run with interrupts disabled around the armed RDMSR sequence, use compiler barriers, and guarantee no sleeping/callback between arm and disarm. This is a BSP-only constraint until per-CPU storage and SMP synchronization exist.
- Host tests must exercise state-machine transitions (unarmed, wrong RIP, user CS, exact fault, success/disarm, stale record). A QEMU test must inject a controlled #GP at the exact guarded instruction and prove the kernel continues; merely testing the decoder is insufficient.
- If the kernel cannot provide a trustworthy fixup contract, do not execute RDMSR. Keep APIC capability reporting informational and preserve the PIC/PIT path.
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
5. Add/test LAPIC xAPIC read-only discovery and mapping.
6. Add/test LAPIC software-enable and spurious-vector handler.
7. Add/test IOAPIC read-only discovery and GSI range map.
8. Add/test masked redirection programming and readback.
9. Add vector allocator/handler/EOI path before enabling any route.
10. Add one controlled non-critical GSI test.
11. Only then design MSI/MSI-X programming and xHCI interrupt integration.

At every stage, failure must leave the legacy PIC/PIT boot path intact. If a dependency is missing, stop at that stage rather than adding a partial interrupt path.
