# Drivers

This directory is the home for hardware-specific ProsenjitOS drivers.

## Rule

Drivers must expose small subsystem contracts and must not leak device-specific
registers or assumptions into VFS, networking, input, display, or other kernel
core code.

The kernel driver model and lifecycle contract are defined by:
- kernel/include/driver.h
- kernel/driver.c
- kernel/device_broker.c
- docs/DRIVER-MODEL.md

## Driver layering

Bus discovery
-> pros_driver_device
-> hardware-ID matching
-> controlled driver bind
-> registry-owned device descriptor and pinned lookup
-> controlled probe/rollback/unbind
-> driver-owned private state
-> generic subsystem contract

Native drivers are the primary path. Compatibility drivers must use an explicit
adapter boundary; vendor Windows .sys and Linux .ko binaries are never treated
as native ProsenjitOS kernel drivers.

## Implemented hardware paths

- ATA PIO is the implemented block-device provider and is covered by the native
  BIOS persistence test.
- AHCI now has a read-only PCI/HBA admission slice: exact 01/06/01 matching,
  BAR5 validation, bounded global-register decoding and immediate MMIO unmap.
  It does not yet issue SATA commands or register block devices.
- The boot framebuffer backend is the native display path.
- The legacy i8042/PS/2 first-port keyboard is registered through the native
  platform-bus INPUT driver. It reuses the Set-1 decoder, bounded input-event
  queue, IRQ1 handler and PIC EOI path. Probe requires controller setup and
  keyboard ACK; rollback/remove mask IRQ1 and leave the first port disabled.
- xHCI has a single-device USB bootstrap path and a live boot-HID input
  slice: the selected keyboard/mouse interface is put into boot protocol,
  configured for one interrupt-IN endpoint, and polled from the privileged
  input-read syscall. Completed reports pass through the existing bounded
  decoder into the shared input queue. DMA rings/reports remain controller-owned
  until shutdown proves quiescence. This is not a general HID stack: generic
  report descriptors, interrupt-driven scheduling, multiple simultaneous HID
  devices, hotplug/reconnect and USB 3.x ports remain incomplete.

The input event queue has a privileged PROSENJIT_SYS_INPUT_READ syscall. The
default syscall policy denies it to ordinary processes; an authorized policy
must explicitly grant access. A native desktop/application event consumer and
physical keyboard/mouse injection acceptance are not implemented. The QEMU
boot check proves the PS/2 native driver binds; it does not prove live USB HID
delivery.

## SMP and lifetime boundary

The driver/device registry metadata, driver/device reference counts, device
permission-broker grant table and PIC mask read-modify-write state are protected
by fair ticket locks. Lifecycle callbacks execute outside the registry lock
under BINDING/UNBINDING reservations; registry mutations fail closed while a
callback is active.

Use `pros_device_get_ref()` / `pros_device_put()` and
`pros_driver_find_ref()` / `pros_driver_put_ref()` for retained registry
objects. Unbind/unregister must refuse while references are outstanding.
Resource-owning drivers must implement `probe_abort` to undo partial probe
failure.

These locks protect registry/broker/PIC metadata only. They do not make
arbitrary driver internals, callbacks, interrupt handlers, MMIO or DMA buffers
automatically SMP-safe. Callback code and opaque bus/driver contexts still
require their owning modules to remain resident.

The generic network-device registry also serializes metadata with a ticket lock,
copies interface names and callback tables, exposes value snapshots instead of
borrowed slot pointers, and reserves start/stop/transmit callbacks outside the
lock. Stop/unregister fail with EBUSY while a transmit callback is in flight.
This is a lifecycle-safe network backend primitive, not a physical NIC driver.

## Remaining hardware and platform work

Generic USB HID report-descriptor support, HID hotplug/reconnect and interrupt-driven transfer scheduling, a production physical NIC,
AHCI SATA command/DMA integration, NVMe, hardware audio, GPU acceleration,
generic DMA/IOMMU mediation, dynamic driver
module loading/unloading and isolated user-mode drivers remain separate
hardware/security workstreams. The offline compatibility bundle currently
records an origin locator, version, hardware-ID match and verified content
digest. It does not yet persist package bytes into a content-addressed rootfs
store or install/activate runtime drivers; that package-lifecycle work remains
tracked separately in Issue #16.

Do not add a vendor-specific driver just to satisfy a roadmap checkbox. Every
new driver must have an exact hardware match, resource/interrupt/DMA ownership,
lifecycle rollback/teardown, a defined security boundary and emulated or
physical-device regression tests.
