# PCI BAR resource and rollback contract

## Configuration-space transaction safety

PCI configuration mechanism #1 is serialized as one address/data transaction. A BAR sizing operation is a multi-register transaction: it records the original command and BAR values, disables I/O decode, memory decode, and bus mastering, verifies the disabled state, probes the BAR, and restores a 64-bit BAR upper dword before its lower dword.

A configuration write that reports an error is ambiguous: the device may still have accepted it. The transaction therefore marks a register as touched **before** attempting the write, attempts restoration for every touched register, and independently reads back the original command/BAR values. If any restoration cannot be verified, the PCI function is quarantined for the remainder of the boot. Normal configuration reads/writes, BAR queries, command updates, and resource mapping fail closed for that BDF. There is no runtime unquarantine path.

## Caller audit and quiescence boundary

`pci_get_bar()` is a destructive sizing transaction, not a discovery primitive. Its only production caller is `pros_xhci_finalize_bar()`, reached after the xHCI driver has claimed OS ownership, disabled legacy SMI, and verified controller halt/reset with PCI bus mastering disabled. `pci_scan()` and ATA/EDD discovery do not size BARs. The compatibility `pci_map_mmio_bar()` wrapper also invokes `pci_get_bar()` and is reserved for explicitly quiesced callers; it is not used by generic enumeration or ATA discovery. New storage-controller drivers must use read-only assignment metadata for bootstrap and must not call the compatibility wrapper before a device-specific quiescence proof.

## Assignment is not extent

`pci_read_bar_assignment()` is read-only. It returns the programmed base, type, attributes, BDF and PCI identity, but deliberately returns no BAR size. An assigned base is not proof of the resource aperture or its bounds.

Only a separately validated `struct pros_pci_bar` snapshot containing both base and extent may be passed to `pci_map_mmio_bar_resource()`. Mapping validates power-of-two size, base alignment and overflow, maps exactly that snapshot, and does not re-size the BAR. The compatibility `pci_map_mmio_bar()` helper performs one sizing transaction and then maps that exact result; its caller must independently prove the target function is quiesced and exclusively owned before calling it.

## Storage-controller boundary

AHCI and NVMe drivers must not infer a BAR extent from its assigned base or use an arbitrary fixed mapping window. A future controller bootstrap path must first establish an independently justified aperture and ownership/quiescence contract. Device DMA remains separately gated by bus-master state and the generic DMA contract.
