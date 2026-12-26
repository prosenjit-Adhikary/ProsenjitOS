# CPU Topology and Lifecycle Foundation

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

`DISCOVERED -> STARTING -> ONLINE -> STOPPING -> OFFLINE`

A failed AP startup may transition `STARTING -> FAILED`. Atomic compare/exchange permits only one concurrent caller to claim a transition. The observed APIC ID must match the candidate before publishing `ONLINE`. The BSP remains the bootstrap authority and cannot enter the ordinary stop path.

## Explicit non-claims

This foundation does not send INIT/SIPI, install per-CPU GDT/IDT/TSS or GS state, route interrupts, online an AP, or place APs in scheduler run queues. It does not provide SMP-safe scheduler/process/IPC/allocator behavior or remote TLB shootdown. APs remain offline from production scheduler participation until those separate gates are implemented and validated.
