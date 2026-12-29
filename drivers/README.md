# Drivers

This directory is the home for hardware-specific ProsenjitOS drivers and their
shared lifecycle/security contracts.

## Driver layering

Bus discovery
-> `pros_driver_device`
-> hardware-ID matching
-> controlled driver bind
-> driver-owned private state
-> generic subsystem contract

The registry separates discovery from ownership. PCI inventory registration
alone does not authorize a driver to touch hardware. Driver probe/remove callbacks
run outside the registry ticket lock, with lifecycle reservations guarding
concurrent bind/unbind and unregister.

## SMP and lifetime contract

Use `pros_device_get_ref()` / `pros_device_put()` and
`pros_driver_find_ref()` / `pros_driver_put_ref()` whenever a pointer is
retained across a call or may race with teardown. Pair every successful pin with
one put. Unregister and unbind fail while pins remain. The legacy get/find APIs
are borrowed-pointer compatibility paths only. Driver descriptors, callbacks,
device descriptors and callback code must remain resident until unregister
succeeds.

The registry and the device permission broker use separate short-duration
ticket locks. Never call probe/remove or block while holding either lock. The
broker pins a device before its own lock and releases the broker lock before
dropping that pin.

Run `make driver-registry-concurrency-test` for the host pthread stress suite.
It validates callback re-entry, bind reservations, pin/reference lifetime,
grant/check/revoke concurrency, and teardown refusal while references remain.

## Implemented hardware and subsystem coverage

| Area | Current implementation | Boundary / not yet complete |
|---|---|---|
| PCI | Read-only enumeration and generic device registration | Does not claim every enumerated device |
| Storage | ATA PIO block path; native MBR and ProsenjitFS persistence test | AHCI and NVMe drivers are not complete |
| Display | Firmware boot-framebuffer MMIO driver and display backend contract | No accelerated GPU driver |
| USB | xHCI probe/ownership/halt-reset, persistent DMA setup, No-op command; USB MSC BOT/SCSI protocol code | No complete generic USB enumeration, HID keyboard/mouse, or broad hot-plug stack |
| Input | Native i8042/PS/2 keyboard INPUT driver is registered and bound through probe/remove; IRQ1 remains masked until keyboard ACK; PIC mask updates are SMP-serialized | USB HID keyboard/mouse enumeration and hot-plug remain incomplete |
| Network | netdev lifecycle plus ARP/IPv4 and socket/protocol self-tests | No production physical NIC driver; no end-to-end DHCP/TCP/UDP claim |
| Audio | Device class and ABI boundary | No complete hardware audio driver |

Native ATA PIO, boot framebuffer and legacy PS/2 keyboard IRQ1 input are real hardware-backed paths. Protocol and
controller self-tests must not be mistaken for a physical NIC, generic USB HID,
AHCI, NVMe, or GPU-acceleration implementation.

## Compatibility boundary

Native drivers are the primary path. Compatibility drivers must use an explicit
adapter boundary; vendor Windows `.sys` binaries are never treated as native
ProsenjitOS kernel drivers. Linux `.ko` and Windows `.sys` formats are not
directly loadable by this kernel.

## Acceptance rule

Do not add a vendor-specific driver just to satisfy a roadmap checkbox. A
hardware driver is not complete until it has a defined match table, safe resource
ownership, bounded probe/remove lifecycle, interrupt/DMA teardown, failure
rollback, real emulated or physical hardware validation, and regression tests.
A protocol unit test or PCI ID match alone is not sufficient.
