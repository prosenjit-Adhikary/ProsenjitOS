# USB Hotplug Runtime — Implementation Gates

Status: **not implemented**. This document records a source audit of `main` at
`97b52742fa8647bca3d359515ac89cca2715322f` (2026-11-13). It is a design
and verification boundary, not a completion claim.

## Verified current state

- `pros_xhci_poll_port_events()` is a bounded, fail-fast event-ring consumer.
  It takes the shared event lock, peeks before dequeue, consumes only Port
  Status Change Events, records coalesced port IDs, and leaves command/transfer
  completion TRBs queued for their transaction owners.
- `pros_xhci_take_pending_port_change()` atomically consumes one coalesced
  port-change bit. The current source search found no runtime caller.
- `pros_xhci_program_interrupter_disabled()` deliberately leaves
  `IMAN.IE` clear. The No-op command bootstrap explicitly uses polling mode
  and leaves `USBCMD.INTE` clear.
- The kernel PIC setup unmasks only IRQ0. The IDT currently installs the PIT
  timer gate at vector 32 and the syscall gate at vector 128; there is no
  xHCI MSI/MSI-X, IOAPIC, or local-APIC interrupt delivery implementation in
  the current source tree.
- The boot-time xHCI path enumerates a connected device and publishes a
  persistent MSC owner. It does not start a long-lived event worker or call
  the port-event polling primitive after boot enumeration.
- `pros_usb_msc_detach()` exists, but no xHCI port-disconnect event consumer
  invokes it. A safe detach must not free DMA-visible memory merely because a
  port-change bit was observed.

## Required implementation order

1. **Interrupt delivery foundation**
   - Establish and validate the platform interrupt-controller model (APIC
     discovery/enablement, vector allocation, EOI, masking, and routing).
   - Add PCI MSI/MSI-X capability parsing and safe device interrupt
     configuration, including rollback and readback.
   - Add a dedicated xHCI interrupt entry path that only records bounded
     notification state and acknowledges the interrupt correctly. It must
     not perform enumeration, block-device operations, or teardown in IRQ
     context.
2. **Worker notification and scheduling**
   - Define a race-free event/wait primitive with interrupt-safe waiter
     registration and wakeup; prove no lost wakeup across the check/block
     boundary.
   - Start a supervisor-only worker with a bounded stack and explicit
     shutdown/lifetime ownership. The worker must sleep when idle and must
     not busy-loop or poll from the timer IRQ.
   - Verify timer preemption, blocked-worker wakeup, failed-switch rollback,
     worker exit, and safe reaping under QEMU.
3. **Runtime event consumption**
   - Serialize the single event-ring consumer with command/transfer
     transaction owners. A port event must never cause a command or transfer
     completion TRB to be discarded.
   - Resolve root-port, slot, endpoint, and MSC ownership before changing
     device state. Coalesced notifications must be drained without losing a
     concurrent producer update.
4. **Disconnect and DMA quiescence**
   - Stop new MSC I/O admission before teardown and wait for all in-flight
     requests/references to drain.
   - Stop/disable endpoint and slot activity using bounded xHCI commands;
     prove controller ownership of every posted TD has ended before releasing
     any transfer ring, bounce buffer, context, event ring, or other DMA object.
   - If completion or halt state is uncertain, poison the path and retain DMA
     allocations. Never guess that DMA has stopped.
   - Unregister the block device and release mounts/VFS references only after
     transport I/O and outstanding filesystem users are quiescent.
5. **Reconnect and regression evidence**
   - Re-enumerate the same port with fresh slot/endpoint state and fresh
     generation ownership; reject stale completions from the prior device.
   - Add deterministic tests for connect/disconnect/reconnect, duplicate and
     coalesced port events, event-ring contention, in-flight I/O, failed stop,
     timeout, stale completion, and every teardown rollback boundary.
   - Require exact-head Build, ISO QEMU boot, native BIOS QEMU boot, and
     Security architecture checks. QEMU/mock tests do not replace physical
     controller hotplug and DMA stress evidence.

## Explicit non-claims

The current implementation is **not runtime USB hotplug**. PR #591/#595
provide bounded polling and event-lock regression coverage only. Kernel-owned
thread support (#592–#594) is a prerequisite, not a persistent worker or
interrupt-notification implementation. No disconnect/reconnect, controller
DMA-quiescence, physical-device hotplug, or SMP-safety completion is claimed.

## Next safe engineering milestone

Implement and test the platform interrupt-controller and PCI MSI/MSI-X
foundation independently before enabling xHCI interrupts. Do not set
`USBCMD.INTE` or `IMAN.IE` until the complete vector, handler, EOI, and
worker-notification path is live and verified.


## Progress — ACPI ISA interrupt-source resolution

- Added a pure resolver for the MADT ISA Interrupt Source Override records. Identity-mapped ISA IRQs default to active-high, edge-triggered; explicit MPS INTI polarity/trigger flags are decoded and reserved encodings fail closed.
- MADT parsing now rejects non-ISA override buses and ISA source IRQ values outside 0–15, as required by ACPI.
- This is routing-metadata preparation only. It does not prove GSI coverage by an I/O APIC, map/program APIC registers, enable local APIC delivery, configure MSI/MSI-X, or enable xHCI interrupts.
- Focused host tests cover identity mapping, IRQ0-to-GSI2, conforming defaults, explicit flags, reserved bits, duplicate records, malformed source/bus, and output clearing.


## Progress — IOAPIC GSI range validation

- Added a pure GSI resolver that accepts the maximum-redirection-entry value read from each IOAPIC version register, in MADT order. It derives inclusive GSI ranges and validates the complete set before resolving a GSI to an IOAPIC index and pin.
- Rejects overlapping ranges, 32-bit GSI range overflow, duplicate IOAPIC IDs/MMIO addresses, unaligned/zero MMIO addresses, mismatched hardware metadata, and uncovered GSIs.
- A maximum-redirection-entry value of zero is correctly treated as one pin; 255 is 256 pins.
- This helper does not read the version register, map MMIO, program redirection entries, enable the local APIC, or switch away from PIC mode. Callers must obtain the metadata from a safely mapped IOAPIC.
- Host tests cover first/last boundaries, adjacent ranges, gaps, overlaps, overflow, one-entry controllers, duplicate identities, invalid addresses, and fail-closed arguments.


## Progress — local xAPIC metadata inspection

- Added a bounded read-only xAPIC MMIO metadata helper for local APIC ID,
  version, and maximum-LVT fields. It proves the complete 4-KiB physical page
  is reserved, maps the register window uncached, and unmaps every successful
  mapping.
- Boot integration is gated by IA32_APIC_BASE: global APIC enable must already
  be set, x2APIC mode must be clear, and the MSR base must match the MADT
  address. No APIC enable, mode transition, EOI, vector routing, or interrupt
  redirection is performed.
- Host regressions cover metadata decoding, reservation, mapping lifetime,
  map failure, and unaligned addresses. This is metadata inspection only,
  not APIC interrupt-controller bring-up or SMP support.


## Progress — HID descriptor ordering hardening (2026-12-18)

- The boot-keyboard configuration parser now rejects an interrupt endpoint that appears before its required HID class descriptor.
- Added a malformed configuration regression with endpoint-before-HID ordering; the parser must fail closed and leave endpoint/report selection empty.
- This is descriptor validation only. It does not configure a USB device, fetch its report descriptor, create an xHCI interrupt-IN transfer, deliver physical keyboard input, or change the USB hotplug/interrupt-delivery status.


## Progress — boot-keyboard report reserved-field validation (2026-12-18)

- The 8-byte boot-report decoder now rejects nonzero reserved modifier bits (6–7) and a nonzero reserved byte.
- The output structure is cleared before report validation, so malformed reports cannot leave stale key/modifier state in the caller.
- Self-tests cover both reserved-field violations and verify cleared output. This is report decoding hardening only; it does not establish physical USB input delivery.
