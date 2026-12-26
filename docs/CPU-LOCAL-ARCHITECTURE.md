# CPU-Local Storage, Descriptor Preparation and GS State

This current-main dependency chain builds on CPU topology/lifecycle (#885) and CPU-local/GDT/TSS descriptor preparation (#886). The BSP CPU-local registry is now initialized during boot; APs remain offline.

## Canonical ownership

- cpu_topology.* owns bounded MADT-derived topology plus a one-CPU fallback when firmware topology is unavailable or unsupported.
- cpu_runtime.* owns CPU lifecycle state. Only the BSP is ONLINE in this slice.
- cpu_local.* owns cache-line-aligned per-CPU records and validated registry lookup.
- cpu_arch.* owns memory-resident private GDT/TSS descriptor construction and validation. The prepared private descriptor set is not loaded yet; the boot GDT/TSS remains active.
- segment_state.* owns privileged FS_BASE/GS_BASE/KERNEL_GS_BASE transitions and per-thread save/restore.
- user_segment_state.h validates user FS/GS bases. User values are restricted to zero or the lower canonical range beginning at 1 GiB, keeping them disjoint from the identity-linked kernel range.
- kernel_cpu.h exposes BSP-only current-CPU accessors. They are not AP-aware until LAPIC identity and AP startup are integrated.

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

The timer ISR now preserves the complete saved GPR frame: its no-switch path skips only the synthetic vector/error words (add rsp, 16) before restoring RAX. The source-invariant test rejects the former 24-byte cleanup, which discarded saved RAX. The CPL3 timer-preemption gate remains closed and user IF remains clear until two live CPL3 threads and real QEMU timer-driven user-to-user preemption are integrated and validated.

## Explicit non-claims

This slice does not make scheduler run queues, current-thread/process registries, IPC wait queues, process/thread reclamation, allocators, or address-space/TLB operations SMP-safe. The current scheduler still has global current-thread state and uses a bootstrap-stack idle loop rather than a dedicated idle thread. APs are not started or published online; no remote TLB shootdown is enabled; no per-CPU GDT/TSS is loaded; no LAPIC timer preemption is enabled. These remain required v1.0 gates.

## Validation

- Host tests cover CPU topology fallback, CPU-local registry alignment/identity, GDT/TSS descriptor construction, user segment-base policy, and FS/GS transition/save/restore model.
- Assembly source invariants cover early firmware MSR clearing, syscall/timer/keyboard SWAPGS, paranoid exception/NMI entry/exit, and the timer no-switch GPR frame.
- QEMU ISO and Native BIOS runs must validate the exact PR head, including CPL3/IPC and ProsenjitFS boot diagnostics. A passing source-level test is not a substitute for those runtime gates.