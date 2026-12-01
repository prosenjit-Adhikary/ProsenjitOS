# ACPICA OSL Readiness Audit

Status: source audit and implementation gate only. This document does not claim that ACPICA is compiled, initialized, or usable at runtime.

Audited source:
- ProsenjitOS ACPICA-intake base: `405f85410dc1170fc13b622166253eb4047cd65c`
- ACPICA upstream pin: `dee9a9e3c7979750d377995e6d58ffcc30c0d55d`
- ACPICA OSL contract: `source/include/acpiosxf.h`
- Upstream Unix OSL reference: `source/os_specific/service_layers/osunixxf.c` and `osunixmap.c`

## Findings that change the implementation plan

1. **The kernel-owned RSDP accessor now exists; the ACPICA adapter does not.** `boot_v1_view` remains local to `kernel_main()`, but the validated RSDP is copied into a page-aligned kernel-owned buffer and `pros_acpi_get_boot_rsdp()` publishes its translated physical address and exact length after `paging_init()`. The accessor revalidates the copy, clears outputs on error, and bounds the range to the early physical window. `AcpiOsGetRootPointer()` still needs an ACPICA OSL adapter and exact-head validation.
2. **The current RAM mapping boundary is not a general ACPI mapper.** Bootstrap identity mapping covers the existing first 1-GiB window. `paging_map_mmio_region()` deliberately applies device MMIO cache attributes and must not be reused for ordinary ACPI table RAM. Within the current window, the ACPI reader checks every requested interval against the validated Boot Protocol v1 map or bounded Multiboot2 type-6 map parser. Native v1 reads require explicit type-2 reserved coverage; bad-RAM (type 3), unavailable (type 4), usable and unknown v1 types are rejected. Multiboot2 reads admit only types 2/3/4 (reserved/ACPI reclaimable/ACPI NVS), rejecting available, bad-RAM, unknown, gapped, malformed/overlapping, or overflowing descriptors. ACPI tables above the current identity window still require a separate bounded cacheable firmware-RAM mapping API with MAXPHYADDR checks, reserved-range validation, rollback, and explicit unmap/lifetime rules.
3. **Heap and timer primitives exist, but scheduler services are incomplete.** `kmalloc()`/`kfree()` and monotonic `timer_uptime_ms()` are available. `thread_current()`, `thread_block()`, and `thread_wake()` exist, but the repository explicitly lacks a general scheduler-aware mutex/wait-queue contract. Do not implement ACPICA semaphores/mutexes by naively wrapping those calls; lost wakeups and teardown races are not proven safe.
4. **Interrupt delivery is not ready for ACPI SCI.** Existing PIC/PIT handling is a legacy timer path. There is no complete generic IRQ registration/removal contract for ACPICA SCI and no validated APIC/IOAPIC route/EOI path. `AcpiOsInstallInterruptHandler()` and removal must remain unsupported until that path exists and can quiesce in-flight callbacks.
5. **Port I/O is not a safe unrestricted OSL primitive.** Existing port accessors are private to subsystems such as PCI/PIC. ACPICA AML may request operation-region I/O; the OSL must apply an explicit allowlist/resource policy and reject unsupported widths/ranges. Do not expose unrestricted port I/O merely by adding inline `in`/`out` instructions.
6. **PCI configuration primitives exist.** The kernel exposes serialized `pci_config_read32()` and `pci_config_write32()`. An ACPICA adapter can be added for supported widths and validated BDF/register ranges, without duplicating PCI mechanism #1. Unsupported widths and malformed IDs must fail closed.
7. **ACPICA has a broader OSL contract than table mapping alone.** The pinned `acpiosxf.h` declares allocation, mapping, physical translation, spinlocks, semaphores, mutexes, interrupt registration, work execution/draining, sleep/stall, port and memory access, PCI configuration, timer, signaling, and diagnostics. A few stubs are not a complete OSL.

## OSL primitive mapping

| ACPICA interface family | Existing ProsenjitOS primitive | Decision |
|---|---|---|
| Allocate/free | `kmalloc()`, `kfree()` | Reuse; add overflow/zero-size and allocation-failure tests in adapter |
| Root pointer | Validated Boot Protocol v1 RSDP fields | Blocked until kernel-owned immutable root state/accessor exists |
| Map/unmap RAM | First 1-GiB bootstrap identity map plus boot-map interval admission | Native v1: full interval must be type-2 reserved; Multiboot2: full interval must be type 2/3/4; separate API required above 1 GiB |
| MMIO map | `paging_map_mmio_region()` | Not interchangeable with cacheable ACPI RAM mapping |
| Physical address | `paging_query_physical_checked()` | Reuse only for known kernel mappings; validate output and page offsets |
| Time | `timer_uptime_ms()` | Reuse for monotonic timer; microsecond stall needs a calibrated/bounded implementation |
| PCI config | `pci_config_read32()`, `pci_config_write32()` | Adapt supported widths; retain existing serialization |
| Spinlock | Existing per-subsystem IRQ-save/atomic patterns | No exported common CPU IRQ-save API; define a reviewed single-CPU OSL lock contract, preserve prior IF, and test re-entry |
| Semaphore/mutex | Thread block/wake APIs | Blocked pending a scheduler-aware wait-queue/ownership contract |
| Work queue | Kernel threads/scheduler | Blocked pending a bounded worker queue, completion tracking, and drain/cancel semantics |
| SCI IRQ | PIC/PIT only; APIC route not implemented | Unsupported until IRQ registration, APIC route and teardown are proven |
| Port/memory operation regions | Private port helpers and physical mappings | Fail closed until address/width/resource policy and safe mapping exist |
| Logging | serial diagnostics / structured `pros_log_emit()` | Reuse a non-recursive bounded logging adapter; never call logging while holding ACPICA locks if it can re-enter |

## Required staged implementation

### Stage A — boot-root handoff contract
- Consume only a validated RSDP from the boot handoff.
- Reuse the existing validated kernel-owned RSDP copy and `pros_acpi_get_boot_rsdp()` physical accessor; keep the copy immutable after boot capture.
- Validate revision, length, both checksums, physical interval, CPU MAXPHYADDR, and the currently mapped/reserved memory boundary.
- Host tests: null/zero address, truncated object, invalid legacy checksum, invalid extended checksum, oversized length, overflow, above-limit address, and mutation of the caller's original buffer after copy.

### Stage B — bounded read-only table access
- Implement an ACPI firmware-RAM mapping API distinct from device MMIO mapping.
- Accept only table intervals fully inside the existing identity-mapped window and covered by type-2 reserved Boot Protocol v1 entries (native) or Multiboot2 type-2/3/4 entries; reject bad, unavailable, usable, unknown, missing/invalid-map and unsupported high physical ranges rather than mapping them with device cache attributes.
- Validate every SDT signature, length, checksum, and nested physical interval before retaining a pointer.
- Expose a read-only inventory of RSDP, XSDT/RSDT, and validated SDTs. Do not evaluate AML or touch hardware operation regions in this stage.

### Stage C — minimal ACPICA OSL build
- Compile only the BSD-3-Clause-selected upstream source set required by the chosen ACPICA initialization/table APIs; keep the upstream submodule pinned and retain upstream notices.
- Add the ProsenjitOS OSL adapter and a compile-time list of required/unsupported OSL entry points. Link must fail if a required symbol is missing.
- Do not import the Unix/POSIX OSL implementation: it depends on host OS services and is reference material only.
- Do not claim namespace/AML support until semaphore/mutex/work-queue semantics are implemented and tested.

### Stage D — synchronization, events and AML
- Implement a scheduler-aware semaphore/mutex contract with atomic waiter registration/block/wakeup, cancellation, destruction, lock ordering, and deterministic lost-wakeup tests.
- Implement bounded worker execution and drain/cancel semantics.
- Implement generic interrupt registration/removal only after the APIC/IOAPIC route and callback-quiescence path has passed exact-head QEMU tests.
- Add AML and operation-region access only behind explicit address/resource policy.

## License/provenance audit

The pinned upstream `acpiosxf.h`, `osunixxf.c`, `osunixmap.c`, and `acenv.h` carry SPDX expression `BSD-3-Clause OR GPL-2.0-only`; the upstream tree also contains a dedicated `LICENSE.BSD-3-Clause`. For imported files, explicitly select the BSD-3-Clause option, preserve each file's copyright/SPDX notice, record the upstream commit, and exclude GPL-only files. The Unix OSL files are inspected as interface references, not proposed for direct inclusion.

## Acceptance gates

- Exact-head warnings-as-errors build with the selected ACPICA source manifest.
- OSL symbol-completeness check against the selected ACPICA configuration.
- Host tests for RSDP copy/validation, mapping bounds/cache policy, allocator failure, lock IF preservation, unsupported OSL calls, and malformed table lengths/checksums.
- QEMU ISO and native BIOS tests must report the same validated table inventory.
- No AML, SCI, APIC, power-state, sleep, or physical-hardware support claim from table-inventory tests alone.

Until these gates pass, ACPICA remains a pinned source dependency plus a design/audit milestone, not an active runtime subsystem.
