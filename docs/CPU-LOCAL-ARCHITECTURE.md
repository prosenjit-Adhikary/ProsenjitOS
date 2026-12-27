# CPU-Local Storage, Descriptor Preparation and GS State

## Current staged SMP status — 2026-12-27 (PR stack #933–#948)

> This section supersedes the first-BSP-only status statements retained in the historical implementation notes below. The implementation is present on an open, stacked feature branch and has not yet been merged to `main`.

- The BSP and three xAPIC APs have private per-CPU CPU-local records, descriptor state and kernel stacks. Each AP loads its private GDT/TSS/IDT, establishes and verifies kernel GS state, initializes its LAPIC timer and completes READY before the BSP admits it ONLINE.
- `kernel_cpu_current_kernel_stack_top()` validates the executing CPU's RSP0 against that CPU's prepared TSS. APs load private GDT/TSS/IDT and retain a private bootstrap stack, but they currently remain in `kernel_ap_idle_wait_loop()` after ONLINE publication; no AP scheduler context switch is enabled.
- The scheduler admission gate in `kernel/include/scheduler_cpu_admission.h` explicitly requires `cpu->is_bsp == 1`. `kernel/thread.c` and `kernel/process.c` still use global `current_thread` and `current_process` state. Therefore the current runtime proves AP bring-up, local timer/EOI, reschedule-IPI receipt and TLB shootdown/ACK, but **does not prove that APs execute process threads or participate in the run queue**. Per-CPU current-thread/process ownership, execution references and safe cross-CPU thread reclamation remain required before AP scheduler admission.
- AP-local periodic timer/EOI, four reschedule-IPI fanout rounds, and four remote TLB shootdown/ACK/owned-page-reclaim rounds passed on UEFI/OVMF with four vCPUs (BSP + three APs).
- The bounded CPL3 boot-time regression queues a spare process worker on the **BSP scheduler** after AP ONLINE publication and verifies real BSP user-to-user handoffs with a global atomic count and an aligned process-local counter. It does not establish that APs scheduled those threads.
- Exact code head `7859568aad121a131d3878bd62f5e5080381c6f6`: Build/Boot and Security Architecture workflows both passed, including ISO, UEFI four-vCPU AP/IPI/TLB runtime checks and Native BIOS boot tests.

**Remaining limits:** AP scheduler admission is deliberately BSP-only; per-CPU current-thread/process state, per-CPU execution references, cross-CPU thread-registry synchronization, AP idle-thread scheduling and real AP process-thread execution are not implemented. x2APIC is unsupported. Native BIOS lacks a trusted RSDP handoff and does not exercise AP startup. Higher-vCPU scalability, physical-hardware validation, fault-injected delayed/ambiguous TLB-ACK, concurrent teardown stress and CPU hot-plug/stop remain unverified. The PR stack still requires review and ordered integration.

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
- On the BSP, scheduler publication saves the outgoing thread's FS_BASE/user GS base and loads the incoming thread's values while local interrupts are disabled. The scheduler and process manager still maintain global current-thread/current-process pointers; the per-CPU `current_thread`/`current_process` fields are not yet the authoritative execution state for an AP scheduler. RSP0 changes update the active BSP TSS. APs currently use their private bootstrap RSP0 and idle loop; they do not context-switch threads.
- CPL3 syscall entry validates that active FS/GS state matches the current thread. The CPL3 exit path verifies kernel GS/FS restoration and that at least one user syscall entry was observed.

## Timer limitation

The timer ISR preserves the complete saved GPR frame: its no-switch path skips only the synthetic vector/error words (add rsp, 16) before restoring RAX. The source-invariant test rejects the former 24-byte cleanup, which discarded saved RAX. The earlier closed CPL3 timer-preemption gate is historical; the staged SMP branch enables IF only for a bounded boot-time CPL3 regression after AP admission and verifies at least two real user-to-user handoffs. This does not enable a general production user-thread launch API.

## Explicit non-claims

The original BSP-only slice did not make scheduler run queues, current-thread/process registries, IPC wait queues, process/thread reclamation, allocators, or address-space/TLB operations SMP-safe. The subsequent staged PR chain adds IRQ-safe run-queue/registry/IPC/object/PMM/paging synchronization, per-CPU usercopy fault recovery, AP READY/ONLINE admission, remote TLB shootdown/ACK/reclamation, and AP-local timer/EOI. Those components passed their exact-head CI gates in the current branch ancestry, but the full stack remains unmerged and is not an exhaustive concurrency proof. x2APIC, CPU hot-plug/removal, higher-vCPU stress and physical hardware remain out of scope.

## Validation

- Host tests cover CPU topology fallback, CPU-local registry alignment/identity, GDT/TSS descriptor construction, user segment-base policy, and FS/GS transition/save/restore model.
- Assembly source invariants cover early firmware MSR clearing, syscall/timer/keyboard SWAPGS, paranoid exception/NMI entry/exit, and the timer no-switch GPR frame.
- QEMU ISO and Native BIOS runs must validate the exact PR head, including CPL3/IPC and ProsenjitFS boot diagnostics. A passing source-level test is not a substitute for those runtime gates.