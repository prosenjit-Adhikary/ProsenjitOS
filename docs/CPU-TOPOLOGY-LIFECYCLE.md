# CPU Topology and Lifecycle Foundation

## Current AP startup integration — 2026-12-27 (staged PR stack)

The initial topology/lifecycle foundation described below has since been extended by the staged SMP implementation (#902–#948). The validated UEFI/OVMF four-vCPU path now:

- Converts validated MADT xAPIC entries into BSP + three AP candidates; unsupported x2APIC candidates are rejected rather than truncated.
- Reserves a low-memory SIPI trampoline/mailbox page and validates each AP's identity, private architecture resources, stack bounds and C-entry contract.
- Sends bounded unicast INIT/SIPI, requires AP-private GDT/TSS/IDT and kernel GS initialization, and distinguishes mailbox/runtime READY from ONLINE.
- Publishes ONLINE only after the BSP's admission checks, including final bootstrap-stack timer/EOI proof. Each AP then schedules a distinct process-owned worker.
- Verifies AP-local periodic timer/EOI, four serialized reschedule IPI rounds, and four live remote TLB shootdown/ACK/owned-page-reclaim rounds.
- Runs a bounded CPL3 timer-preemption regression with a spare queued process worker and a process-local handoff counter.

On exact code head `fa83e5caec5f5f834aaf60c7671d3cb2fd215976`, GitHub Build/Boot and Security Architecture both passed. This proves the four-vCPU QEMU boot-time baseline only. It does not prove x2APIC, CPU hot-plug/removal, higher-vCPU scalability, physical hardware, or exhaustive late-ACK/process-teardown races. The PR stack is still open and requires review and ordered merge.



This slice converts an already-validated MADT CPU snapshot into a bounded candidate list and provides an atomic lifecycle state machine for those candidates.

## Topology admission

- Disabled processors are omitted; enabled and online-capable processors are candidates.
- Exactly one BSP must be present and enabled.
- Duplicate processor UIDs and APIC IDs are rejected, including duplicates in disabled records.
- Reserved MADT processor flag bits and malformed x2APIC indicators are rejected.
- xAPIC IDs must fit in 8 bits. x2APIC candidates are accepted only when the caller explicitly reports support.
- Failed conversion leaves the caller's output unchanged.

## Lifecycle policy

The state sequence is:

`DISCOVERED -> STARTING -> READY -> ONLINE -> STOPPING -> OFFLINE`

A failed AP startup may transition `STARTING -> FAILED` or `READY -> FAILED` before ONLINE. Atomic compare/exchange permits only one concurrent caller to claim a transition. The observed APIC ID must match the candidate before publishing `ONLINE`; READY never contributes to online_count. The BSP remains the bootstrap authority and cannot enter the ordinary stop path.

## Explicit non-claims

Those were non-claims of the original topology foundation, not of the current staged PR stack. AP INIT/SIPI, private descriptors/GS, xAPIC local timers, READY-to-ONLINE admission, run-queue/process/IPC/allocator/paging synchronization and remote TLB shootdown/ACK are now implemented and pass the exact four-vCPU UEFI QEMU boot gate. The stack is still unmerged; hot-plug/removal, x2APIC, higher-vCPU scale and exhaustive race/physical-hardware validation remain outstanding.
