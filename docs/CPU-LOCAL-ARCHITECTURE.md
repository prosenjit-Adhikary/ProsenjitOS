# CPU-Local Storage, Descriptor Preparation and GS State

## Current staged SMP status — 2026-12-28 (PR #954 stacked on #953)

> This status is verified on PR #954 head `b2e2a0f79a3a884b707dea2ae807aad44bba1aaf`. The PR is still Draft and stacked on #953; none of this implementation is merged to `main`.

- UEFI/OVMF four-vCPU boot admits BSP + three xAPIC APs. Each AP has private CPU-local, GDT/TSS/IDT and kernel-stack state, verifies kernel GS, and starts local periodic LAPIC timer/EOI service before ONLINE scheduler admission.
- Runtime log verifies process-owned threads resident on all three APs, AP timer/EOI counters, four reschedule-IPI fanout/EOI rounds, and four remote TLB shootdown/ACK/owned-page-reclaim rounds.
- The UEFI fixture verifies a blocked CPL3 IPC receiver on CPU 0 is woken/resumed by a sender on CPU 1. It also creates a disposable child process with one CPU-affined worker per AP; the BSP exits the child, waits for AP current-process references and deferred stack ownership to drain, then reaps thread stacks and the address space. The required marker reports three remote targets.
- Process exit uses IDLE/ACTIVE/RETRYABLE reaping states. Process/thread admission closes before termination; remote CPUs are nudged by reschedule IPI. A bounded timeout leaves the process non-runnable and retryable rather than freeing any stack or page-table resource. Final current-thread publication uses process-registry then thread-registry lock order.
- Interrupt-driven first-run kernel threads enter with IF clear (`RFLAGS=0x2`). The trampoline disables interrupts, validates the per-thread kernel-stack base/size and alignment, installs that stack, then executes `sti; call thread_bootstrap`. The ABI offsets are guarded by C static assertions. Temporary diagnostic tracing was removed from the production trampoline so thread creation has no fixed lifetime trace-count limit.
- `copy_from_user` and `copy_to_user` pin the full validated user range for the synchronous copy and release the pin afterwards. Address-space unmap/destroy fail closed while this address-space-wide pin count is nonzero. This is not an asynchronous DMA/per-page pin API.
- The Build/Boot workflow run [52249237323](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/52249237323) and Security Architecture run [52249237304](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/52249237304) both passed on this exact head. The run includes kernel build, ProsenjitFS block-init diagnosis, exFAT formatter, ISO QEMU, UEFI/OVMF four-vCPU SMP runtime, and Native BIOS QEMU.

**Remaining limits:** x2APIC, CPU hot-plug/stop, >4-vCPU stress and physical-hardware SMP remain unverified. Native BIOS boot currently has no trusted RSDP handoff; its QEMU boot passes but AP discovery is skipped, so it is not an SMP-runtime proof. The AP fixture is a boot-time regression, not a general production user-process spawn/service API. Asynchronous DMA pinning is not implemented. The staged PR stack still requires ordered integration and independent review before `main` can be described as SMP-enabled.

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
- Scheduler publication saves the outgoing thread's FS_BASE/user GS base and loads the incoming thread's values while local interrupts are disabled. Current-thread/current-process accessors use the executing CPU's CPU-local slots. After ONLINE, AP periodic timer and reschedule-IPI paths can invoke the scheduler. The UEFI four-vCPU runtime fixture verifies all three APs are running registered process-owned threads with saved CPL3 frames; this also exercises AP-private RSP0. The separate bounded BSP CPL3 regression verifies timer-driven user-to-user handoffs and FS/GS restoration.
- CPL3 syscall entry validates that active FS/GS state matches the current thread. The CPL3 exit path verifies kernel GS/FS restoration and that at least one user syscall entry was observed.

## Timer limitation

The timer ISR preserves the complete saved GPR frame: its no-switch path skips only the synthetic vector/error words (add rsp, 16) before restoring RAX. The source-invariant test rejects the former 24-byte cleanup, which discarded saved RAX. The earlier closed CPL3 timer-preemption gate is historical; the staged SMP branch enables IF only for a bounded boot-time CPL3 regression after AP admission and verifies at least two real user-to-user handoffs. This does not enable a general production user-thread launch API.

## Explicit non-claims

The original BSP-only slice did not make scheduler run queues, current-thread/process registries, IPC wait queues, process/thread reclamation, allocators, or address-space/TLB operations SMP-safe. The subsequent staged PR chain adds IRQ-safe run-queue/registry/IPC/object/PMM/paging synchronization, per-CPU usercopy fault recovery, AP READY/ONLINE admission, remote TLB shootdown/ACK/reclamation, and AP-local timer/EOI. Those components passed their exact-head CI gates in the current branch ancestry, but the full stack remains unmerged and is not an exhaustive concurrency proof. x2APIC, CPU hot-plug/removal, higher-vCPU stress and physical hardware remain out of scope.

## Validation

- Host tests cover CPU topology fallback, CPU-local registry alignment/identity, GDT/TSS descriptor construction, user segment-base policy, and FS/GS transition/save/restore model.
- Assembly source invariants cover early firmware MSR clearing, syscall/timer/keyboard SWAPGS, paranoid exception/NMI entry/exit, and the timer no-switch GPR frame.
- QEMU ISO and Native BIOS runs must validate the exact PR head, including CPL3/IPC and ProsenjitFS boot diagnostics. A passing source-level test is not a substitute for those runtime gates.