# AHCI/SATA driver implementation boundary

## First implementation slice: read-only HBA admission

The native AHCI path starts with exact PCI class matching (01/06/01) and a
read-only probe of the standard ABAR (BAR5). Admission requires a programmed,
32-bit, non-prefetchable memory BAR with the AHCI alignment, firmware-enabled
PCI memory decoding, and PCI bus mastering already disabled. A read-only PCI Command check reports memory-decode-disabled and active-bus-master as distinct rejection reasons; it never silently enables memory decoding or clears bus mastering. The driver uses
`pci_map_ahci_global_registers()`, which maps only the AHCI 1.3 Generic Host
Control register prefix at ABAR offsets `00h..2Bh` (44 bytes). The PCI helper
revalidates the live BDF/class/header/BAR/Command snapshot before and after
mapping. The mapping is not an estimate of full ABAR size and cannot be used
for port-register access.

The probe reads only CAP, GHC, PI, VS and CAP2. It rejects all-ones readback
from every required register, including CAP2, rejects GHC.HR while an HBA reset
is still in progress, and checks the advertised port-count bound, implemented-
port bitmap, command-slot count, and a nonzero AHCI major version. The driver
unmaps the bounded global-register view before publishing the result. A failed
probe leaves no retained MMIO mapping. Boot logs distinguish firmware-disabled memory decoding from an already-enabled DMA bus master; both remain fail-closed until a separate controller-specific ownership and quiescence transition exists.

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
