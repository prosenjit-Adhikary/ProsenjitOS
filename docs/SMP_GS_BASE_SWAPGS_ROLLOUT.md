# SMP GS_BASE / SWAPGS rollout contract

Status: design and audit contract only. This document does not enable GS-based CPU-local access, execute SWAPGS, enable FSGSBASE, change interrupt entry, or publish APs online.

## Current implementation boundary

The CPU-local registry has a supervisor-only high-half alias and the address-space self-test validates the full inherited mapping. The kernel still resolves the current CPU through the local-APIC ID register and the validated registry. The alias is not yet a GS base. A narrow segment-MSR accessor foundation now exists: it checks the caller-supplied per-CPU CPUID.MSR capability, restricts indices to FS_BASE/GS_BASE/KERNEL_GS_BASE, validates canonical write values, and redirects #GP only from exact RDMSR/WRMSR fault sites. An isolated BSP-only QEMU test build exercises read/write round-trips and post-fault FS/GS/KERNEL_GS state preservation. Its harness selects KVM when `/dev/kvm` is available and then requires reserved RDMSR/WRMSR accesses to recover through their exact #GP sites; otherwise it uses TCG. QEMU TCG versions that silently ignore reserved MSR accesses report that limitation rather than claiming #GP coverage. The host-stub test verifies RDMSR output-buffer preservation on a simulated fault. This test does not enable the accessors in production boot or scheduler paths. The existing one-register NMI policy helper cannot validate the inactive MSR and is not suitable for an architectural entry path.

Per-thread `pros_user_segment_state` currently stores and validates user FS/GS base values only. It does not read or write the architectural MSRs. The current NMI callback is deliberately limited to an atomic counter; it does not use GS, locks, logging, allocation, or EOI. The NMI gate uses IST1.

Do not infer architectural GS readiness from the existence of the alias or the stored per-thread fields. A new host-only paired-MSR policy oracle now requires exactly one of active/inactive GS to equal the expected kernel pointer and the other to be a valid user value; ambiguous pairs fail closed. It still does not access MSRs or execute SWAPGS.

## Architectural MSRs and ownership

- `IA32_FS_BASE` (0xC0000100): the current thread's FS base.
- `IA32_GS_BASE` (0xC0000101): the active GS base. In kernel execution this must identify the current CPU-local record once the protocol is enabled.
- `IA32_KERNEL_GS_BASE` (0xC0000102): the inactive GS base exchanged by SWAPGS. While executing in the kernel after the entry transition, this holds the current thread's user GS base.

Do not enable CR4.FSGSBASE or permit user-mode WRFSBASE/WRGSBASE until the CPU feature, kernel policy, context-switch, and validation paths explicitly support it. Until then, use privileged MSR access only, after checking CPUID.MSR support.

The CPU-local pointer must be the exact validated high-half alias for the executing logical CPU, not the low identity address or an unvalidated registry field. Validate canonicality, alignment, registry membership, online state, and alias mapping before publishing it.

## Required transition protocol

1. Keep the existing LAPIC-based CPU lookup as the trusted bootstrap and audit path until the GS protocol has passed runtime tests.
2. On each CPU, with maskable interrupts disabled and before enabling user execution, initialize the MSR pair so kernel GS identifies that CPU's validated alias. Do not publish the CPU as production-online until its own GS state, private GDT/TSS, IDT, stacks, and local APIC state are installed and verified.
3. On a CPL0-to-CPL3 return, update the inactive GS MSR with the outgoing thread's validated user GS base, then execute exactly one SWAPGS at the privilege boundary. On CPL3-to-CPL0 entry, execute exactly one SWAPGS before any GS-relative kernel access. Keep FS_BASE synchronized with the current thread.
4. On a kernel thread switch, while executing with the kernel GS base active and with the local CPU's scheduler transition serialized, save the outgoing thread's FS base and user GS base, then load the incoming thread's FS base and inactive user GS base. Never overwrite the active kernel GS pointer with a user value.
5. Every syscall, interrupt, exception, and return path must have an explicit entry-state contract. Do not add unconditional SWAPGS to shared stubs: kernel-origin interrupts must not swap, while user-origin entries must.
6. NMI entry must be paranoid and independent of assumptions about the interrupted instruction. After saving the minimum register state on IST1, inspect both GS MSRs and compare them against the trusted current CPU alias. If the kernel pointer is already active, do not swap; if it is in the inactive MSR, swap once and record that fact for the matching exit. If neither or both values match, take a fail-closed diagnostic path that performs no GS-relative access. Restore the exact prior GS state before IRETQ. Do not take locks, allocate, log through shared subsystems, or schedule in NMI context.
7. Exception paths, especially #DF and #PF IST paths, must follow the same documented GS-state rules. A fault during the transition must not cause a second blind SWAPGS.

## Required implementation and test gates

- [x] Add audited segment-MSR accessors with caller-supplied CPUID.MSR gating, segment-index allowlisting, canonical write checks, and exact-site #GP fault containment. Host tests cover guard/fault outcomes; privileged hardware execution is not enabled.
- [ ] Pass the isolated BSP QEMU runtime test for privileged segment-MSR read/write round-trips, invalid-MSR WRMSR #GP recovery, and post-fault state preservation (`scripts/test_segment_msr_qemu.sh`).
- [ ] Verify both RDMSR and WRMSR exact-site #GP recovery on a KVM/hardware runner; the TCG fallback may silently ignore reserved MSR accesses and does not satisfy this gate.
- [ ] Add per-CPU kernel-GS initialization and read-back verification on BSP, then separately on each AP.
- [ ] Add a transition-state self-test covering kernel-origin and user-origin entry plus an NMI at each side of the SWAPGS boundary.
- [ ] Add per-thread FS_BASE and user GS_BASE save/restore with rollback on every validation or MSR failure.
- [ ] Integrate explicit entry/exit handling into syscall, timer, exception, and NMI stubs; audit all IRETQ and user-exit paths.
- [ ] Add two live CPL3 threads with distinct FS and GS sentinel values; verify values before and after repeated context switches.
- [ ] Add real QEMU timer-driven CPL3 preemption with register, FS/GS, stack, and address-space assertions.
- [ ] Run regression suites on ISO QEMU and native BIOS QEMU.
- [ ] Only after all preceding gates pass, integrate production AP-online and SMP scheduler publication, including per-CPU GS ownership and remote reschedule/TLB safety.

## Explicit non-goals for this stage

This contract does not claim that SWAPGS, FS/GS context switching, NMI paranoid handling, live CPL3 preemption, or production AP-online is implemented. The segment-MSR accessor foundation is not wired into any boot, context-switch, syscall, interrupt, or NMI path. It does not authorize merging PRs #798–#802. The dependency chain remains draft until the complete runtime gate set is demonstrated on the exact final head.
