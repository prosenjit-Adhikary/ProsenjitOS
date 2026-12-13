# Local APIC and IOAPIC Implementation Design

Status: **Stage A1/A2, read-only LAPIC/IOAPIC discovery, and the pure APIC vector ownership registry are implemented on PR #787's feature branch. APIC software enable, masked IOAPIC redirection programming, live IDT/vector wiring, EOI delivery, and controlled IRQ routing remain pending.** Re-audit this design against the final integration base before merge.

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
3. Implemented on this branch: gate the read on CPUID MSR and APIC bits, then use a single-purpose x86-64 RDMSR helper. Its #GP recovery is restricted to the exact RDMSR instruction RIP; unrelated #GP exceptions retain the fatal exception path.
4. Implemented on this branch: decode IA32_APIC_BASE without changing it; reject reserved bits, invalid alignment, and physical-width overflow. An inaccessible MSR returns a recoverable unavailable result.
5. Implemented on this branch: detect x2APIC mode and report it unsupported without writing mode-changing MSR bits. Only xAPIC mode proceeds to address consistency checks.
6. Implemented on this branch: validate the MADT LAPIC/IOAPIC topology and require the MADT LAPIC address to match IA32_APIC_BASE before marking xAPIC discovery eligible. If the APIC global-enable bit is clear, do not enable it in this stage; retain PIC/PIT.
7. Preserve the legacy PIC path on all failures. The MADT PCAT-compatible flag remains a platform hint, not permission to disable PIC before APIC setup is complete.

## 4. Stage B — Local APIC mapping and safe minimal initialization

1. Use MADT's 64-bit Local APIC Address Override when present; otherwise use the validated MADT LAPIC address. Cross-check it against IA32_APIC_BASE. Any disagreement must be handled by an explicit policy and diagnostic; do not silently map one arbitrary address.
2. Implemented on this branch: map the page-aligned LAPIC physical region with the existing uncached MMIO mapper after xAPIC global enable and MADT/MSR address agreement are proven. Mapping failure retains PIC/PIT.
3. Implemented on this branch: read LAPIC ID and version registers only; reject reserved register bits, unsupported zero version, and a BSP APIC ID not present as an enabled xAPIC processor in the MADT. The mapping is retained for the next stage. No LAPIC register is written.
4. Pending: validate version/max-LVT semantics before accessing optional LVT registers.
5. Pending: program a reserved spurious-interrupt vector only after an IDT gate and handler are registered. Set the software-enable bit only after this prerequisite is true.
6. Add a bounded register access layer with documented register offsets, read/write semantics, reserved-bit masks, and compiler/memory ordering. Never perform arbitrary read-modify-write on registers with write-one-to-clear or reserved fields.
6. Keep the PIC/PIT timer running. No IOAPIC route is unmasked in Stage B.

## 5. Stage C — IOAPIC discovery and masked redirection programming

1. For each MADT IOAPIC entry, validate nonzero/aligned MMIO address, unique ID, GSI base, and non-overlapping GSI range.
2. Map each IOAPIC through the existing uncached MMIO mapper. Read IOAPIC version to determine the redirection-entry count; bound all register indices.
3. Implemented for the early-boot probe only: require IF=0 and no AP startup before touching the shared selector/window pair. A runtime lock is still required before concurrent access is introduced.
4. Implemented on this branch: use the hardware-reported redirection counts to reject overlapping GSI ranges and require each MADT ISO GSI to be covered by exactly one IOAPIC.
5. Implemented in the pure MADT resolver: decode ISO polarity and trigger fields according to ACPI-defined encodings and reject reserved values.
6. Pending: program a redirection entry masked first. Validate vector, delivery mode, destination APIC ID, polarity, trigger mode, and reserved bits. Read back and verify the masked entry before any later unmask.
7. Keep all entries masked until a registered handler, vector allocation, destination CPU, and EOI path are available.
8. Preserve rollback: on any failure, leave affected routes masked, retain PIC/PIT operation, and release only mappings/resources acquired by the failed attempt.

## 6. Stage D — interrupt vector ownership and EOI

1. Implemented on this branch: audit the current IDT layout (exceptions 0–31, PIC vectors 0x20–0x2F, syscall 0x80) and reserve those plus 0xE0–0xFF for kernel/APIC system vectors. External allocation is limited to 0x40–0xDF excluding 0x80.
2. Implemented on this branch: add a single vector owner registry with allocate, handler-registration, activate, deactivate, and release transitions. Duplicate ownership and reserved vectors are rejected; release is blocked while a route is active.
3. Implemented as a registry invariant: route activation is rejected until the owner confirms that its IDT handler has been registered. Wiring the registry to live IDT gates and IOAPIC route programming remains pending. The dispatcher must validate the vector and use the established interrupt-frame ABI.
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
3. Completed on this branch: implement a CPUID-gated IA32_APIC_BASE read with an exact-instruction #GP fixup; decode reserved bits and compare the firmware LAPIC base against the MSR value.
4. Completed on this branch: add/test LAPIC ID/version decoding and perform a read-only LAPIC MMIO probe through the existing uncached mapper, validating the BSP ID against MADT.
5. Completed on this branch: probe IOAPIC IDs/versions, derive hardware redirection counts, validate non-overlapping GSI ranges and exact ISO ownership, and roll back acquired mappings on failure. No redirection entry is modified.
6. Next: add/test LAPIC software-enable and spurious-vector handler.
5. Add/test IOAPIC read-only discovery and GSI range map.
6. Add/test masked redirection programming and readback.
7. Add vector allocator/handler/EOI path before enabling any route.
8. Add one controlled non-critical GSI test.
9. Only then design MSI/MSI-X programming and xHCI interrupt integration.

At every stage, failure must leave the legacy PIC/PIT boot path intact. If a dependency is missing, stop at that stage rather than adding a partial interrupt path.
