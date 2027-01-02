# AHCI/SATA driver implementation boundary

## First implementation slice: read-only HBA admission

The native AHCI path starts with exact PCI class matching (01/06/01) and a
read-only probe of the standard ABAR (BAR5). Admission requires a programmed,
32-bit, non-prefetchable memory BAR with the AHCI alignment, firmware-enabled
PCI memory decoding, and PCI bus mastering already disabled. The read-only
precondition checker reports memory-decode-disabled and active-bus-master as
different rejection reasons; it never silently enables memory decode or
clears bus mastering. The driver revalidates the BAR snapshot before mapping
one 4-KiB page.

The probe reads only CAP, GHC, PI, VS and CAP2. It rejects all-ones readback
from every required register, including CAP2, rejects GHC.HR while an HBA reset
is still in progress, and checks the advertised port-count bound, implemented-
port bitmap, command-slot count, and a nonzero AHCI major version. Live PCI
class/subclass/ProgIF and header type, BDF, device identity, BAR assignment and
PCI Command state must match before mapping and again after the MMIO reads. The
mapping is always released before the result is published. A failed probe
leaves no retained MMIO mapping. Boot logs distinguish a firmware-disabled
memory decode from an already-enabled DMA bus master; both remain fail-closed
until a separate, controller-specific ownership/quiescence transition exists.

## Explicit non-goals of this slice

- No PCI command-register writes, BAR sizing, bus-master enable, or controller
  ownership takeover.
- No GHC reset, AHCI enable transition, command-engine start/stop, port reset,
  or device IDENTIFY.
- No DMA allocation or publication, command-list/FIS/table programming,
  interrupts/MSI, block-device registration, or root-device selection.
- No claim of SATA disk I/O support or physical-hardware runtime validation.

Later slices must add a controller-wide exclusive ownership claim, a
controller-specific DMA identity and quiescence protocol, bounded port
admission, command-slot serialization, IDENTIFY parsing, timeout recovery,
and complete rollback/teardown before exposing block devices. The current
generic DMA backend is identity-mapped within its 1-GiB aperture and has no
IOMMU/IOVA isolation; that limitation must be reflected in any later AHCI DMA
policy. AHCI work remains independent of the legacy PCI IDE/ATA PIO path and
of the separate NVMe driver.
