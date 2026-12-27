# CPU-Local Storage, Descriptor Preparation and GS State

## Current staged SMP status — 2026-12-27 (PR stack #933–#948)

> This section supersedes the first-BSP-only status statements retained in the historical implementation notes below. The implementation is present on an open, stacked feature branch and has not yet been merged to `main`.

- The BSP and three xAPIC APs have private per-CPU CPU-local records, descriptor state and kernel stacks. Each AP loads its private GDT/TSS/IDT, establishes and verifies kernel GS state, initializes its LAPIC timer and completes READY before the BSP admits it ONLINE.
- `kernel_cpu_current_kernel_stack_top()` validates the executing CPU's RSP0 against that CPU's prepared TSS. The legacy boot-TSS setter is BSP-only; AP scheduler transitions update only the AP-private TSS.
- Scheduler publication tracks the executing CPU's current thread/process and per-thread FS/GS state. Shared run-queue access is serialized; process/object/IPC/allocator/paging/TLB lifetime protections are provided by the stacked SMP prerequisite PRs.
- AP-local periodic timer/EOI, four reschedule-IPI fanout rounds, and four remote TLB shootdown/ACK/owned-page-reclaim rounds passed on UEFI/OVMF with four vCPUs (BSP + three APs).
- The bounded CPL3 boot-time regression now queues a spare process worker after AP admission and verifies real scheduler handoffs with both a global atomic count and an aligned process-local user-memory counter. UEFI recorded two verified user-to-user handoffs in each counter. This is a boot test, not a claim that all production application-spawn paths are SMP-ready.
- Exact code head `fa83e5caec5f5f834aaf60c7671d3cb2fd215976`: Build/Boot and Security Architecture workflows both passed, including ISO, UEFI four-vCPU and Native BIOS boot tests.

**Remaining limits:** x2APIC is not supported; x2APIC candidates fail closed. Native BIOS currently lacks a trusted RSDP handoff and therefore does not exercise AP startup. No CPU hot-plug/stop path, higher-vCPU scalability proof, physical-hardware validation, or fault-injected delayed/ambiguous TLB-ACK and concurrent teardown stress is claimed. The PR stack still requires review and ordered integration.

This current-main dependency chain builds on CPU topology/lifecycle (#885) and CPU-local/GDT/TSS descriptor preparation (#886). The BSP CPU-local registry is now initialized during boot; APs remain offline.

## Canonical ownership

- cpu_topology.* owns bounded MADT-derived topology plus a one-CPU fallback when firmware topology is unavailable or unsupported.
- cpu_runtime.* owns CPU lifecycle state. The BSP is boot authority; APs become ONLINE only after private-resource validation, C-entry READY, final-stack timer/EOI proof and BSP admission.
- cpu_local.* owns cache-line-aligned per-CPU records and validated registry lookup.
- cpu_arch.* owns memory-resident private GDT/TSS construction and validation. The AP startup path loads each AP's private GDT/TSS/IDT before READY; the BSP retains its boot descriptor path.
- segment_state.* owns privileged FS_BASE/GS_BASE/KERNEL_GS_BASE transitions and per-thread save/restore.
- user_segment_state.h validates user FS/GS bases. User values are restricted to zero or the lower canonical range beginning at 1 GiB, keeping them disjoint from the identity-linked kernel range.
- kernel_cpu.h exposes validated current-CPU accessors. AP stack/TSS updates are CPU-local; writes to the legacy boot TSS remain BSP-only.

## Boot and GS contract

- The 64-bit entry path clears IA32_FS_BASE, IA32_GS_BASE and IA32_KERNEL_GS_BASE before the IDT is loaded and clears CR4.FSGSBASE.
- After ACPI discovery, boot builds topology from the MADT only when the BSP xAPIC identity is provable; otherwise it constructs a BSP-only fallback. It never invents APs.
- The BSP CPU-local record is validated and receives the current bootstrap/RSP0 and IST stack tops. The existing cpu_security_init path sets the active bootstrap TSS RSP0, IST1/2/3 at architectural offsets 36/44/52, and I/O-map base 104 before LTR. A private GDT/TSS descriptor image is prepared and validated but not loaded.
- The kernel then disables CR4.FSGSBASE again with readback, sets IA32_GS_BASE to the exact BSP CPU-local pointer, sets IA32_KERNEL_GS_BASE and IA32_FS_BASE to zero, and verifies all MSRs.
- First CPL3 entry executes SWAPGS. CPL3 syscall, timer and keyboard entry/exit paths conditionally SWAPGS based on the saved CS. Exception/NMI entry uses a paranoid GS_BASE classifier so an NMI in either side of the SWAPGS/IRET transition window temporarily enters with kernel GS and restores the interrupted GS side.
- NMI dispatch is lock-free and does not allocate, block, log to serial, or enter the ordinary exception re-entrancy guard.
- Scheduler publication saves the outgoing thread's FS_BASE/user GS base and loads the incoming thread's values while local interrupts are disabled. It mirrors current_thread in the scheduler and current_process through process_set_current(), which serializes CR3 and process publication under local IRQ exclusion. RSP0 changes update the active bootstrap TSS and the prepared per-CPU TSS metadata under local IRQ exclusion. Detaching the current thread saves its values and clears FS_BASE/KERNEL_GS_BASE before publishing no current thread.
- CPL3 syscall entry validates that active FS/GS state matches the current thread. The CPL3 exit path verifies kernel GS/FS restoration and that at least one user syscall entry was observed.

## Timer limitation

The timer ISR preserves the complete saved GPR frame: its no-switch path skips only the synthetic vector/error words (add rsp, 16) before restoring RAX. The source-invariant test rejects the former 24-byte cleanup, which discarded saved RAX. The earlier closed CPL3 timer-preemption gate is historical; the staged SMP branch enables IF only for a bounded boot-time CPL3 regression after AP admission and verifies at least two real user-to-user handoffs. This does not enable a general production user-thread launch API.

## Explicit non-claims

The original BSP-only slice did not make scheduler run queues, current-thread/process registries, IPC wait queues, process/thread reclamation, allocators, or address-space/TLB operations SMP-safe. The subsequent staged PR chain adds IRQ-safe run-queue/registry/IPC/object/PMM/paging synchronization, per-CPU usercopy fault recovery, AP READY/ONLINE admission, remote TLB shootdown/ACK/reclamation, and AP-local timer/EOI. Those components passed their exact-head CI gates in the current branch ancestry, but the full stack remains unmerged and is not an exhaustive concurrency proof. x2APIC, CPU hot-plug/removal, higher-vCPU stress and physical hardware remain out of scope.

## Validation

- Host tests cover CPU topology fallback, CPU-local registry alignment/identity, GDT/TSS descriptor construction, user segment-base policy, and FS/GS transition/save/restore model.
- Assembly source invariants cover early firmware MSR clearing, syscall/timer/keyboard SWAPGS, paranoid exception/NMI entry/exit, and the timer no-switch GPR frame.
- QEMU ISO and Native BIOS runs must validate the exact PR head, including CPL3/IPC and ProsenjitFS boot diagnostics. A passing source-level test is not a substitute for those runtime gates.