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
adapter boundary; vendor Windows .sys binaries are never treated as native
ProsenjitOS kernel drivers.

The current ATA PIO implementation remains a block-device provider; the boot
framebuffer backend is a native display driver. The legacy PS/2 8042 keyboard
path is now registered as a native platform-bus INPUT driver and reuses the
existing Set-1 decoder and PIC IRQ1 route. The xHCI controller foundation is
not a claim of complete USB HID support. Generic USB HID, native NIC, AHCI and
NVMe driver support remain future work.

Do not add a vendor-specific driver just to satisfy a roadmap checkbox. A driver
must have a defined hardware match, lifecycle, security boundary and regression
test.

## Registry ownership rules

Driver metadata and device descriptors are copied into registry-owned slots.
Use `pros_device_get_ref()` / `pros_device_put()` for retained device access.
Resource-owning drivers must implement `probe_abort` to undo partial probe
failure. Opaque bus/driver contexts and callback code retain their external
owner-lifetime requirements. The current registry remains single-CPU only; it
must not be treated as SMP-safe until a dedicated synchronization layer lands.

## Immediate driver work

The first registered PS/2 input driver is in progress on the stacked driver
branch. Next, add a generic USB HID class driver only after xHCI interrupt,
transfer-ring, endpoint cancellation and device-removal quiescence are
validated. A native NIC (starting with a clearly emulated PCI model) and
AHCI/NVMe storage remain separate hardware-tested workstreams.
