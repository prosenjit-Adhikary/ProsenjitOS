# PCI BAR resource and rollback contract


## PCI IDE resource admission

PCI IDE programming-interface bits are decoded as capabilities only. The
switchable bits never authorize the driver to change compatibility/native mode.
Compatibility-mode task-file ports are shared legacy resources and must be
claimed uniquely by the discovery layer before either master or slave is
probed. Both compatibility and native-mode probes require PCI Command I/O-space
decoding to be already enabled. Discovery checks this during preflight and
revalidates it before every channel/unit probe; it never silently enables I/O
decoding.

Native-mode task-file resources are admitted from read-only BAR assignment
snapshots (BAR0/BAR1 for primary, BAR2/BAR3 for secondary). Both assignments
must identify the same BDF and device, carry the expected BAR indices, and
show identical PCI Command snapshots with I/O decode already enabled. The
control-port window must remain entirely within the 16-bit I/O space. The
decoder rejects MMIO/64-bit BARs, zero or out-of-range port bases, malformed
alignment, unstable Command snapshots, and overlapping command/control
windows. It does not size BARs, change controller mode, or enable PCI I/O
decode. The ATA probe accepts an explicit command/control pair and serializes
task-file access; the legacy wrapper remains restricted to the two
architectural compatibility-mode port pairs.

The bounded discovery core performs a read-only inventory preflight, revalidates
live BDF/vendor/device/class/ProgIF identity, admits both channel resources, rejects
overlapping or multiply claimed compatibility ports, then probes master/slave
sequentially under a shared per-channel lock. A block device is registered only
after IDENTIFY succeeds; any later discovery/registry failure unregisters every
device published by that discovery pass. Each ATA device retains controller BDF,
channel and unit identity independently of registry order.

EDD3-to-device matching remains a separate boot-locator gate: callers must match
the complete BDF/channel/unit against this independently discovered inventory and
reject zero or multiple matches. Deterministic ATA discovery fixtures cover native
BAR admission, disabled I/O decode, duplicate compatibility-port ownership,
master/slave sequencing, shared channel-lock identity, EDD3 identity ambiguity,
and registry-capacity rollback. This pass does not switch IDE modes, enable PCI
I/O decode, size BARs, or probe arbitrary ports.

## Configuration-space transaction safety

PCI configuration mechanism #1 is serialized as one address/data transaction. A BAR sizing operation is a multi-register transaction: it records the original command and BAR values, disables I/O decode, memory decode, and bus mastering, verifies the disabled state, probes the BAR, and restores a 64-bit BAR upper dword before its lower dword.

A configuration write that reports an error is ambiguous: the device may still have accepted it. The transaction therefore marks a register as touched **before** attempting the write, attempts restoration for every touched register, and independently reads back the original command/BAR values. If any restoration cannot be verified, the PCI function is quarantined for the remainder of the boot. Normal configuration reads/writes, BAR queries, command updates, and resource mapping fail closed for that BDF. There is no runtime unquarantine path.

## Caller audit and quiescence boundary

`pci_get_bar_quiesced()` is the only public destructive sizing entry point. It requires a BDF-matched proof that OS ownership was claimed, PCI bus mastering is disabled, and the device is halted. Its only production caller is `pros_xhci_finalize_bar()`, after ownership handoff, legacy-SMI shutdown, and verified halt/reset; the caller re-disables and reads back bus mastering immediately before sizing. The raw sizing transaction is private to `pci.c`. The unguarded `pci_map_mmio_bar()` compatibility wrapper has been removed. `pci_scan()` and ATA/EDD discovery do not size BARs. New storage-controller drivers must use read-only assignment metadata for bootstrap and provide a device-specific quiescence proof before any later sizing transaction.

## Assignment is not extent

`pci_read_bar_assignment()` is read-only. It returns the programmed base, type, attributes, BDF and PCI identity, but deliberately returns no BAR size. An assigned base is not proof of the resource aperture or its bounds.

Only a separately validated `struct pros_pci_bar` snapshot containing both base and extent may be passed to `pci_map_mmio_bar_resource()`. Mapping validates power-of-two size, base alignment and overflow, maps exactly that snapshot, and does not re-size the BAR. The removed unguarded `pci_map_mmio_bar()` compatibility helper must not be reintroduced; callers must supply a validated resource snapshot to `pci_map_mmio_bar_resource()`.

## Storage-controller boundary

AHCI and NVMe drivers must not infer a BAR extent from its assigned base or use an arbitrary fixed mapping window. A future controller bootstrap path must first establish an independently justified aperture and ownership/quiescence contract. Device DMA remains separately gated by bus-master state and the generic DMA contract.
## AHCI global-register bootstrap exception

The AHCI 1.3 memory-register map defines the Generic Host Control registers at
ABAR offsets `00h..2Bh` (44 bytes). `pci_map_ahci_global_registers()` is the
only bootstrap exception to the full-extent mapping rule: it accepts only an
exact PCI AHCI `01/06/01` function and BAR5 assignment, requires the ABAR
alignment, firmware-enabled memory decoding and bus mastering already clear,
revalidates the live BDF/class/header/BAR/Command snapshot before and after
mapping, and exposes only that 44-byte standard register prefix. It does not
infer the full ABAR size or allow port-register access. Callers must access
only the standard global offsets inside the returned bounded view and unmap
it before returning.

Any access at or beyond the port-register region, and all command/DMA
initialization, still requires a separately validated full BAR extent and a
controller-specific ownership/quiescence proof. This exception is not a
generic fixed-window mapping API and must not be reused for NVMe or arbitrary
PCI devices.

## Storage-controller boundary

AHCI and NVMe drivers must not infer a BAR extent from its assigned base or use an arbitrary fixed mapping window. A future controller bootstrap path must first establish an independently justified aperture and ownership/quiescence contract. Device DMA remains separately gated by bus-master state and the generic DMA contract.
