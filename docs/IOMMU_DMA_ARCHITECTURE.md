# DMA and IOMMU isolation

## Address model

The DMA API keeps three address domains distinct:

- CPU virtual address: used by the kernel to access the allocation.
- CPU physical address: the page-frame address returned by the physical allocator.
- Device bus address: the address programmed into a controller.

With a verified Intel VT-d backend active, the device bus address is an IOVA allocated from that controller's requester domain. The generic DMA compatibility path may use a bounded identity mapping only for devices whose driver/platform policy explicitly permits non-isolated DMA; this is not an isolation guarantee. xHCI is fail-closed: if requester isolation is unavailable (missing DMAR, unsupported VT-d topology/capabilities, or no active backend), the kernel may perform the read-only PCI capability probe but refuses controller ownership/reset and DMA resource programming, leaving bus mastering disabled.

## Requester identity and domains

The xHCI driver derives a stable requester identity from the controller's PCI vendor/device identifiers and PCI BDF. Every live xHCI DMA allocation, including DCBAA, command/event rings, ERST, scratchpads, slot contexts, and transfer buffers, uses that controller identity. A controller does not inherit a shared USB compatibility-layer identity.

Each requester receives a separate VT-d context entry, domain ID, second-level page-table root, and IOVA namespace. Equal IOVA values in two controllers' domains therefore resolve through different page tables.

The generic IOMMU layer reserves an IOVA until the backend confirms invalidation. If a partial page-table update cannot be invalidated, both the IOVA and its physical backing pages are quarantined rather than returned to the allocator.

## Intel VT-d support boundary

The current hardware backend supports the conservative legacy-register path for a single segment-zero, include-all DRHD unit, without RMRR entries, with 48-bit second-level translation, caching mode disabled, and supported register invalidation/drain capabilities. It creates 4-level second-level page tables and performs context/IOTLB invalidation.

Unsupported Intel topologies are not silently treated as isolated: firmware translation is disabled across the discovered DRHD units before the kernel enters the explicitly non-isolated identity fallback. If the kernel cannot safely disable the discovered units, boot stops.

AMD IVRS is detected and boot stops because an AMD-Vi backend is not yet implemented. Multi-DRHD/RMRR configurations and VT-d modes requiring queued invalidation are not advertised as supported by this backend.

## Runtime verification

The kernel performs a per-controller runtime check after a real xHCI requester domain is attached. It verifies that controller DMA descriptors carry that controller's identity, that bus addresses differ from CPU physical addresses, and that an allocate/free/reallocate cycle safely reuses an IOVA. It also checks that distinct xHCI controllers have distinct requester identities and attached domains.

CI boots a q35/OVMF QEMU machine with Intel VT-d and two independent qemu-xhci controllers. The test requires VT-d activation, the per-controller isolation self-test, and successful DMA programming on both controllers.
