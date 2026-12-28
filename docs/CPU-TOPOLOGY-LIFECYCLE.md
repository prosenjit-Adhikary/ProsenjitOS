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

## BSP/AP CPU feature contract

The BSP and each AP admitted by the current xAPIC startup path require the same
minimum architectural capabilities:

- CPUID basic leaf 1: MSR, PAE and local APIC.
- CPUID extended leaf 0x80000001: Long Mode and NX.
- The BSP decoder bounds standard and extended leaf use by their maximum-leaf
  values. Missing leaves decode as missing capabilities and cause a fail-closed
  BSP diagnostic with the missing-feature bitmask.
- The AP SIPI trampoline performs the equivalent checks before touching
  IA32_APIC_BASE and also verifies the observed APIC ID against its mailbox.
- CPUID x2APIC support is reported but is not required. Startup remains xAPIC
  only; x2APIC-mode APIC-base state is rejected.
- No Intel product tier, family, model or microarchitecture is hard-coded.
  i5/i7 compatibility is determined by architectural capabilities, not the
  marketing name. QEMU results are not physical-hardware certification.
- Each logical CPU first verifies the CPUID vendor string is GenuineIntel,
  then samples CPUID.07H:EDX[15] and, only when hybrid is reported and leaf
  1AH is advertised, CPUID.1AH:EAX[31:24] plus the 24-bit native model ID. BSP and AP store this metadata in their own
  CPU-local record; AP metadata is sampled before ONLINE. Intel Core (40H) and
  Intel Atom (20H) are identification labels, not a performance guarantee or
  SMT-topology description. Other vendors, unknown core types, and absent
  leaves remain informational and never block boot or AP admission.
- The scheduler remains topology-neutral in this slice: it does not yet
  prioritize P-cores, park E-cores, or consume HFI/Thread Director feedback.
  Those are later optional scheduling policies.

## Explicit non-claims

Those were non-claims of the original topology foundation, not of the current staged PR stack. AP INIT/SIPI, private descriptors/GS, xAPIC local timers, READY-to-ONLINE admission, run-queue/process/IPC/allocator/paging synchronization and remote TLB shootdown/ACK are now implemented and pass the exact four-vCPU UEFI QEMU boot gate. The stack is still unmerged; hot-plug/removal, x2APIC, higher-vCPU scale and exhaustive race/physical-hardware validation remain outstanding.
