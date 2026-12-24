# USB Hotplug Runtime — Implementation Gates

Status: **not implemented**. Source audit updated 2026-12-22 against canonical GRUB/ACPI integration PR #831 head `2f802cffc8ec41e541310570c79090f60c75d435` and bounded MADT parser PR #687 synchronized head `dbf95d04ed397323a117cb4ea569195c732b9212`. Both remain open/unmerged; technical review comments are recorded, and merge is dependency/approval gated; this document does not claim `main` contains their changes. It is a design and verification boundary, not a completion claim.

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
- The existing timer path is PIC/PIT based: pic_init_for_timer() unmasks IRQ0 only, isr32 dispatches the timer and acknowledges the master PIC with pic_eoi_master(), and IDT vector 32 is the PIT gate. The syscall gate remains vector 128.
- The PS/2 keyboard path is a separate legacy IRQ1/vector 33 route: `isr33` calls `pros_ps2_keyboard_irq()`, the handler drains the controller byte into the bounded input queue and sends master-PIC EOI, and initialization unmasks IRQ1. This is not xHCI MSI/MSI-X or IOAPIC delivery.
- The PCI layer already implements bounded conventional capability-chain traversal and read-only MSI/MSI-X capability discovery through pci_find_capability() and pci_get_interrupt_capabilities(). This only reports capability metadata; it does not program MSI message address/data, MSI-X table entries, masks, or enable device interrupts. Do not reimplement capability discovery.
- ACPI MADT parsing now exists in PR #684, and PR #687 wires the existing parser into the boot path to retain validated CPU, IOAPIC, and interrupt-source-override topology. These stacked PRs remain unmerged. No local-APIC enablement, IOAPIC register access/routing, APIC vector allocation, or APIC EOI path is implemented.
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
   - Reuse the existing read-only MSI/MSI-X capability parser. Implement safe device interrupt configuration only after APIC/vector/EOI infrastructure exists, including BAR bounds, table mapping, mask sequencing, rollback, and readback.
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

Implement and test local-APIC/IOAPIC initialization, vector ownership, EOI, masking, and GSI routing; reuse the existing PCI capability-discovery code and add only the missing safe MSI/MSI-X programming path. Do not set
`USBCMD.INTE` or `IMAN.IE` until the complete vector, handler, EOI, and
worker-notification path is live and verified.
