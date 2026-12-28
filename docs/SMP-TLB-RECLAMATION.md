# SMP address-space TLB reclamation boundary

Updated: 2026-12-28

## Unmap protocol

Address-space unmap serializes the page-table edit with the address-space residency lock. It clears the leaf PTE and performs local INVLPG, detaches newly empty user page-table levels, and keeps the mapped physical frame, any owned-page record, and detached table pages in a pending-unmap record.

The sender snapshots the active CPU mask while the address-space lock is held, publishes one generation-tagged request per remote resident CPU, sends the reserved LAPIC TLB vector, and waits for the matching ACKs. The receive path performs INVLPG before publishing that generation's ACK. Duplicate/stale delivery is EOI'd but does not repeat the owning INVLPG/ACK transaction.

## Timeout, ambiguous delivery and retry

A timeout or ambiguous ICR result is not cancellation. The pending record retains every physical resource that could still be reachable through a stale translation. A later retry resumes the same per-target generations; it never creates a replacement generation while an older IPI may still arrive. The original initiator and target set stay attached to the ticket. A retry executing on a CPU that is itself one of the old ticket's targets handles that target's outstanding generation locally rather than sending an IPI to itself.

Mapping the same virtual address is rejected while its previous unmap is quarantined. Page frames, empty PT/PD/PDPT pages, and ownership metadata are reclaimed only after the barrier completes. Address-space destroy refuses to destroy the root while pending unmaps remain or while any CPU still has the address space resident.

## Usercopy range pins

The current synchronous usercopy path calls `address_space_pin_user_range()` before copying and `address_space_unpin_user_range()` afterwards. Pin validation and the aggregate `user_range_pins` count are protected by the address-space lock. Unmap and address-space destroy refuse to mutate/free the address space while this count is nonzero. Usercopy fault-recovery state is CPU-local, read through the validated current CPU-local record.

This is an address-space-wide synchronous range pin, not a per-page asynchronous pin or DMA ownership API. Future asynchronous I/O/DMA must introduce explicit page-level ownership before retaining user buffers beyond the synchronous copy.

## SMP runtime verification

PR #954 is stacked on #953 and remains unmerged from `main`. Its exact code head `b2e2a0f79a3a884b707dea2ae807aad44bba1aaf` passed Build/Boot run [52249237323](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/52249237323) and Security Architecture run [52249237304](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/52249237304).

UEFI/OVMF with four vCPUs (BSP + three APs) verifies:
- AP-local periodic timer/EOI and scheduler admission on all three APs.
- Four reschedule-IPI fanout/EOI rounds.
- Four remote TLB shootdown/ACK/owned-page-reclaim rounds, with the active CPU mask including all four CPUs.
- Cross-CPU blocked CPL3 IPC wake/resume.
- A disposable process resident on all APs can be exited and reaped only after remote current-process references, pending thread acquire/release slots, and deferred kernel-stack/RSP0 ownership drain.

The Native BIOS QEMU boot passes its boot milestones, but this firmware path currently provides no trusted ACPI RSDP to the kernel; AP startup is skipped. That result is not an SMP-runtime proof.

## Remaining limits

- User mapping changes are restricted to a single resident CPU until map-publication rollback and concurrent mapping ownership are designed and tested. Remote unmap uses the TLB barrier described above.
- x2APIC, CPU hot-plug/stop, >4-vCPU stress and physical-hardware SMP remain unverified.
- Multi-CPU teardown is runtime-tested by a bounded four-vCPU boot fixture; long-running randomized process/thread exit stress and injected permanent AP failure during teardown remain additional hardening work.
- A permanently unavailable TLB target keeps resources quarantined and teardown fails closed. Reusing memory while a stale translation may remain reachable is never permitted.

The sender rejects xAPIC destination ID 0xFF. That ID encodes broadcast delivery, not a physical unicast target, and must never enter the per-target ACK barrier.
