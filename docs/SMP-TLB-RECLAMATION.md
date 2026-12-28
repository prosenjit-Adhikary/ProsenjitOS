# SMP address-space TLB reclamation boundary

Updated: 2026-12-26

## Unmap protocol

Address-space unmap serializes the page-table edit with the address-space residency lock. It clears the leaf PTE and performs local INVLPG, detaches newly empty user page-table levels, and keeps the mapped physical frame, any owned-page record, and detached table pages in a pending-unmap record.

The sender snapshots the active CPU mask while the address-space lock is held, publishes one generation-tagged request per remote resident CPU, sends the reserved LAPIC TLB vector, and waits for the matching ACKs. The receive path performs INVLPG before publishing that generation's ACK.

## Timeout and retry

A timeout or ambiguous ICR result is not cancellation. The pending record retains every physical resource that could still be reachable through a stale translation. A later unmap retry or address-space destroy resumes the original per-target generations. It never creates a replacement generation while an older IPI may still arrive. A retry is currently restricted to the original initiating CPU: switching the retry owner would make that caller one of the old ticket's remote targets and could deadlock while waiting for its own IPI. A future ownership-transfer protocol must explicitly retire or re-target that ticket before allowing another CPU to reap it.

Mapping the same virtual address is rejected while its previous unmap is quarantined. Page frames, empty PT/PD/PDPT pages, and ownership metadata are reclaimed only after the barrier completes. Address-space destroy refuses to destroy the root while pending unmaps remain or while any CPU still has the address space resident.

## Deliberate limits

- Address-space mapping remains restricted to a single resident CPU until map-publication rollback and concurrent mapping ownership are designed and tested.
- Usercopy fault-recovery state is still global in the current branch; it must become per-CPU before concurrent usercopy/process execution is enabled.
- AP startup and scheduler participation remain disabled. This integration does not enable APs or certify SMP scheduling.
- If a target is permanently unavailable, resources remain quarantined and process/address-space teardown fails closed. This is intentional; leaking temporarily is safer than reusing memory still reachable through a stale TLB.
- Exact-head Build/Boot, Security Architecture, both QEMU boot modes, timeout/retry regression coverage, and multi-vCPU runtime stress are separate acceptance gates. No physical-hardware validation is claimed.

The sender rejects xAPIC destination ID 0xFF. That ID encodes broadcast delivery, not a physical unicast target, and must never enter the per-target ACK barrier.
