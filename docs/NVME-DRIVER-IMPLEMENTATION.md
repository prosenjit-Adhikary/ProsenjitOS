# Native NVMe driver

## Implemented in this branch

The branch now contains a native polled NVMe controller path, not just the
protocol parser:

- PCI class 01/08/02 discovery and live BDF/class/header identity checks.
- Bus-master disable before controller admission; bounded BAR0 bootstrap
  mapping; CC.EN clear and CSTS.RDY wait before destructive BAR sizing.
- Full BAR extent validation followed by an initial 8-KiB register/doorbell
  mapping. The required page-aligned doorbell window is calculated from
  CAP.DSTRD and the QID 1 completion doorbell; the BAR is remapped only when
  that validated window exceeds the initial mapping. Larger BAR extents are
  never mapped wholesale.
- CAP/VS/CC/CSTS validation, 4-KiB host-page selection, bounded Admin SQ/CQ
  allocation, DMA pinning and synchronization.
- Identify Controller, active namespace-list pagination, Identify Namespace,
  namespace geometry validation, and rejection of metadata/protection formats
  whose transfer semantics are not implemented.
- Set Features / Number of Queues negotiation before Create I/O CQ and Create
  I/O SQ. The current driver requests one polled I/O queue pair.
- Read, write and flush command submission; PRP1/PRP2 and chained PRP-list
  construction; completion CID/SQID/phase/status checks.
- MDTS-aware bounded transfer chunking and block-device registration.
- DMA release failures are fail-closed: an allocation is never freed after an
  unpin failure, cleanup retains descriptors that could not be released, and a
  controller with retained/quarantined resources cannot be restarted in place.
- A fail-closed timeout path: a command whose completion is uncertain keeps
  its DMA buffers pinned; the driver disables bus mastering, asks the
  controller to stop, and only releases DMA after CSTS.RDY clears. If the
  controller cannot be proven quiescent, the DMA allocations remain
  quarantined.
- Native ProsenjitFS root-candidate selection from active NVMe namespaces
  when booting through the GRUB/UEFI-style path without a BIOS EDD3 locator.
  The ATA EDD3 path remains intact and is not used as an NVMe identity shortcut.

## Explicit current limitations

- The x86 DMA backend has no IOMMU/IOVA translation. NVMe DMA therefore uses
  the existing physically contiguous, identity-mapped low-memory aperture and
  a 32-bit DMA mask. This is a safe backend constraint, not a file or package
  payload-size limit. A future IOMMU/IOVA backend can remove the address-space
  restriction without changing the block API.
- Only metadata-free, protection-information-free namespaces are admitted.
- The driver currently uses one polled I/O queue pair and does not enable MSI/
  MSI-X interrupts or multiple hardware queues.
- Timeout handling is fail-closed teardown/quarantine, not controller reset
  and automatic reinitialization.
- Native BIOS EDD3 path matching for PCI NVMe boot devices is not implemented.
  The current BIOS EDD3 resolver is ATA/IDE-specific. NVMe root selection is
  available through the non-EDD3 storage discovery path.
- No physical NVMe controller has yet been validated in this branch. QEMU
  Admin/Identify, namespace read/write/flush, root mount and SMP acceptance
  must all pass on the exact PR head before the driver can be called complete.

## Safety and lifetime rules

1. Never enable PCI bus mastering until all queue and Identify DMA allocations
   are allocated, pinned and initialized.
2. Do not free a DMA buffer after a posted command timeout unless the controller
   has been stopped and bus mastering revoked successfully.
3. If DMA unpin/free cleanup fails, retain the allocation descriptor and mark the
   controller failed; never overwrite that controller state with a fresh start.
4. Do not register a namespace until its Identify data and block geometry have
   been validated.
5. Do not infer boot-device identity from PCI class alone. Root selection
   accepts only a unique valid ProsenjitFS candidate; ambiguous NVMe roots fail
   closed.
6. Do not format or modify a real disk automatically. The destructive
   write/read/flush/restore acceptance routine is compiled only for the
   disposable QEMU test boot and restores the original first logical block.

## Validation

- `make nvme-unit-test`: capability, Identify geometry, command construction,
  PRP list chaining, overflow and doorbell regressions.
- `make nvme-controller-unit-test`: doorbell helper tests plus injected DMA unpin/free failures, proving that failed cleanup retains the buffer descriptor and never frees after an unpin failure.
- `scripts/test_xhci_probe_order.sh`: PCI quiesced BAR sizing, CAP.DSTRD-derived
  MMIO window sizing, DMA cleanup/quarantine, controller restart rejection and
  NVMe queue-negotiation source contracts.
- Build/Boot QEMU fixture attaches a freshly formatted native ProsenjitFS
  image to an explicit QEMU NVMe controller and requires controller discovery,
  Admin Identify, I/O queue creation, namespace block registration,
  write/read/flush/restore and production ProsenjitFS root mount markers.
- Security Architecture and exact-head Build/Boot, including the required
  2/4/8-vCPU and repeated SMP suites, remain mandatory. No test may be skipped
  or weakened to declare this driver complete.
