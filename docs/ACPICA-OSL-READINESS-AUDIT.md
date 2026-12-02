# ACPICA OSL Readiness Audit

Status: **OSL adapter foundation implemented; exact-head Build/Boot, ISO QEMU, native BIOS QEMU and Security Architecture checks passed at `e4d27067930217707592179150a710a91b461e78`. ACPICA core remains inactive.** This document separates compiled adapter code from an initialized ACPICA runtime.

Audited source:
- ACPICA upstream pin: `dee9a9e3c7979750d377995e6d58ffcc30c0d55d`
- OSL contract: `source/include/acpiosxf.h`
- Upstream Unix OSL reference: `source/os_specific/service_layers/osunixxf.c` and `osunixmap.c` (reference only; not imported)
- ProsenjitOS ACPI discovery and mapping base: PR #697

## Current implementation

### Boot root pointer and mapping

- Native BIOS and Multiboot2 boot paths validate and copy the RSDP into a page-aligned kernel-owned buffer.
- `pros_acpi_get_boot_rsdp()` returns the kernel-owned copy's physical address and exact length after paging initialization.
- The shared `pros_acpi_map_phys()` callback admits that exact kernel-owned RSDP buffer as a trusted special case, so ACPICA's `AcpiOsGetRootPointer()` result can be mapped back to the kernel-owned bytes.
- Low physical table reads use the existing identity map and the validated boot memory map.
- High-memory firmware mapping uses a separate cacheable, read-only, NX window, distinct from device MMIO. The complete page-rounded span must be ACPI reclaimable/NVS: Boot Protocol v1 types 5/6 or Multiboot2 types 3/4. Generic reserved type 2 is excluded from WB aliases because it may include MMIO.
- The root-table parser and OSL adapter use explicit map/unmap lifetimes. High mappings are unmapped through the same returned virtual address and length. PR #698 separately adds bounded first-fit virtual-range reuse; it is a required dependency before ACPICA core performs repeated high-memory table map/unmap operations. This PR's boot self-test exercises the trusted kernel-owned RSDP mapping, not repeated high-memory table mappings.

### OSL functions implemented in the adapter

- `AcpiOsInitialize()` / `AcpiOsTerminate()`: minimal lifecycle entry points.
- `AcpiOsGetRootPointer()`: returns the validated kernel-owned RSDP physical address.
- `AcpiOsMapMemory()` / `AcpiOsUnmapMemory()`: reuse the bounded ProsenjitOS ACPI map/unmap callbacks.
- `AcpiOsAllocate()`, `AcpiOsAllocateZeroed()`, `AcpiOsFree()`: reuse `kmalloc()` / `kfree()`.
- `AcpiOsGetPhysicalAddress()`, `AcpiOsReadable()`, `AcpiOsWritable()`: use page-table translation and report actual PTE permissions. High-memory firmware aliases remain read-only/NX; the trusted kernel-owned RSDP copy resides in writable kernel data and is correctly reported writable.
- `AcpiOsGetTimer()`: monotonic millisecond clock converted to ACPICA 100-nanosecond units (coarse resolution).
- `AcpiOsPrintf()` / `AcpiOsVprintf()`: bounded formatter routed to kernel serial diagnostics.
- `AcpiOsReadPciConfiguration()`: read-only PCI config mechanism-1 adapter for segment zero and supported 8/16/32/64-bit widths.

A boot-time OSL contract self-test checks root-pointer mapping, physical translation, the writable permission of the trusted kernel-owned RSDP copy, allocator zeroing/free, monotonic timer ordering, and explicit rejection of unsupported port/memory/worker/PCI-segment operations. The separate paging self-tests verify that high-memory firmware aliases are read-only/NX.

### Deliberately unsupported

The adapter returns `AE_SUPPORT` or a null handle for services that do not yet have safe kernel contracts:

- Semaphore, mutex and cache creation/operations.
- Interrupt handler registration/removal and SCI delivery.
- Work-queue execution and worker draining.
- Port I/O, physical memory operation-region reads/writes, and PCI configuration writes.
- General AML sleep/stall behavior. `AcpiOsSleep()` currently busy-waits on the millisecond timer rather than blocking a thread, so it is not safe as a general scheduler sleep primitive (especially with interrupts disabled). `AcpiOsStall()` is a no-op because no calibrated sub-millisecond delay exists.
- Directory/debugger input services.

The ACPICA platform configuration defines `ACPI_SINGLE_THREADED`. This is an explicit initialization-stage constraint, not evidence of SMP-safe synchronization. Do not enable namespace initialization, AML execution, operation regions, SCI, or power management while these services remain unsupported.

## Primitive mapping and remaining gates

| ACPICA family | Current ProsenjitOS implementation | Remaining gate |
|---|---|---|
| Root pointer | Validated kernel-owned RSDP accessor and OSL adapter | Exact-head QEMU marker; then ACPICA core integration |
| Map/unmap RAM | Low identity reads plus high read-only/WB firmware window; full-span ACPI RAM admission | Exact-head tests; mapping quota/lifetime audit for ACPICA table inventory |
| Allocate/free | `kmalloc()`, `kfree()`, zeroed allocation | Failure/overflow tests and ACPICA cache implementation |
| Physical address | `paging_translate()` for mapped kernel addresses | Validate all ACPICA mapping cases |
| Time | `timer_uptime_ms()` converted to 100-ns units | Higher-resolution monotonic source; calibrated stall |
| Diagnostics | Bounded serial formatter | Format-specifier coverage against real ACPICA messages |
| PCI config | Read-only mechanism-1 adapter, segment zero | ECAM/segments and policy-approved writes |
| Spinlocks | Link stubs under single-threaded configuration | Real IRQ-save/SMP-safe lock contract |
| Semaphores/mutexes | Explicitly unsupported | Scheduler-aware wait queue, ownership, timeout, cancellation and teardown tests |
| Worker queue | Explicitly unsupported | Bounded execution, drain/cancel and completion tracking |
| SCI/interrupts | Explicitly unsupported | Generic IRQ registration, APIC/IOAPIC route, EOI and callback quiescence |
| Port/memory operation regions | Explicitly unsupported | Address/width/resource allowlist and safe MMIO mapping |

## ACPICA platform configuration and provenance

- The upstream ACPICA submodule remains pinned at `dee9a9e3c7979750d377995e6d58ffcc30c0d55d`.
- `patches/acpica/prosenjitos-platform.patch` adds a small ProsenjitOS freestanding platform selector to the pinned upstream `acenv.h`; it does not copy a foreign OS OSL.
- `scripts/prepare_acpica.sh` verifies the exact submodule commit and applies the patch idempotently. The build compiles the OSL adapter against the pinned ACPICA headers with `__PROSENJITOS__`.
- The pinned upstream headers and reference OSL files carry SPDX expression `BSD-3-Clause OR GPL-2.0-only`; select the BSD-3-Clause option for any future imported source, preserve notices, and exclude GPL-only files.
- The current build compiles and links the ProsenjitOS OSL adapter object only. It does **not** compile or link ACPICA core source files, call `AcpiInitializeSubsystem()`, load a namespace, or evaluate AML.

## Staged implementation sequence

1. [x] Complete exact-head build, Security Architecture, ISO QEMU and native BIOS QEMU validation for the adapter (head `e4d27067930217707592179150a710a91b461e78`; runs 46711706609 and 46711706644).
2. Implement a safe single-CPU/IRQ-save lock and scheduler-aware semaphore/wait-queue contract; add lost-wakeup, timeout, cancellation and teardown tests.
3. Implement bounded worker execution with drain/cancel semantics.
4. Compile a minimal BSD-3-Clause ACPICA core source manifest against the ProsenjitOS platform configuration; add a link-time OSL symbol-completeness check.
5. Add read-only ACPICA table inventory and cross-check it against the existing RSDT/XSDT/MADT parser.
6. Only after synchronization and mapping policy pass, consider namespace initialization and restricted AML.
7. Add SCI/APIC/IOAPIC and operation-region support only after interrupt routing, EOI, callback quiescence, and resource policy are proven.

## Acceptance gates

- Exact-head warnings-as-errors build with the pinned ACPICA header configuration.
- OSL self-test marker in both ISO and native BIOS QEMU logs.
- Security Architecture CI pass.
- Unsupported services must be tested to return `AE_SUPPORT` rather than silently succeeding.
- No AML, SCI, APIC, power-state, sleep, or physical-hardware support claim from OSL adapter tests alone.

Until the ACPICA core is compiled, initialized and tested against the complete supported OSL contract, ACPICA remains an inactive source dependency with a compiled adapter foundation—not an active ACPI runtime.
