# Local APIC and IOAPIC Implementation Design

Status: **The first x86-64 xAPIC milestone is implemented and exact-head QEMU/CI validated on PR #787.** The branch includes guarded IA32_APIC_BASE access, ACPI MADT discovery and parsing, LAPIC initialization with masked LVTs and dedicated error/spurious vectors, IOAPIC discovery/mask-all/readback, vector ownership and route lifecycle, a bounded RTC IRQ8/GSI delivery test, and exactly-once LAPIC EOI verification. Physical hardware validation is intentionally outstanding and cannot be performed in the current environment. x2APIC operation, AP startup/SMP scheduling, MSI/MSI-X, and xHCI interrupt enablement remain separate future milestones.



## 1. Existing foundations to reuse

- ACPI MADT parser and bounded root-table discovery are introduced by PR #684; PR #687 connects the parser to the kernel boot path. Firmware tables above the 1-GiB bootstrap identity map are now accessed through temporary read-only, WB, NX physical-RAM mappings; mappings are released after MADT parsing. Native BIOS boot also scans the EBDA first KiB and BIOS ROM window for a checksummed RSDP when the Boot Protocol does not supply one. Root/candidate physical pointers are byte addresses; the parser does not impose an unnecessary alignment requirement, but still validates table bounds, signatures, and checksums. These PRs are still unmerged.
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
5. Implemented on this branch: detect x2APIC mode and report it unsupported without changing mode bits. Only xAPIC mode proceeds.
6. Implemented on this branch: validate MADT topology and require the MADT LAPIC address to match IA32_APIC_BASE.
7. Implemented on this branch: if xAPIC global enable is clear, perform a narrowly #GP-recoverable WRMSR that sets only the enable bit, then read back and revalidate base, mode, enable, and BSP state.
8. Preserve the legacy PIC/PIT timer on all failures. The MADT PCAT-compatible flag remains a platform hint, not permission to disable PIC before APIC setup is complete.

## 4. Stage B — Local APIC mapping and safe minimal initialization

1. Use MADT's 64-bit Local APIC Address Override when present; otherwise use the validated MADT LAPIC address. Cross-check it against IA32_APIC_BASE. Any disagreement must be handled by an explicit policy and diagnostic; do not silently map one arbitrary address.
2. Implemented on this branch: map the page-aligned LAPIC physical region with the existing uncached MMIO mapper after xAPIC global enable and MADT/MSR address agreement are proven. Mapping failure retains PIC/PIT.
3. Implemented on this branch: read LAPIC ID and version registers only; reject reserved register bits, unsupported zero version, and a BSP APIC ID not present as an enabled xAPIC processor in the MADT. The mapping is retained for the next stage. No LAPIC register is written.
4. Implemented on this branch: require the error LVT to exist before initialization; touch CMCI only when the reported max-LVT index includes it.
5. Implemented on this branch: register dedicated 0x4F error and 0xFF spurious IDT gates before APIC enable; mask timer, thermal, performance, LINT0/LINT1, error, and optional CMCI LVTs; clear ESR; set TPR=0; enable the spurious vector in SVR last.
6. Implemented on this branch: provide bounded LAPIC EOI/ESR helpers with explicit register offsets and memory ordering. Spurious dispatch does not EOI; error and external vectors EOI exactly once.
7. Keep the PIC/PIT timer running. No IOAPIC route is automatically unmasked at boot.

## 5. Stage C — IOAPIC discovery and masked redirection programming

1. For each MADT IOAPIC entry, validate nonzero/aligned MMIO address, unique ID, GSI base, and non-overlapping GSI range.
2. Map each IOAPIC through the existing uncached MMIO mapper. Read IOAPIC version to determine the redirection-entry count; bound all register indices.
3. Implemented: require IF=0 for early hardware operations and serialize every IOREGSEL/IOWIN transaction with an acquire/release atomic lock. This protects selector/window integrity against cross-CPU interleaving; the higher-level vector/route registry remains BSP-only until AP startup and SMP lifecycle are implemented.
4. Implemented on this branch: use hardware redirection counts to reject overlapping GSI ranges and require every MADT ISO GSI to have exactly one owner. Enforce the 120-entry IOREGSEL index limit.
5. Implemented in the pure MADT resolver: decode ISO polarity/trigger fields and reject reserved values.
6. Implemented on this branch: mask every IOAPIC redirection entry and verify mask readback before enabling LAPIC software delivery.
7. Implemented on this branch: program a route masked-first, physical fixed delivery, validated vector/destination/electrical flags, then read back vector, polarity, trigger, destination, and mask state.
8. Keep all entries masked until a registered handler, vector allocation, destination CPU, and EOI path are available.
8. Preserve rollback: on any failure, leave affected routes masked, retain PIC/PIT operation, and release only mappings/resources acquired by the failed attempt.

## 6. Stage D — interrupt vector ownership and EOI

The canonical xAPIC namespace is defined once in `kernel/include/apic_vectors.h` and consumed by the kernel APIC API, allocator, hardware helpers, IDT setup, and host tests:

| Vector | Owner / purpose | Dynamic allocation |
|---|---|---|
| `0x40` | BSP LAPIC timer and scheduler-aware entry | Never |
| `0x41` | Fixed keyboard entry stub; no APIC keyboard route is enabled by this change | Never |
| `0x42–0x7E` except `0x4F` | Device/IOAPIC vectors | Yes, exactly 60 slots |
| `0x4F` | LAPIC error; dedicated stub, ESR clear, exactly one EOI | Never |
| `0x7F` | Fixed SMP IPI entry (reschedule/TLB/call-function demultiplexing); dedicated stub | Never |
| `0x80` | Syscall | Never |
| `0xFF` | LAPIC spurious; dedicated stub and no EOI | Never |

Exceptions `0x00–0x1F`, legacy PIC vectors `0x20–0x2F`, and all vectors outside the explicitly listed ranges remain reserved. The former `0x40–0xDF` dynamic namespace and `0xFE` error vector are removed.

1. One allocator/registry owns the dynamic range. The same `apic_vector_is_allocatable()` predicate controls allocation, IOAPIC masked-redirection construction, and route admission; invalid redirection requests clear the caller's output.
2. The IDT table has exactly the `0x40–0x7E` entries. Timer `0x40`, keyboard `0x41`, and error `0x4F` use explicit fixed stubs; the generic entry table does not extend through syscall `0x80` or the old `0xDF` boundary.
3. The BSP timer callback remains bound to fixed vector `0x40`. Timer calibration uses this local-LVT vector and cannot allocate a temporary device vector. The LAPIC timer LVT encoder accepts only `0x40`.
4. Common APIC dispatch handles error `0x4F` by reading/clearing ESR and issuing one EOI; spurious `0xFF` is counted and never EOIed. Other accepted vectors invoke their registered callback and receive exactly one EOI; unexpected vectors are counted and still acknowledged.
5. Fixed keyboard vector `0x41` has an IDT entry but remains reserved from device allocator/IOAPIC route admission until a keyboard-specific source/handler lifecycle is integrated. No keyboard or additional IOAPIC route is unmasked by this change.
6. Vector retirement is deliberately fail-closed. After a handler is registered, software route deactivation or a BSP-local ISR/IRR poll is not proof that all CPUs have drained the vector or that a remote handler is no longer executing. `pros_apic_vector_release()` therefore returns `EBUSY` and preserves owner + handler state. A retained slot is safer than recycling it to a different device. A hardware-backed source-mask plus cross-CPU ISR/IRR drain and handler-quiescence token remains a prerequisite for safe reuse.

7. The fixed SMP IPI entry at `0x7F` is outside the device allocation range and is never an IOAPIC/GSI destination. One reserved vector may multiplex a bounded set of per-CPU request bits (for example reschedule, TLB invalidation, and call-function); the handler must acknowledge only work published to that CPU and issue exactly one local LAPIC EOI. The vector's presence in the IDT is not permission to enable AP interrupts, publish AP online state, or schedule work. Those actions remain gated on per-CPU interrupt readiness, scheduler ownership, active-address-space tracking, and remote TLB acknowledgement.
7. Existing PIC IRQ EOI behavior remains unchanged for the PIT/ExtINT path.


## 7. Stage E — controlled GSI routing (implemented and QEMU validated)

1. Implemented: use RTC periodic IRQ8 as the controlled non-critical test source. Legacy timer IRQ0 remains on PIC/PIT.
2. Implemented: resolve ISA IRQ-to-GSI mappings using MADT ISO entries and their decoded electrical attributes; validate the complete ISO table before selecting a route.
3. Implemented: route to the validated BSP APIC ID using the xAPIC physical destination field.
4. Implemented: register the handler and vector first, program masked, verify readback, then unmask.
5. Implemented: disable the RTC source, mask the route, and poll the BSP's local ISR/IRR state with a bounded wait before restoring RTC/PIC state. This local poll is not cross-CPU quiescence. Because the handler remains registered, vector release intentionally returns `EBUSY`; the test retains the vector owner and handler rather than recycling it. Cross-CPU source quiescence is still required before future handler/vector retirement.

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
- IOAPIC version/index bounds (including 120-entry selector limit), GSI range overlap, IF policy, atomic selector/window serialization, ISO polarity/trigger decoding, masked redirection encoding, and readback/rollback.
- Vector reservation, duplicate allocation, handler-before-route/unmask, exactly-once EOI, and spurious-no-EOI behavior.
- Add a mockable MMIO backend or QEMU device-driven test for LAPIC LVT/SVR and IOAPIC redirection register transactions.

### QEMU
- Keep existing PIC/PIT timer and legacy boot tests passing.
- Add an APIC-capable machine profile and test both ACPI MADT and no-MADT fallback.
- Exact-head ISO QEMU and native BIOS QEMU boot logs verify MADT discovery, xAPIC base, LAPIC initialization, IOAPIC mask-all/readback, and the RTC IRQ8/GSI delivery test.
- The RTC test requires at least two periodic interrupts, matching handler-entry and LAPIC EOI counts, route masking, vector quiescence, and RTC state restoration.
- Native BIOS and Multiboot2 boot paths must both be exercised for changes to shared kernel entry or early memory setup.

### Hardware
- Physical hardware testing is a separate gate. QEMU success does not prove firmware routing, chipset IOAPIC behavior, MSI/MSI-X delivery, USB hotplug, or real pendrive operation.

## 10. Implementation order and stop conditions

1. Completed in PR #691: audited the integration candidate; no kernel CPUID/MSR helper or IA32_APIC_BASE handling existed. Reused the existing boot-captured CPUID.01H:EDX snapshot; no duplicate CPUID capture was added.
2. Completed in PR #691: added a pure, freestanding decoder for MSR/PAE/APIC capability bits, kernel boot diagnostics, host unit tests, and changed-path coverage. This is feature discovery only; it does not read or write any MSR.
3. Completed on this branch: implement a CPUID-gated IA32_APIC_BASE read with an exact-instruction #GP fixup; decode reserved bits and compare the firmware LAPIC base against the MSR value.
4. Completed on this branch: add/test LAPIC ID/version decoding and perform a read-only LAPIC MMIO probe through the existing uncached mapper, validating the BSP ID against MADT.
5. Completed on this branch: probe IOAPIC IDs/versions, derive hardware redirection counts, validate non-overlapping GSI ranges and exact ISO ownership, and roll back acquired mappings on failure. No redirection entry is modified.
6. Implemented on this branch: guarded xAPIC global enable, LAPIC LVT masking/SVR enable, and dedicated error/spurious IDT handling.
7. Implemented on this branch: IOAPIC mask-all, masked route programming/readback, live vector handlers, GSI/ISA route lifecycle, and EOI dispatch.
8. Completed on this branch: controlled RTC IRQ8/GSI interrupt delivery and exactly-once EOI round-trip on both ISO and native BIOS QEMU boot paths.
9. Physical hardware validation remains a separate release gate. It is not a software implementation blocker and must not be reported as passed.
10. x2APIC, AP startup/SMP scheduling, MSI/MSI-X programming, and xHCI interrupt integration require separate designs and validation; they are not part of this first xAPIC milestone.

At every stage, failure must leave the legacy PIC/PIT boot path intact. If a dependency is missing, stop at that stage rather than adding a partial interrupt path.
