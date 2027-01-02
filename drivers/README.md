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
- The boot framebuffer backend is the native display path.
- The legacy i8042/PS/2 first-port keyboard is registered through the native
  platform-bus INPUT driver. It reuses the Set-1 decoder, bounded input-event
  queue, IRQ1 handler and PIC EOI path. Probe requires controller setup and
  keyboard ACK; rollback/remove mask IRQ1 and leave the first port disabled.
- xHCI controller discovery/ownership, USB MSC pieces, a bounded USB HID boot
  interface descriptor parser, and boot keyboard/mouse report decoders exist.
  Their host tests validate parsing/decoding only; live HID interface
  configuration, interrupt-IN transfer scheduling and delivery from xHCI into
  the input queue are not integrated.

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

The generic network-device registry serializes metadata with a ticket
lock, copies interface names and callback tables, exposes value snapshots, and
reserves start/stop/transmit callbacks outside the lock. It now provides a
bounded registry-owned Ethernet RX queue: drivers submit copied frames with
`pros_netdev_receive()`, and a network worker can drain them with
`pros_netdev_dequeue()`. Queue overflow is reported and counted, undersized
dequeue buffers leave the frame queued, and successful stop/unregister drops
remaining queued frames with accounting. This is a receive-ingress foundation,
not a physical NIC driver or a complete network stack binding.

## Remaining hardware and platform work

Live generic USB HID enumeration/transfer delivery, a production physical NIC, AHCI, NVMe,
hardware audio, GPU acceleration, generic DMA/IOMMU mediation, dynamic driver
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
