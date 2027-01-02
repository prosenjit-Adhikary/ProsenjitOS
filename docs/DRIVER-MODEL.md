# ProsenjitOS Driver Model

Status: driver registry foundation and lifecycle/ownership hardening implemented on 2026-12-28. Concrete hardware-driver coverage remains incomplete.

## Purpose

The driver model separates hardware discovery from driver implementation. Kernel
subsystems consume stable device contracts; they do not contain vendor-specific
probe logic.

Hardware/bus discovery -> device identity -> driver registry -> hardware-ID
matching -> controlled bind -> driver-owned private state -> generic subsystem
contract -> unbind/remove.

## Contracts

A pros_driver_device is a discovered device record containing a bus-neutral
hardware identity, device class, lifecycle state, optional bus data, and
the currently bound driver.

A pros_driver declares a stable name/version, driver ABI version, native or
compatibility origin, policy flags, a bounded hardware-ID match table, and
probe/remove/suspend/resume callbacks.

Drivers are matched by bus plus vendor/device/class/subclass/programming-interface
identity. Zero or all-ones ID fields are wildcards.

## Lifecycle

The supported state sequence is:

`DISCOVERED -> BINDING -> BOUND -> UNBINDING -> DISCOVERED`

A failed probe invokes the optional `probe_abort(device)` callback while the
device remains in BINDING, then clears driver-owned state and publishes FAILED.
This gives a resource-owning driver one explicit opportunity to undo partial
probe work. A failed remove restores BOUND; successful remove returns to
DISCOVERED. A removed device becomes REMOVED and cannot be rebound.

Registry callback re-entry is guarded. Duplicate driver names are rejected,
registered dependants prevent their dependency from being unregistered, and
manager initialization refuses to reset live entries. A driver cannot be
unregistered while it owns a device or a callback is in progress.

## Device permission broker

A deterministic kernel policy primitive is implemented in
`kernel/device_broker.c`. It supports explicit, revocable grants bound to a
registered device ID, process ID, and permission mask. The current permission
bits are READ, WRITE, CONTROL, and MAP. Grants are accepted only while the
device is BOUND; unknown devices, malformed permissions and absent grants fail
closed. Device unbind/removal drops grants for that device.

This is not yet a complete user-facing security boundary. The broker is not a
permission prompt, does not itself provide an application syscall/API for raw
hardware access, and does not imply that generic port-I/O, MMIO, interrupt or DMA
authority exists. Device-class-specific policy and audit integration remain
separate work.

## Native vs compatibility

Native drivers are the primary kernel-driver path. Compatibility drivers have a
separate origin and are selected through the same controlled registry rather than
being loaded as arbitrary kernel binaries.

Windows .sys binaries are not accepted as native drivers. A future Windows
package importer/compatibility service must inspect package metadata and route
compatible devices through an adapter layer.

## Compatibility driver execution boundary

The native ProsenjitOS driver ABI remains the preferred hardware path. A compatibility-origin field or package match is not permission to execute a foreign kernel binary.

- Linux .ko and Windows .sys files are not directly loadable as native ProsenjitOS drivers.
- Linux kernel-driver compatibility and Windows NT/WDM/NDIS compatibility are separate, long-term ABI/framework projects; neither is implied by the current registry or package-inspection scaffolding.
- Start with native drivers and isolated user-mode device services using the device permission broker where the device class permits it.
- Any future kernel-mode compatibility adapter requires an exact OS/framework/architecture ABI target, threat model, package trust/signing policy, capability-mediated device ownership, interrupt/DMA/MMIO mediation, cancellation and teardown, rollback, and hardware-specific tests.
- A Windows IRP shim must implement the real supported WDM contract, including IO_STACK_LOCATION stack entries, pending/completion/cancellation, MDLs, IRQL constraints, PnP/power and driver-object lifetime. A shortened illustrative IRP structure or direct physical-address-to-UserBuffer mapping is not an implementation.
- Do not map IRQL to scheduler priority alone. Do not pass raw physical addresses as user pointers. DMA requires validated pinned/mapped pages, device-specific DMA authority and safe teardown.

See [COMPATIBILITY-FIRST-IMPLEMENTATION-MODEL.md](COMPATIBILITY-FIRST-IMPLEMENTATION-MODEL.md) for the staged Linux/Windows driver roadmap and mandatory acceptance gates.

## Registry ownership and lifetime

On successful driver registration, the registry copies the bounded driver
descriptor, name/version strings, hardware-ID array, dependency names and
callback table. The original descriptor address is retained only as the token
required by `pros_driver_unregister()`; it is not dereferenced as the live
descriptor. `pros_driver_find()` returns the registry-owned descriptor, valid
only until that driver is unregistered.

On successful device registration, the registry copies the device descriptor
and optional name into its own slot and writes back only the assigned ID to the
input descriptor. Lookups and callbacks use the registry-owned copy. Opaque
`bus_data` remains bus-owned; `driver_data` remains bound-driver-owned. Those
objects are not deep-copied or freed by the registry and their owners must keep
them valid for all callbacks and outstanding users.

New consumers should acquire a device with `pros_device_get_ref()` and release
exactly once with `pros_device_put()`. Unregister and unbind fail with EBUSY
while a reference is outstanding. The older `pros_device_get()` remains as an
unpinned compatibility lookup and must not be retained across unregister-capable
operations.

The callback table is copied, but its function pointers still refer to external
executable code. That code/module must remain resident while registered and
while any callback can run. No module loader, code pin, dynamic unload, or
asynchronous callback drain is implemented.

## SMP synchronization and callback lifetime

Registry slots, descriptor copies, ID assignment, lifecycle state and driver/
device reference counts are protected by a fair ticket lock. The lock is held
only for bounded metadata operations. Driver `probe`, `probe_abort`, and
`remove` callbacks execute without the registry lock.

Before dropping the lock for a callback, bind publishes `BINDING`, unbind
publishes `UNBINDING`, and the registry marks a callback reservation active.
Mutating registry APIs fail closed with EBUSY until the callback and any probe
rollback have completed. This first SMP-safe implementation deliberately
serializes lifecycle callbacks; it does not assume arbitrary driver callbacks
are re-entrant or safe to run in parallel.

A driver descriptor can also be pinned with
`pros_driver_find_ref()` / `pros_driver_put_ref()`. A device or driver cannot
be unregistered while a corresponding reference remains. The legacy
`pros_driver_find()` and `pros_device_get()` functions return borrowed
pointers only; do not retain them across concurrent teardown. External callback
code and opaque bus/driver contexts still require their owning modules to remain
resident.

The permission broker protects its grant table with a separate ticket lock.
Broker operations pin the device before taking that lock and release the broker
lock before dropping the device pin. Unbind/device removal drops all grants.
The lock-order rule is strict: do not acquire the registry lock while holding
the broker lock, and never call a driver callback while either lock is held.

The PIC mask registers also use a ticket lock for read-modify-write updates.
This prevents two CPUs from losing unrelated IRQ mask changes. PIC EOI remains
an interrupt-context operation and does not acquire the mask lock.

`make driver-registry-concurrency-test` runs a host pthread stress test covering
callback re-entry/reservation, driver/device pin and put, teardown refusal while
pinned, and concurrent grant/check/revoke. Kernel changes select this test plus
ISO and native BIOS boot verification. These locks protect registry/broker/PIC
metadata only: they do not make arbitrary driver internals, MMIO, DMA buffers,
interrupt handlers, or callback code automatically SMP-safe.

## Network-device registry

The generic network-device registry is SMP-safe independently of the driver
manager. It copies interface names and callback tables into registry-owned
storage, assigns stable IDs, serializes metadata with a ticket lock, and returns
value snapshots through `pros_netdev_get_info()` rather than borrowed pointers.
Start, stop and transmit callbacks run outside the lock under per-device
transition/active-callback reservations. Concurrent transmit callbacks are
serialized; stop/unregister return EBUSY while a callback is active. The opaque
driver context remains driver-owned and must outlive registration.

The registry provides a bounded registry-owned Ethernet RX queue. Hardware
drivers submit complete Ethernet frames through `pros_netdev_receive()`, which
copies the frame before returning; a network worker can drain frames through
`pros_netdev_dequeue()`. Frames are bounded to 14..1518 bytes. Queue overflow
returns ENOSPC and increments `rx_dropped`; an undersized dequeue buffer returns
the required length without consuming the frame. A successful stop or
unregister drops any queued frames and accounts them before device state is
cleared.

This is only the RX-ingress foundation. It does not create a physical Ethernet
adapter, DMA descriptor ring, RX interrupt/polling driver, Ethernet protocol
dispatch worker, or hardware-backed packet acceptance.

## Security boundary

The registry and broker do not automatically grant applications hardware
access. Kernel drivers remain trusted kernel code. User-mode driver isolation,
class-specific device capabilities, safe DMA/IOMMU mapping, interrupt and MMIO
mediation, and process-facing permission APIs remain future work.

Signed-driver enforcement is represented as policy metadata (SIGNED_REQ), while
cryptographic package verification and durable content-addressed package staging
remain separate package/security milestones. The current compatibility bundle
indexes an origin locator, version, hardware-ID match and verified content
SHA-256; it does not yet persist package bytes into the published rootfs or
install/activate runtime drivers. Track that lifecycle work in Issue #16.

The file-admission policy also distinguishes explicit local trust from
cryptographic signature verification: a locally trusted, valid package may be
admitted without a signature, but that policy result is not represented as
cryptographic signature proof. Compatibility matching still requires the
admission-backed VERIFIED state and active transaction boundary. Inconsistent
signature metadata (signature marked valid while no signature is present) is
treated as suspicious/quarantined rather than as verification evidence.

Compatibility package matching is additionally gated by an active verified
transaction state. Trust/evidence metadata in IDLE, INSPECTED, or ROLLED_BACK
state cannot make a package selectable; rollback therefore revokes driver
selection eligibility until a fresh admission and verification transaction is
completed.

## Bus integration

PCI enumeration can create device records using vendor, device, class, subclass
and programming-interface fields. Platform and virtual devices can use the same
registry without pretending to be PCI devices.

The current ATA PIO implementation remains the real block-device provider. It can
later be wrapped by this model without changing the pros_block_device filesystem
contract.

## Current hardware implementation boundary

The boot framebuffer backend and ATA PIO block-device provider exist. The
legacy PS/2 8042 keyboard path now registers as a native platform-bus
INPUT-class driver (`ps2-8042-keyboard`). It reuses the existing Set-1 decoder,
bounded input queue, and PIC IRQ1/vector 33 handler. Boot initializes the
queue first, then the driver manager probes/binds the controller after the
registry self-test. Probe rollback and remove mask IRQ1 and leave the first
8042 port disabled. A privileged PROSENJIT_SYS_INPUT_READ syscall can reserve,
copy and commit event batches to user memory; the default syscall policy denies
this syscall to ordinary processes and requires an explicit authorized grant.
A native desktop/application event consumer and physical keyboard injection
acceptance are not implemented by this milestone. The native BIOS QEMU marker
proves PS/2 driver bind, not physical key-injection delivery.

The USB configuration-descriptor layer can identify one boot-keyboard or
boot-mouse HID interface, and a separate bounded report decoder plus host tests
cover key/button/motion transitions. These are parsing/decoder foundations,
not a live USB HID driver: xHCI does not yet configure HID interfaces, schedule
interrupt-IN transfers, route reports into the input queue, or prove attach /
detach / reconnect. The xHCI MSC path is separate and must not be described as
generic HID support. Native NIC, AHCI/NVMe, audio and GPU acceleration drivers
are not yet claimed. There is no vendor Windows
or Linux kernel-driver binary execution. Every new driver must add an exact
hardware match, resource/interrupt/DMA ownership, lifecycle rollback/teardown,
and emulated or physical-device regression tests.

## Verification

`pros_driver_selftest()` additionally covers duplicate names, callback re-entry,
manager-reset rejection while entries are live, dependency-aware unregister,
device reference acquire/release and double-put rejection, driver/device
descriptor ownership, metadata mutation after registration, and failed-probe
rollback. The device broker and display self-tests exercise balanced pinned
lookups. These checks are part of the kernel self-test path; exact-head Build,
QEMU and Security CI must pass before this change is treated as integrated.

## User-mode driver isolation and compatibility-host target

**Status: planned architecture; not implemented by the foundational registry described above.**

The current registry/lifecycle foundation must not be confused with isolated driver execution. Driver code remains kernel-trusted unless and until the driver is hosted in a separately protected user address space and all hardware authority is brokered.

### Isolation contract

- Each user-mode driver/device service runs in its own process and address space, with private stacks, heap and resource limits.
- No driver receives a kernel pointer, unrestricted physical-memory mapping, another driver's memory, or implicit device authority.
- A device permission broker issues revocable, per-process, per-device grants with narrow READ/WRITE/CONTROL/MAP rights. Interrupt, MMIO, port-I/O, reset, power and DMA rights require separately defined authority.
- DMA buffers are pinned and validated, mapped through device-specific DMA APIs and IOMMU where available; use reviewed bounce buffers or deny DMA where isolation cannot be enforced.
- Shared memory is explicit, bounded, permissioned and revocable. It is not a substitute for DMA mapping.
- A driver-host crash must not corrupt kernel memory, other driver hosts, or unrelated processes.

Windows .sys and Linux .ko files remain kernel-driver formats, not ordinary user-space plugins. A future compatibility host needs a documented, version-specific ABI adapter and cannot simply load either binary as a userspace module.

### Supervisor, watchdog and recovery

A minimal trusted supervisor owns start/probe/stop/restart policy. Required behavior:
1. Enforce bounded startup, probe and I/O request deadlines.
2. Detect process exit, heartbeat failure, stuck requests and repeated faults.
3. Revoke capabilities, interrupt registrations, DMA mappings and shared-page mappings before teardown/restart.
4. Drain/cancel outstanding I/O and establish device quiescence before freeing buffers.
5. Apply bounded restart count/back-off; quarantine crash-looping drivers.
6. Reinitialize a device only through an authorized reset path.
7. Select a validated fallback driver or expose a degraded device-unavailable state.
8. Preserve structured, bounded health/audit diagnostics.

If DMA or interrupt quiescence cannot be proven, do not restart against possibly stale device activity. Quarantine the device and require a safe reset/recovery sequence.

### Generic fallback policy

Fallback is conditional on hardware support and a validated backend. It must never bind an unrelated driver merely to keep a device appearing online.

| Class | Preferred | Fallback/degraded behavior |
|---|---|---|
| Display | Native GPU/display | Firmware VBE/GOP or validated framebuffer; serial/headless recovery if unavailable |
| Storage | Native NVMe/AHCI | Supported ATA PIO or VirtIO block; otherwise device unavailable and preserve recovery path |
| Network | Native NIC | Supported VirtIO/generic backend; otherwise network offline while local OS continues |
| Keyboard/input | Native controller/HID | Supported generic USB HID or serial/firmware recovery console |
| Mouse | Native HID | Supported generic USB HID; otherwise disable pointer only |
| Graphics acceleration | Native GPU | Software rendering over framebuffer; reduced performance only |

Boot and service startup must use bounded timeouts. An unsupported device or failed optional driver must not hang the whole system. If no safe fallback exists, report the device unavailable and continue in a documented degraded mode whenever the device is not required to boot.

### Driver isolation acceptance gates

- Cross-process memory isolation and denied raw physical/MMIO access.
- Per-device capability grant/revoke tests, including revocation after driver death.
- DMA/IOMMU or bounce-buffer validation, teardown and stale-mapping tests.
- Interrupt unregister/quiescence and outstanding-I/O cancellation tests.
- Injected driver crash, hang, malformed message and restart-loop tests.
- Proof that another driver, kernel service and unrelated process continue functioning.
- Primary-driver failure/fallback selection tests for each supported device class.
- No fallback claim without a real emulated or physical device test.

These are future acceptance gates. They do not change the current implementation status or imply that generic USB HID, framebuffer, VirtIO network/block, NVMe or AHCI drivers are already available.
