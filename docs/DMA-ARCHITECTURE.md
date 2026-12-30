# Generic DMA architecture

## Scope and current backend

The generic DMA API is the allocation and ownership contract for future device
drivers. It is deliberately independent of PCI configuration and controller
register programming. A device supplies a stable identity, inclusive DMA mask,
optional segment-boundary mask, and maximum contiguous segment size.

The current x86 backend has no IOMMU/IOVA translation and no general-purpose
RAM direct-map window. DMA allocations therefore remain in the bootstrap
1-GiB identity-mapped physical aperture. CPU virtual, physical, and bus
addresses are represented separately but are numerically equal today. A
64-bit-capable device can use this low aperture; it does not yet receive
high-memory DMA addresses.

This implementation does not claim scatter-gather, IOMMU isolation, non-
coherent cache maintenance, or general high-memory mapping. Those require
separate backends and tests before being advertised or consumed by drivers.

## Allocation contract

- Allocations are page-backed, physically contiguous, zero-initialized, and
  returned with an allocation size rounded up to whole pages.
- Device DMA masks are inclusive. The complete page allocation must fit inside
  the device mask and the current low-memory aperture.
- Alignment must be a power of two and at least one page.
- A finite segment-boundary mask must be of the form 2^n - 1. The requested
  transfer must fit within one such boundary window. Where possible, the
  allocator aligns the physical allocation to that window to avoid avoidable
  boundary-crossing failures.
- Each successful allocation receives a monotonically increasing ownership
  token. Stale copied descriptors cannot free a later allocation that reuses
  the same physical pages. Token exhaustion fails closed.

## Ownership and ordering

- A driver must pin an allocation before publishing its bus address to
  hardware. Pins are reference-counted and tied to the allocation's device
  identity.
- A pinned allocation cannot be freed. A driver may unpin only after its
  controller-specific completion/quiesce/reset protocol proves that hardware
  can no longer access the memory.
- sync_for_device and sync_for_cpu require a live pin and validate a
  non-empty byte range within the requested buffer size.
- The current x86 target is cache coherent. Synchronization uses mfence to
  order CPU accesses around ownership changes; it does not perform cache
  maintenance for a non-coherent architecture.
- Free scrubs the complete rounded allocation before returning pages to PMM.
- Descriptor copies do not duplicate ownership. Only the exact active token
  can pin, unpin, synchronize, or free the allocation.

## Concurrency and lock ordering

The DMA registry is protected by an IRQ-safe SMP ticket lock. The lock disables
local maskable interrupts before taking a ticket, preventing same-CPU interrupt
re-entry deadlocks, and serializes allocation records across CPUs. PMM calls
are made only while holding the DMA registry lock, establishing the order:

DMA registry lock -> PMM lock

No PMM path may call back into DMA while holding the PMM lock. The DMA API is
process-context-only and must not be called from ISR or NMI context. The
controller driver remains responsible for device quiescence before unpin/free.

## Verification

The kernel boot self-test covers 32-bit and 64-bit DMA masks, alignment,
segment-boundary constraints, pin ownership, wrong-device rejection, range
validation, synchronization ordering entry points, busy-free rejection,
stale descriptor rejection, and PMM free-page accounting. Generic DMA changes
select kernel build plus ISO QEMU and native BIOS QEMU boot tests.


## Legacy xHCI compatibility bridge

The legacy `pros_usb_dma_*` API is backed by the generic DMA registry. Each
returned USB buffer is pinned before its bus address is exposed, and free
releases that pin only after the caller has quiesced the controller. The bridge
keeps the current xHCI allocation ABI stable while moving ownership tokens,
SMP-safe registry serialization, zero-before-free behaviour, and PMM page
accounting into the generic DMA implementation.

This remains a transitional kernel-owned USB DMA identity, not per-controller
isolation. The legacy API has no controller argument. Controller-specific DMA
devices and completion-aware pin/unpin ownership still need to be integrated
before the bridge can be retired.


## xHCI bulk synchronization bridge

The legacy USB DMA wrapper exposes range-checked CPU/device synchronization
operations backed by the generic DMA registry. The current xHCI bulk path
orders the bounce payload and transfer-ring descriptors before ringing the
endpoint doorbell, and synchronizes the event ring before CPU consumption. A
successful bulk-IN completion synchronizes the received payload before it is
copied to the caller. These operations currently provide x86 ordering barriers
on coherent memory; they do not imply non-coherent cache maintenance. Other
xHCI command/control paths still require a complete call-site migration before
this synchronization contract can be considered universal.


## xHCI bootstrap DMA hand-off

Before PCI bus mastering is enabled, the halted-controller bootstrap path
synchronizes the complete initial DMA resource set: DCBAA and command ring for
device reads, event ring for device writes, ERST for device reads, scratchpad
pointer array for device reads, and scratchpad pages bidirectionally. This
occurs after initialization writes and before the controller can access the
structures, including structures already named by MMIO pointers.

Per-command command-ring updates, Address Device / Configure Endpoint input
contexts, output-context reads, EP0 control rings and payloads, and subsequent
event-ring polling still require synchronization at each runtime ownership
transition. This bootstrap hand-off does not claim those paths are complete.


## Address Device, EP0 and Configure Endpoint DMA hand-off

Address Device synchronizes the DCBAA slot entry and the input/output
contexts before ringing the command doorbell, then acquires the device-written
output context after completion. EP0 payloads and transfer rings are handed
off with direction-aware synchronization, and bulk endpoint configuration
refreshes the output context before copying it and publishes the new input
context before Configure Endpoint. Uncertain EP0 completion poisons the EP0
path so its ring or payload cannot be reused before controller recovery.


## xHCI controller DMA quiescence and release

Published controller/device DMA allocations remain pinned until
`pros_xhci_controller_quiesce()` succeeds. The operation first closes MSC
block-I/O admission and refuses to proceed while a callback remains in flight.
It then excludes the shared xHCI event/command/transfer path, performs a
bounded controller halt and HCRST sequence, disables PCI bus mastering, reads
the PCI command register back, and verifies RUN=0 plus HCHalted=1. Any timeout,
lock contention, or failed readback leaves the DMA owner pinned and retryable.

After that proof, `pros_xhci_dma_resources_release()` may release the device
slot's EP0/context/bulk/bounce allocations and the controller's DCBAA, command
ring, event ring, ERST and scratchpad allocations. The embedded MSC callback
object remains a tombstone so a cached block-device pointer fails closed after
detach. A released hardware-published owner is marked retired and must never
be zeroed or reused; the resources storage itself must outlive cached callback
pointers. Retry after partial release resumes only the remaining allocations.

`pros_xhci_controller_shutdown()` composes the proof and release. A completed
proof is retained across release retries; shutdown does not restart the
controller while any remaining DMA owner is still pinned. BAR unmap is allowed
only after the PCI command register reads back with bus mastering disabled and
RUN=0/HCHalted=1.
