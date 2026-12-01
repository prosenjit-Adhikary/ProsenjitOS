# ACPICA Source Integration

## Pinned upstream

- Project: ACPICA (ACPI Component Architecture)
- Upstream: https://github.com/open-acpica/acpica
- Pinned commit: `dee9a9e3c7979750d377995e6d58ffcc30c0d55d`
- Upstream license reported by GitHub: BSD-3-Clause; the upstream repository also carries a GPL-2.0-only alternative license. For this integration, use only files explicitly covered by BSD-3-Clause and preserve their notices.
- Local path: `third_party/acpica` (Git submodule, pinned to the commit above).

## Existing ProsenjitOS state

The boot ABI already has bounded ACPI RSDP address/size fields. The boot-protocol parser validates RSDP structure/checksum and the memory manager reserves the supplied physical range. This is **not** an ACPI interpreter or a complete ACPI subsystem.

The current native BIOS stage-2 path explicitly does not advertise/copy ACPI data. The repository does not yet have an ACPICA OS Services Layer (OSL), ACPI namespace initialization, AML method execution, ACPI event/SCI handling, or ACPI-backed power-management integration.

## Integration sequence

1. Preserve and validate RSDP input from a bootloader; do not dereference an unvalidated physical address.
2. Add a ProsenjitOS ACPICA OSL for allocation, physical mapping, port/MMIO access, interrupt routing, locks, semaphores/events, timers, and logging. Every operation must respect the kernel's privilege and memory-map contracts.
3. Initialize the root pointer and table manager, validate table ranges/checksums, and expose a read-only table inventory first.
4. Add namespace loading and AML evaluation only after the OSL primitives are tested.
5. Add device enumeration/resource discovery and power/sleep/event support in separate, hardware-tested stages.
6. Keep unsupported methods and hardware operations fail-closed; never report ACPI power features as supported before platform validation.

## Scope of this PR

This PR pins the upstream BSD-3-Clause-capable ACPICA source as a Git submodule and enables recursive submodule checkout in the Build workflow. It does **not** yet compile ACPICA into the kernel or claim ACPI runtime support. The next implementation change is the minimal OSL + table-discovery path, followed by exact-head Build/QEMU and Security checks.

## License handling

Do not copy files covered only by GPL-2.0-only into the MIT-licensed ProsenjitOS tree. Before importing any individual upstream file, verify its file-level notice and use the BSD-3-Clause-covered version. Keep upstream copyright/license notices intact and record the pinned commit.
