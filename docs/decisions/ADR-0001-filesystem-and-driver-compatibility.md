# ADR-0001: User-space VFS/ProsenjitFS and UMDF-first driver compatibility

- **Status:** Accepted target decision; implementation migration pending
- **Date:** 2026-12-01
- **Scope:** Architecture ownership and compatibility priority
- **Canonical references:** `docs/ARCHITECTURE.md`, `docs/MASTER-PLAN.md`, `docs/TECHNICAL-SPECIFICATION.md`

## Context

ProsenjitOS is designed as one native operating system with a microkernel-oriented architecture and restartable user-space services. The existing repository contains kernel-resident VFS and ProsenjitFS foundations. Without an explicit distinction between current implementation placement and target ownership, documentation can imply both that filesystem policy is a kernel subsystem and that VFS is a restartable user-space service.

The driver roadmap also needs a precise order. Native drivers and standard class/protocol drivers should remain preferred, while foreign driver compatibility must not expand kernel trust or imply that arbitrary Windows/Linux driver binaries are supported.

## Decision A — filesystem ownership

The target is a restartable user-space VFS service and user-space ProsenjitFS service/provider.

- Kernel retains memory, process, capability/object, IPC, block-device authority, DMA/IOMMU and interrupt enforcement.
- Storage/device services mediate block requests using kernel-issued capabilities.
- VFS owns mount namespaces, path resolution, filesystem policy and provider lifecycle.
- ProsenjitFS owns its native on-disk format, allocation, journal, metadata and recovery as a VFS provider.
- FAT32/exFAT and future filesystem providers use the same bounded provider contract.
- VFS policy does not replace kernel capability enforcement; both boundaries are mandatory.

The current kernel-resident implementation is retained as transitional code. Extraction begins only after Phase 1 process/security foundations, Phase 2 object lifetimes and Phase 3 IPC/service contracts pass their gates. Migration is staged, preserves on-disk compatibility, uses differential tests and fault injection, and has a rollback path. No parallel duplicate VFS/filesystem authority is permitted.

## Decision B — driver compatibility priority

Driver support follows this order:

1. Native ProsenjitOS drivers.
2. Standard protocol/class drivers.
3. An isolated, brokered Windows UMDF 2 compatibility subset, beginning with one exact framework version and one device class.
4. Optional restricted WDM/KMDF research only after the earlier layers are stable and separately gated.
5. Linux .ko compatibility remains a separate framework-specific research track.

UMDF 2 is a target for a declared subset, not a current implementation claim or promise of universal binary compatibility. The compatibility host receives no unrestricted kernel access, raw physical addresses or unmediated DMA. Device resources, DMA/IOMMU, IRQ, MMIO, reset and quiescence remain controlled by the native device broker and kernel.

## Consequences

- The architecture is consistent with the microkernel-oriented service model.
- Existing kernel-resident filesystem code is not deleted or moved prematurely.
- Service extraction adds IPC, crash recovery, generation, lifetime and permission gates that must be tested before switching defaults.
- Driver compatibility claims must name framework version, device class, binary corpus and exact support tier.
- A UMDF package parser or metadata match is not evidence that its driver executes correctly.
- WDM/KMDF and Linux driver work cannot silently become kernel modules.

## Rejected alternatives

- Keeping all VFS namespace and filesystem policy permanently in the kernel: rejected because it conflicts with the restartable user-space service target and increases trusted kernel surface.
- Moving filesystem code immediately without process, IPC, capability and recovery prerequisites: rejected as unsafe big-bang migration.
- Claiming generic Windows driver support based on INF parsing or hardware-ID matching: rejected because metadata inspection is not executable compatibility.
- Loading foreign .sys/.ko binaries directly into the native kernel: rejected.

## Verification required

- Architecture/technical-spec/roadmap ownership consistency.
- Versioned VFS, provider and block-device IPC contracts.
- Capability-denial and namespace-isolation tests.
- ProsenjitFS differential format/I/O/journal/recovery corpus.
- Service crash, stale-generation, mount-drain and rollback fault injection.
- Exact UMDF version/device-class compatibility corpus and host-isolation tests.
- Physical DMA/IOMMU and device-quiescence claims require physical hardware evidence.

This ADR records an accepted target decision. It does not claim that either filesystem service extraction or UMDF compatibility is implemented.
