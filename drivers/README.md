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
framebuffer backend is a native display driver. These do not yet provide a
general keyboard/HID driver, native NIC driver, AHCI/NVMe support, or generic USB
device-class stack. The xHCI controller foundation is not a claim of complete
USB HID support.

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
