# Generic DMA architecture

## Contract

The generic DMA layer is the only allocator interface intended for new PCI
storage drivers. A controller supplies a stable device_id, its inclusive DMA
address mask, an optional segment-boundary mask, and its maximum segment
size. Allocation validates those limits before returning a physically
contiguous buffer.

The descriptor deliberately keeps CPU virtual, physical, and device bus
addresses as separate fields. On the current x86 implementation, the memory
manager supplies low identity-mapped pages and no IOMMU/IOVA translation is
active, so bus_address equals physical_address. That equality is an explicit
current-platform limitation, not an API assumption for future backends.

## Ownership and ordering

- A driver must pin an allocation before publishing its bus address to hardware.
- A pin is tied to the device identity used at allocation; another controller
  cannot borrow the allocation by presenting a different identity.
- A pinned allocation cannot be freed. The driver may unpin only after a
  controller-specific quiesce/reset/completion protocol proves that hardware
  can no longer access the memory.
- sync_for_device and sync_for_cpu validate a live pin and a bounded byte
  range. The current x86 target is DMA cache-coherent; the implementation
  supplies an mfence ordering barrier. Non-coherent cache maintenance is not
  implemented.
- Allocation IDs are monotonic ownership tokens. Stale copied descriptors
  cannot free a later allocation that reuses the same physical pages.

## Allocator concurrency boundary

The DMA registry lock serializes operations on DMA allocation records only. It does not serialize the underlying physical-page allocator against unrelated page allocations, frees, or allocator queries on another CPU. The current physical-page allocator has no global SMP lock, so this DMA slice must not be treated as safe for concurrent multi-CPU allocation until the PMM synchronization contract is implemented and tested. Callers must externally serialize DMA allocation/free with all other physical-page allocator activity, or keep this path single-CPU. The DMA API remains process-context-only and is not ISR-safe. A future PMM lock must also define interrupt/preemption rules and lock ordering before enabling concurrent AHCI/NVMe use.

## Current limits and explicit non-claims

- The physical allocator is intentionally capped at the bootstrap 1-GiB
  identity-mapped window. A 64-bit DMA mask is accepted, but allocations are
  still below 1 GiB until the high-memory DMA/direct-map contract is added.
- Buffers are one contiguous segment. Scatter/gather, IOMMU/IOVA mapping,
  bounce buffering, cache maintenance for non-coherent platforms, and
  interrupt-safe allocation are not implemented.
- This change does not enable PCI bus mastering, map BARs, start a controller,
  or add AHCI/NVMe drivers. Controller-specific quiescence and reset rules
  remain mandatory before pin release.
- The existing USB-specific DMA allocator remains unchanged in this slice;
  migrating xHCI is a separate compatibility-preserving follow-up.

## Required driver sequence

1. Validate controller identity and DMA capabilities.
2. Allocate with the controller's actual DMA mask and segment constraints.
3. Pin the buffer and synchronize it for the device.
4. Publish only bus_address to hardware.
5. Wait for bounded completion or execute a controller-specific reset/quiesce.
6. Synchronize for CPU access while the buffer remains pinned.
7. Unpin, then free only after all hardware references have drained.
