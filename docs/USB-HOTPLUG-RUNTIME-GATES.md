# USB Runtime Completion Gates

**Last source audit:** 2026-12-01  
**Audited branch:** `main`  
**Status:** Boot-time USB 2.x xHCI + single-device USB Mass Storage path is implemented in source; runtime hotplug, general USB class support, and physical-device validation are not complete. This document distinguishes source implementation from verified runtime evidence.

## 1. Existing implementation — preserve; do not reimplement

### xHCI host controller and DMA

- PCI xHCI controller classification and bounded BAR/MMIO probing.
- xHCI capability parsing, legacy ownership handoff and SMI disable.
- Bounded halt/reset and controller ownership checks.
- DMA resource allocation, validation, controller programming and persistent ownership pinning.
- DCBAA, command ring, event ring, ERST, scratchpad allocation, and transfer-ring foundations.
- Polling-mode No-op command completion; the bootstrap deliberately keeps xHCI interrupts disabled.
- Root-port reset, Enable Slot, Address Device, device-descriptor retrieval, and MSC bulk endpoint setup for the current bootstrap path.
- Event-ring acknowledgement, transfer-event decoding, serialized bounded port-event polling, and coalesced pending-port notification.
- Extensive fault-injection and resource-exhaustion regression functions in the xHCI/PCI/USB sources.

### USB Mass Storage and storage path

- USB descriptor parsing/validation and MSC interface selection.
- Bulk-Only Transport (BOT), SCSI INQUIRY / READ CAPACITY and block read/write/flush transport.
- MSC block-device registration in the kernel block-device registry.
- Kernel boot path invokes a USB FAT32 persistence test after MSC initialization.
- Safe ownership/pinning rules prevent releasing DMA memory while the controller may still reference it.
- MSC detach API exists, but no runtime xHCI disconnect consumer currently invokes it.

**Important correction to older roadmap wording:** the current `kernel/kernel.c` boot path does more than merely detect xHCI. It resets a connected root port, enables/address a slot, reads the device descriptor, configures an MSC interface and bulk endpoints, initializes BOT/SCSI, registers the MSC block device, and invokes the USB FAT32 persistence test. This is a boot-time, single-device bootstrap path; it is not general USB runtime support and does not establish physical-device validation by itself.

## 2. Existing related foundations — partial, not end-to-end

- `kernel/pci.c` and `kernel/include/pci.h` parse PCI MSI and MSI-X capability metadata read-only. They do not enable MSI/MSI-X, allocate vectors, program APIC destinations, or establish EOI/routing.
- `kernel/thread.c` provides kernel-owned thread objects, stacks, run-queue, block/wake, and scheduler foundations. It is not evidence that a persistent USB worker is started or that all timer/CPL3 preemption and wait/wakeup requirements for it are complete.
- `pros_xhci_poll_port_events()` and `pros_xhci_take_pending_port_change()` provide bounded event collection primitives. They currently have no long-lived runtime consumer.
- The event ring has a single-consumer ownership rule: the port-event pump must never discard command/transfer completion TRBs owned by transaction waiters.

## 3. Missing USB functionality

| Missing item | Required outcome | Dependency / acceptance |
|---|---|---|
| Platform interrupt delivery | ACPI MADT/APIC discovery, local APIC setup, IOAPIC routing, vector allocation, EOI/masking, safe fallback | Dedicated APIC/interrupt tests; do not enable xHCI interrupts before the complete path is verified |
| PCI MSI/MSI-X programming | Mask, program, read back, enable, rollback and disable safely | Use existing read-only capability parser; add config-space/MMIO bounds and fault-injection tests |
| xHCI interrupt path | Bounded ISR acknowledges/records notification only; no enumeration or storage I/O in ISR | Fake-register tests and QEMU interrupt delivery tests |
| Worker notification | Race-free interrupt-safe event notification and wait/wakeup | Prove no lost wakeup across check/block; bounded worker stack and clean shutdown |
| Persistent USB worker | Single event-ring consumer in thread/task context | Worker start, idle sleep, wake, shutdown and failure recovery tests |
| Runtime connect/enumeration | Handle root-port events, enumerate a newly attached device, and bind supported class | Device/port/slot generation tracking; current bootstrap supports one device slot only |
| Runtime disconnect | Stop new I/O, cancel/wait for in-flight transactions, stop endpoints/slot | Bounded xHCI commands; timeout/failure paths must retain DMA allocations |
| MSC detach and media removal | Quiesce block I/O, unregister block device, release VFS/partition/mount references safely | Refcount and active-I/O drain tests; never detach merely because CCS cleared |
| Reconnect | Fresh slot/endpoint state and generation; reject stale completions | Connect/disconnect/reconnect and stale-TRB regression |
| USB 3.x | Supported SuperSpeed port reset/link-state and enumeration path | Separate protocol/link-state work; current source comment explicitly defers USB 3.x reset |
| Multiple devices/controllers | Bounded device-slot pool and independent controller/event ownership | Current device slot is singular; no multi-device support claim |
| Non-MSC classes | HID keyboard/mouse, CDC-ACM serial, Hub class | TinyUSB may be reused selectively only after a ProsenjitOS xHCI HCD adapter and OSAL/task integration are proven |
| Physical hardware validation | Actual device enumeration, sustained I/O, unplug/replug, DMA stress | QEMU/mock tests are not a substitute |

## 4. Open-source reuse decision

### TinyUSB

Upstream: https://github.com/hathach/tinyusb  
License: upstream `src/` is MIT; verify SPDX and notices for every selected file and any dependencies before vendoring.

- Candidate reuse: host class drivers for HID, CDC-ACM, and Hub, after feasibility and license audit.
- Required integration: implement TinyUSB's host-controller HCD contract over the existing ProsenjitOS xHCI transfer/endpoint APIs, plus a ProsenjitOS OSAL/task/event adapter.
- Do not import or enable an upstream MCU controller driver; do not replace the native xHCI controller.
- Do not enable TinyUSB MSC by default: ProsenjitOS already has a native BOT/SCSI MSC implementation and block-device path.
- Do not copy the whole repository blindly. Pin an exact upstream commit, compile only selected `src/host`, common, class, and required OSAL sources, and record per-file provenance.
- TinyUSB host class callbacks/task processing must run outside interrupt context. Transfer buffers must remain valid until completion.

TinyUSB HCD/API references:
- https://docs.tinyusb.org/en/latest/reference/class/host.html
- https://github.com/hathach/tinyusb/blob/master/src/host/hcd.h

### Interrupt-controller reference code

No APIC implementation has been selected or approved for import. Evaluate maintained, license-compatible x86_64 OS/firmware sources as references first. Do not copy a foreign kernel's scheduler, process model, device manager, or kernel lifetime machinery. The interrupt-controller code must fit ProsenjitOS's existing IDT, PCI configuration, physical/virtual memory, and native thread boundaries.

## 5. Required implementation order

1. **Reconcile and stabilize existing bootstrap.** Preserve xHCI, MSC, DMA, and block registration; run current exact-head tests and inspect the USB FAT32 persistence result.
2. **Interrupt delivery foundation.** Implement/test ACPI MADT discovery, LAPIC/IOAPIC, vector/EOI/masking and PCI MSI/MSI-X programming. Keep xHCI interrupts disabled until complete.
3. **Worker and event notification.** Prove wait/wakeup race freedom and scheduler/lifetime requirements. Add a persistent supervisor-owned worker with bounded stack and shutdown.
4. **Runtime root-port lifecycle.** Add generation-safe connect and enumeration for the supported subset.
5. **Safe disconnect.** Stop I/O admission, drain references, stop endpoint/slot, prove DMA quiescence, unregister block device, and only then release resources.
6. **Reconnect and stress.** Add stale-event protection and deterministic failure-injection tests.
7. **TinyUSB class integration.** Only after HCD feasibility: add HID, then CDC-ACM, then hubs in separate PRs. Preserve native MSC.
8. **USB 3.x and multi-device expansion.** Separate milestones with explicit acceptance criteria.
9. **Physical validation.** Test multiple real controllers/devices and unplug/replug/DMA stress.

## 6. Mandatory regression matrix

- Exact-head kernel build with `-Wall -Wextra -Werror`.
- Existing PCI, xHCI, DMA, descriptor and MSC self-tests.
- Build/boot ISO QEMU and native BIOS QEMU.
- Security architecture workflow.
- Fault injection: vector allocation, MSI/MSI-X programming/readback, interrupt acknowledgement, event queue full, worker wakeup, command timeout, endpoint halt/stop failure, DMA ownership uncertainty, block I/O in flight, unregister failure, stale completion, reconnect rollback.
- End-to-end storage: USB MSC -> block registry -> partition discovery -> FAT32/exFAT provider -> VFS file I/O -> safe unmount/removal.
- Physical hardware tests for real unplug/replug and sustained DMA; never infer these from QEMU.

## 7. Non-claims

As of this audit, do not claim:
- runtime USB hotplug/disconnect/reconnect;
- xHCI interrupt-driven operation;
- safe DMA release after physical unplug;
- USB 3.x/SuperSpeed;
- multiple simultaneous devices or hubs;
- HID/keyboard/mouse or CDC serial support;
- physical USB device compatibility verified.

The boot-time xHCI/MSC/FAT32 source path and the existing self-tests are valuable completed foundations. The missing runtime and class-support gates must be implemented incrementally without replacing them.
