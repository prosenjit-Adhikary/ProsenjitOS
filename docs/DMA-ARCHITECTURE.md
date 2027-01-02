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

The legacy `pros_usb_dma_*` API is now backed by the generic DMA registry.
Every returned USB buffer is pinned before its address is exposed, and free
releases that pin only when the caller reaches its existing controller
quiescence/teardown point. This keeps the current xHCI call-site ABI stable
while bringing allocation ownership, stale-token rejection, PMM serialization,
and zero-before-free behavior under the generic DMA implementation.

This is a transitional bridge, not per-controller isolation: the old API has
no controller identity parameter, so it uses one kernel-owned USB DMA identity.
The xHCI driver must migrate to explicit controller-specific DMA devices and
completion-aware pin/unpin operations before the bridge can be removed.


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

Before PCI bus mastering is enabled, the halted-controller bootstrap path now
synchronizes the complete initial DMA resource set: DCBAA and command ring for
device reads, event ring for device writes, ERST for device reads, scratchpad
pointer array for device reads, and scratchpad pages bidirectionally. This
occurs after initialization writes and before the controller can access the
structures, including structures already named by MMIO pointers.

Per-command command-ring updates, Address Device / Configure Endpoint input
contexts, output-context reads, EP0 control rings and payloads, and subsequent
event-ring polling still require synchronization at each runtime ownership
transition. This bootstrap hand-off does not claim those paths are complete.


## xHCI runtime command/event ring ownership

Runtime command submission synchronizes the complete command ring for device
access after each CPU enqueue and before the command doorbell. Runtime event
consumers synchronize the event ring for CPU access before dequeue or peek,
including command completion, slot/address/configuration commands,
control-transfer completion polling, bulk-transfer completion polling, and
port-event polling. A failed event-ring synchronization poisons the shared
event path; a failed command-ring synchronization prevents the doorbell.

These transitions cover the shared command and event rings only. Input/output
contexts, EP0 transfer rings and payload buffers still need their own
direction-aware ownership transitions before their respective command or
endpoint doorbells, and after device completion.


## xHCI device-context and EP0 DMA ownership

Address Device synchronizes the newly published DCBAA slot entry and input
context for device access before command submission, hands the output context
to the controller for device writes, and synchronizes it for CPU access after
completion. Configure Endpoint refreshes the output context before copying it,
hands output and input contexts to the device before submission, and reclaims
the output context for CPU access after completion.

EP0 control transfers synchronize setup/data TRBs in the endpoint ring before
the endpoint doorbell. Control payloads are synchronized in the correct
direction before submission and IN payloads are synchronized for CPU access
after successful completion. An EP0 synchronization/completion failure latches
an EP0-poison flag to prevent reuse of uncertain transfer state, including after timeout.


## xHCI controller DMA quiescence and release

Published controller/device DMA allocations remain pinned until
`pros_xhci_controller_quiesce()` succeeds. The operation first closes MSC
block-I/O admission and refuses to proceed while a callback remains in flight.
It then excludes the shared xHCI event/command/transfer path, performs a
bounded controller halt and HCRST sequence, disables PCI bus mastering, reads
the PCI command register back, and verifies RUN=0 plus HCHalted=1. Any timeout,
lock contention, or failed readback leaves the DMA owner pinned and retryable;
no error path treats a partial halt as proof of safety.

After that proof, `pros_xhci_dma_resources_release()` may release the device
slot's EP0/context/bulk/bounce allocations and the controller's DCBAA, command
ring, event ring, ERST, and scratchpad allocations. The embedded MSC callback
object is retained in its owner so a previously obtained block-device pointer
continues to fail closed after detach instead of dereferencing freed callback
state. This is controller shutdown/release only; it does not implement a
hotplug worker, disconnect-event consumer, or reconnect generation protocol.


A resources owner that has released hardware-published DMA is marked
`retired` and must not be zeroed or reused for a later controller/device
instance. Its embedded MSC callback object remains as a tombstone so cached
block-device pointers cannot become valid again through address reuse. A
future reconnect path must allocate a fresh owner and use explicit generation
ownership before reusing any slot or callback storage.

The caller-provided `pros_xhci_dma_resources` storage itself must remain
alive as a tombstone after published-DMA release. Do not place a retired owner
on a transient stack frame or reuse its address; allocate a fresh owner for a
new controller instance. This lifetime rule is necessary because the block
registry API can hand out cached pointers that outlive unregister.


The public `pros_xhci_controller_shutdown()` entry point composes the
quiescence proof and resource release. It is safe to retry after a release
failure: a completed proof is retained while any remaining DMA owner stays
pinned, and the retry skips controller restart/reset and resumes release.

## xHCI quiescence proof regression coverage

The in-kernel xHCI self-test runs the same internal quiescence transaction
through narrow injected halt/reset and PCI operations. It verifies that MSC
admission is closed and drained before the event-path lock is held across
halt/HCRST, PCI bus-master disable, command-register readback, and the final
RUN/HCHalted check. Fault injection covers halt timeout, HCRST timeout,
controller-not-ready timeout, PCI disable failure, PCI readback failure,
bus mastering remaining enabled, RUN remaining set, and HCHalted clearing.
Every failed proof must leave all published controller/device DMA allocations
pinned.

The shutdown regression also fails one DMA free after earlier slot buffers
have been released, verifies that the completed hardware proof is retained,
and retries shutdown. The retry must free only the remaining allocations
without repeating halt/reset or PCI operations. This is deterministic
software/fault-injection evidence; it is not physical-controller or
power-interruption certification.
