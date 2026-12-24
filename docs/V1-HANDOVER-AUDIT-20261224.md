# Native v1 handover snapshot — 2026-12-24

## Current merge-readiness audit — 2026-12-24 (fresh GitHub state)

This section supersedes earlier status rows in this historical audit. No PR is authorized to merge solely because its isolated workflow is green; the intended target is `main`, and a dependency PR's checks do not validate the integrated descendant tree.

### ACPI / APIC dependency line

- PRs #831, #845, and #846 are reported by GitHub as merged into the feature branch `feat/acpi-memory-range-validation-20261223`; they are **not recorded as merged into main**. Their merge commits are present in that feature-line ancestry.
- #847: exact head `318dd7a5c87e86d718f6b62011d0b7e5417f61da`; Build/Boot `51536968415` PASS; Security Architecture `51536968598` PASS. It removes an undocumented 4-byte alignment rejection on ACPI physical table pointers and adds an unaligned root/MADT regression. It remains a prerequisite of #848.
- #848: exact head `5b0ab8187fcd4be6157ef850dc3601a548c70ee6`; Security Architecture `51539247706` PASS; Build/Boot `51539247612` FAIL. QEMU validated/copied the 20-byte Multiboot2 RSDP, but RSDT physical address `0x5FFE233B` (length `0x24`) lies in Boot v1 mmap entry base `0x5FFDF000`, length `0x21000`, type `2` (reserved). The ACPI allowlist correctly rejects this region. Do not weaken the allowlist or create a WB mapping of this reserved range merely to satisfy the boot marker. A separately justified, safe read-only firmware-table access contract or a firmware/machine fixture with ACPI memory properly classified is required.
- #787 is still open/Draft and GitHub reports `mergeable=false` against the current ACPI/APIC feature base. #789 and #790 are stacked on it. Do not mark the SMP/CPL3 chain ready until this conflict and the later APIC implementation overlap are reconciled.
- #851 still overlaps the evolving APIC vector contract in #865 and earlier vector decoder code in #794. Its isolated old-head CI is not proof of final integration.
- #864: exact head `32cba11699ccf6d2be7bc7afbfb83aef027475a5`; Build/Boot `51536427839` PASS; Security `51536427893` PASS. The main CPL3 thread now records progress on entry while a separate worker-progress wait and timer-preempted USER-to-USER assertion remain. This is two CPL3 threads in one BSP process/address space, not multi-process or AP-online SMP.
- #865: exact head `336016f204b7e73a8139fb101537338804ba8493`; Build/Boot `51533299221` PASS; Security `51533299228` PASS. It is still stacked on #864 and does not prove AP-online scheduling or remote interrupt quiescence.
- Consequently #847–#848 and the #787→#789→#790→#849→#857→#858→#864→#865 chain are **not dependency-free merge candidates** yet.

### PCI / IDE dependency line

- #828 is based on #822's IDE BAR-resource decode branch. It has historical passing exact-head CI (`51070321301` Build/Boot, `51070321330` Security), but still carries the destructive BAR-sizing/resource-provenance and xHCI quiescence integration boundary documented in Issue #825.
- #827 and #828 both modify `pci_get_bar()`; #828 has the stronger rollback readback, quarantine, and fault-injection implementation. Do not merge #827 independently or stack both implementations.
- #822→#823 remain stacked API work. Their older branch-level green runs do not make them independently mergeable into main; reconcile with the evolved #814 storage/PCI line before final integration.

### Documentation PR #852

- #852 changes only this audit document and has historical exact-head Build/Boot `51530184604` PASS and Security `51530184818` PASS on its previous head. This update requires fresh exact-head checks. The document itself cannot be described as final until those checks and an independent review complete.

### Current conclusion

At this audit point, **no open PR in the above dependency lines is verified dependency-free and ready to merge into main**. Isolated exact-head CI successes for #847, #864, and #865 are useful evidence but do not eliminate their parent, overlap, runtime, or review gates. Keep those PRs Draft and do not merge out of order.

---

Source: GitHub metadata and exact-head workflow runs. This is a snapshot, not a merge authorization. Main at inspection: e4037b9aa4d0e5100256e7f3222ed590411c4d27. Recheck all heads before integration.

| PR | Head | Status / exact-head evidence |
| --- | --- | --- |
| #831 | e1b952e2a7eb1c2059f956438e8bc699d31e904a | Open, not draft; build 51513360359 success (completed on recheck); security 51513360348 success |
| #828 | 18585cd0d3784edc3b68eb10ddf6bea066c17abe | Draft; build 51070321301 and security 51070321330 success |
| #827 | 7ed2e822fb9ef32d6e2f81344b941a9f18d796c3 | Draft; overlaps #828; do not merge independently |
| #843 | 7263dadd8a833b2b1f67a352e3a23348c76f51f2 | Draft; runs 51375314330, 51375314362 success |
| #790 | 803c4d4c4516c52b14f474dbb829bbe8c47f0ced | Draft; runs 51350714813, 51350714770 success |
| #794 | a0c964004191df1a9ebe77d9d310d0d7cc17ee35 | Draft; runs 51505236976, 51505237057 success |
| #787 | bf6ff07bde1add32e193408e7305a47dfeddb323 | Draft; GitHub reports not mergeable |
| #789 | 87175cad5bdbedf0c8f5fa37bf4c5b3d93ac0333 | Draft; runs 51379137239, 51379137266 success |
| #849 | 6d169b9ee95de3cca465596f34a907fa3ecdec17 | Draft; security 51489203200, build 51489203388 success |
| #851 | c3d666288c0baad215a991d828e9b81441d7d14c | Draft; security 51510545537, build 51510545508 success |
| #809 | 01874834507df602a13e2b4ff43efc1f60bd7d33 | Draft; security 50985056062, build 50985055876 success |

## Integration boundaries

- #831 is 7 ahead and 2 behind main at inspection; recheck divergence before integration.
- #828 and #827 diverge (28 ahead, 1 behind comparing #828 to #827). Do not overlay both.
- #851 is stacked on #848; its CI is not proof of integrated APIC delivery or SMP.
- #790 is stacked on #789; #789 is stacked on #787. #849 is stacked on #790.
- #794 changes IDT, scheduler, IPC and boot files also touched by other lines. Reconcile selectively, not by whole-file replacement.
- #843 is an existing CI/MCFG workstream; check it before starting overlapping changes.
- No PR is declared merge-ready by this snapshot. Exact-head CI alone is insufficient; integrated runtime acceptance and review remain required.

No local build or QEMU execution is claimed here. Workflow conclusions are GitHub-reported results, not independent runtime verification. No PR was merged.

## Source-level ownership and dependency map (follow-up audit)

### APIC vector / IDT integration

- PR #794's `kernel/include/apic_irq.h` already declares timer `0x40`, keyboard `0x41`, error `0x4F`, dynamic range `0x42..0x7E` excluding `0x4F`, and spurious `0xFF`. Its `apic_irq.c` is a pure vector decoder; its `idt.asm` still contains the PIC timer/keyboard and exception paths, not the full APIC dispatcher.
- The #790/#789 integration line has a competing older namespace in `kernel/include/apic.h`: external vectors `0x40..0xDF`, LAPIC error `0xFE`, spurious `0xFF`. Its `kernel/idt.asm` generates generic stubs for `0x40..0xDF`, with dedicated `isr254`/`isr255`; `kernel/kernel.c` installs those gates, special-cases error/spurious in `apic_interrupt_dispatch()`, and sends EOI. `kernel/apic_hw.c` validates/programs the old error vector.
- PR #851 (based on #848, not #790) extracts the canonical vector constants into `kernel/include/apic_vectors.h`, narrows the external window to `0x40..0x7E`, reserves keyboard `0x41` and error `0x4F`, and only admits dynamically allocatable device vectors `0x42..0x7E` except `0x4F`. Its `apic_hw.c` deliberately leaves SVR software-enable clear until APIC IDT handlers exist; its `idt.asm` is not the #790 APIC-dispatch version.
- Required reconciliation is a single selective integration across the shared header, allocator/route-builder predicates, `apic_hw.c` error-vector validation, `kernel.c` IDT gate installation and dispatch/EOI accounting, and `idt.asm` stub table. Do not just copy the new header. The fixed vectors need their dedicated entry semantics and the dynamic stub range must match exactly the allocatable namespace. Preserve #851's fail-closed delivery gate until the handlers, dispatch, EOI and source-quiescence lifecycle are proven together.

### PCI BAR / IDE dependency

- Compared #828's exact `pci_get_bar()` body with #814's current tree: the implementations are identical. Every non-empty line of #828's BAR transaction selftest is present in #814's longer selftest, which includes additional read-only BAR-assignment coverage. The stronger #828 rollback/fault-injection work is therefore already represented in #814's evolved PCI source; do not merge #827 or #828 independently over it.
- #814 adds `pci_read_bar_assignment()`, which performs read-only configuration reads and validates the programmed address/type, but intentionally supplies no extent/size or resource provenance. It cannot authorize MMIO mapping by itself.
- #814's generic ATA PCI discovery is fail-closed and returns `PROS_ATA_ENOTSUP` without PCI configuration writes, BAR sizing, or ATA port probes. PRs #822/#823 are older IDE API branches; their evolved resource-decoding work is already represented in the #814 line and should not be overlaid as whole files.
- The remaining xHCI path still uses one destructive `pci_get_bar()` transaction before controller-specific ownership/halt/reset. Clearing PCI bus mastering alone does not prove the controller is halted or quiescent. Issue #825 remains an integration blocker; a read-only base/type snapshot without an extent is not a safe mapping source.

### Process-lifetime current validation boundary

- #849 exact-head CI passed on its own head, but describes a BSP-owned process registry and does not establish concurrent multi-CPU lifetime safety.
- The retained-lookup follow-up found and fixed a regression in its own QEMU selftest: duplicate `process_create()` reinitialized an already-registered output object before PID registration rejected the duplicate, replacing its address-space root. A lock-protected preflight now rejects a live duplicate PID or an output pointer still linked in the registry; the authoritative duplicate check remains in `process_register_impl()` under the registry lock.
- Exact-head validation of the corrected iteration is pending in PR #857. Earlier PR #853/#855/#856 results are not passing evidence for the corrected head.


## Process lifetime follow-up — corrected exact-head validation (2026-12-24)

- Canonical follow-up PR: #857, exact head `41f56cff43a7a921552230f37b01522adffcc21b`, stacked on #849 head `6d169b9ee95de3cca465596f34a907fa3ecdec17`.
- Security Architecture run `51516226033`: PASS.
- Build/Boot run `51516225949`: PASS. Exact-head workflow completed kernel build, timer IRQ assembly invariants, exFAT formatter, ISO QEMU, reserved LINT0 PM timer scheduler handoff, four-vCPU AP INIT/SIPI + per-AP C-entry READY, Native BIOS QEMU, and post-checkout integrity.
- ISO and Native BIOS serial logs both contain `process lifecycle self-test passed`, process exit/wait, state validation, resource cleanup, and IPC duplicate-wake suppression markers.
- Failure diagnosis: prior diagnostic head returned `process_selftest() = -9`. A duplicate `process_create()` attempt reused the already registered child output storage; `process_init()` allocated a new address-space root and overwrote the existing root before PID registration rejected the duplicate. Corrected by lock-protected preflight rejecting existing live PID or candidate pointer still linked in process registry, while retaining authoritative duplicate-PID validation inside `process_register_impl()`. Added assertions that root pointer, refcount, PID, parent and READY state remain unchanged after the rejected duplicate attempt.
- This does not establish multi-CPU process registry operation, AP scheduler online state, remote TLB shootdown, or full SMP lifetime safety. The four-vCPU AP test explicitly leaves all APs offline except BSP.

## IPC corrupt-waiter regression current-stack port

- PR #858 ports only the 64-line corrupt-waiter recovery test hunk from stale PR #809 onto #857's corrected exact head. Head `07110c98125262e51f2921e3c4b3544bfb71d138`; Security Architecture run `51516987421`: PASS; Build/Boot run `51516987422`: in progress at the time of this update.
- PR #854's predecessor port reached the IPC corrupt-waiter recovery marker but later failed the then-unfixed process lifecycle selftest. #858 is the authoritative combined validation attempt; it must complete Build/Boot and runtime marker checks before #809's test is considered integrated.
- Superseded process PRs #853, #855 and duplicate #856 were closed with comments; #857 remains the canonical process-lifetime follow-up. PR #854 remains open pending #858 validation.


## CPU-local alias rollback dependency — PR #804

- PR #804 exact head `d59cb9250210b33f934dfdd0609cf84ae3377f51`; Build/Boot `50961412928` PASS; Security Architecture `50961412900` PASS.
- It is stacked after the CPU-local alias installation/root propagation branches (#798–#803). Comparing its base family with current #790 shows a diverged history (53 ahead / 22 behind against the current #790 branch at audit time); these branch-local passes do not validate its current integration into #790/#849.
- The rollback implementation intentionally removes/verifies installed leaves but retains the mapper-created empty intermediate page-table hierarchy under a private ownership marker. It does not free those empty tables or claim remote TLB quiescence. Its rollback test expects PMM free-page count to decrease accordingly; this follows the later correction in its own dependency audit and supersedes older comments about bottom-up table reclamation.
- This increment still does not implement GS_BASE/KERNEL_GS_BASE transition, SWAPGS/FS/GS per-thread context, NMI paranoid entry, remote TLB shootdown, or AP online scheduling. Preserve it selectively after a fresh current-base audit; do not merge over the newer #790/#849 process/boot tree as a whole.


## CPL3 timer-preemption acceptance gap — current scheduler source audit

- On corrected process head `41f56cff43a7a921552230f37b01522adffcc21b`, `kernel/idt.asm`'s LAPIC timer path calls `timer_should_preempt()` but explicitly checks the saved CPL before scheduling: comments say "CPL3 scheduling remains gated until user-frame preemption is validated", and CPL3 frames branch to `.lapic_timer_no_switch`. The same condition means only kernel-originated timer frames enter `thread_schedule_interrupt()`.
- The current boot test creates one CPL3 `init_thread`; its second runnable worker is a kernel thread (`thread_init_kernel()`) that sends IPC. The runtime marker proves a blocked CPL3 receive/wake/IRET round trip, not two independently runnable CPL3 execution streams.
- Therefore mandatory two-live-CPL3 timer-driven preemption is **not implemented/accepted** on this head. Do not remove the CPL3 gate as a CI shortcut. It requires independently constructed user frames/stacks and address-space state, per-thread FS/GS semantics, and QEMU evidence that both user streams progress due to timer interrupts with no cooperative syscall yield.
- The AP startup QEMU fixture proves INIT/SIPI and GS_BASE C-entry READY for three APs but explicitly keeps them offline except BSP; it is not the multi-vCPU scheduler stress gate.
- #857's current exact-head logs include `DUP denied` for handle `0x101` requested with EXECUTE rights on an IPC channel (expected `CAPABILITY_MISSING`), then stale-handle DUP and CLOSE attempts after both valid handles are closed (expected EPERM/EBADF). `boot/entry.asm` asserts those error returns; the CPL3 IPC runtime marker follows. These messages are intentional negative tests, not a successful stale-handle use.
- The prior `0xFFFFFFFFFFFFF312` security-manager initialization failure did not appear in the #857 ISO or Native BIOS QEMU logs; startup and process lifecycle milestones passed on that exact head.


## IPC regression exact-head validation — PR #858 completed

- Exact head `07110c98125262e51f2921e3c4b3544bfb71d138`.
- Security Architecture `51516987421`: PASS.
- Build/Boot `51516987422`: PASS, including ISO QEMU and Native BIOS QEMU.
- Both serial captures contain `corrupt IPC fail-closed recovery and reap regression passed`, `process lifecycle self-test passed`, process resource cleanup/state checks, and `CPL3 user-mode and IPC syscall test passed`.
- The prior test-only PR #809 and intermediate port PR #854 are now closed as superseded by #858; #853/#855/#856 were closed as superseded by #857. No code PRs were merged.

## Audit document CI

- PR #852 current audit head `1024b653b3ffe1ddeaadc63864f27d9eee15d852`: Security Architecture `51517758226` PASS; Build/Boot `51517758241` PASS. This validates the documentation branch and its dependency-aware path selection, not the system integration claims themselves.


## Two-CPL3 timer-preemption validation — PR #864 completed

- Canonical PR: #864, title `feat(scheduler): validate two CPL3 threads under timer IRQ preemption`, exact head `ddf4c868a4c8fefe621004bec29d67700371555f`, stacked on #858 -> #857 -> #849 -> #790.
- Security Architecture run `51521899248`: PASS.
- Build/Boot run `51521899241`: PASS. Kernel build, timer IRQ assembly, typed CPL0/CPL3 frame, GS/SWAPGS, NMI/IST invariants, ISO QEMU, reserved LINT0 PM timer handoff, AP startup smoke fixture, Native BIOS QEMU and post-checkout integrity all completed.
- Both ISO and Native BIOS serial logs contain `two independent CPL3 threads made progress under timer preemption passed`, `process lifecycle self-test passed`, `corrupt IPC fail-closed recovery and reap regression passed` and CPL3 IPC completion markers.
- Debugcon `K01ABCDEFGHI` proves entry setup progressed through the first data page map, worker stack map, worker USER frame preparation, process/CR3 switch, queue publication and immediately-before-IRET checkpoint.
- The boot assembly's final `enter_user_mode` IRET frame sets IF (`or qword [rsp], 0x200`) after kernel setup under CLI. The source invariant rejects the old IF-clear gate.
- Scope: two distinct CPL3 threads in one process address space, with separate user stacks and guarded kernel stacks. A real timer IRQ frame switch between CPL3 streams is counted; final runtime gate requires that count and both streams' progress counters.
- Four-vCPU AP fixture is only INIT/SIPI + C-entry READY; APs remain offline from production scheduling. No full AP-online scheduler, SMP-wide run queue/process lifetime, remote TLB shootdown or cross-CPU interrupt-source quiescence claim.
- The separate earlier validation PR #861 was closed as superseded by #864; no kernel PR was merged.


## Final dependency-free documentation PR candidates — 2026-12-24

The following three open PRs are now based directly on current `main`, compare ahead-only (behind 0), have `mergeable=true`, no unresolved review threads, and fresh exact-head Build/Boot + Security checks:

- #812 `63a183f7242d1ee7d55496494c026d5919a8eb33`: Build/Boot `51541287612` PASS; Security `51541287701` PASS; compare main ahead 2/behind 0. Documentation-only native BIOS Boot Protocol handoff status.
- #729 `da21b3166f31a08466c6a313fb07e33156f533ee`: Build/Boot `51541536636` PASS; Security `51541536613` PASS; compare main ahead 5/behind 0. Removes four consolidated documentation stubs; current-main reference search found no remaining references to those four paths.
- #852 `96a675ad76086b2441343da1b12317453c9dbc38`: Build/Boot docs-only policy run `51539992865` PASS (kernel/QEMU steps intentionally skipped); Security `51539992836` PASS; compare main ahead 9/behind 0. Audit document only.

All three are Ready for review, not independently approved. Under the repository's documented branch-protection gate, they are not merge-authorized until a separate reviewer with write access submits an approving review.

PR #793 is closed as already integrated: its exact head `d96fbe03875c3177109cad9e62fb0191e9b02cfa` is a parent of current main through #830. PR #792 remains open and distinct; its read-only userspace input capability/syscall is not present on current main, and requires an integration rebase plus exact-head validation.

This list identifies the dependency-free candidates from the current non-Draft/reviewable set; it does not imply every historical/open Draft PR has been fully audited or cleared.

---


## Continuation audit — live GitHub heads and dependency recheck (2026-12-24)

This section supersedes any older head/status statements above where they differ. All SHAs and workflow IDs below were re-queried from GitHub. The source-of-truth base observed for direct-main comparisons is `main` at `e4037b9aa4d0e5100256e7f3222ed590411c4d27`.

### ACPI memory admission — current blocker

- #847 current head `318dd7a5c87e86d718f6b62011d0b7e5417f61da`: Build/Boot `51536968415` PASS; Security Architecture `51536968598` PASS.
- #848 current head `5b0ab8187fcd4be6157ef850dc3601a548c70ee6`: Security Architecture `51539247706` PASS; Build/Boot `51539247612` FAIL during ISO QEMU.
- The live QEMU log shows the validated 20-byte Multiboot2 RSDP, then an RSDT header request at physical `0x5FFE233B`, length `0x24`. Its page-rounded interval overlaps Boot v1 mmap descriptor `base=0x5FFDF000`, `length=0x21000`, `type=2` (generic reserved). The current allowlist admits only usable RAM, ACPI reclaim, and ACPI NVS, so it rejects the RSDT before dereference. The required MADT-discovery milestone is consequently absent.
- This fail-closed result is correct under the current contract. ACPI 6.6 defines ACPI Reclaim Memory as the firmware-identified region containing ACPI tables; E820 reserved ranges can also denote platform firmware or memory-mapped I/O. See [ACPI Specification 6.6, System Address Map Interfaces](https://uefi.org/sites/default/files/resources/ACPI_Spec_6.6.pdf#page=906). Do not broadly admit type 2 or map it WB merely to make this QEMU marker pass.
- Next safe action: determine why the tested SeaBIOS/GRUB fixture reports this RSDT range as generic reserved, then either correct the firmware/machine fixture so the ACPI table region is properly classified, or design and test a narrowly-authorized read-only firmware-table access contract that cannot admit arbitrary MMIO/ROM. The current branch has no proven solution. #848 remains Draft and unmerged.

### PCI BAR / IDE — consolidation required

- #814 current head `a202796d566d5c09e1c70f660ab43b523b336980`: Build/Boot `51314028098` PASS; Security Architecture `51314028042` PASS. It is nevertheless Draft, GitHub reports `mergeable=false`, and its branch is diverged from main (33 ahead / 22 behind; 72 changed files).
- #828 and #827 both touch the PCI BAR-sizing implementation. The current #814 candidate already contains the evolved #828 BAR transaction, rollback/readback and fault-injection implementation; #814's transaction self-test is a superset of #828's. Do not merge or replay #827/#828 independently.
- #814's xHCI path now uses one BAR-sizing transaction, but sizing is still destructive and occurs before controller-specific halt/quiescence. Issue #825 remains unresolved. The fail-closed ATA PCI discovery boundary must remain in place until a non-destructive assigned-resource source or explicit, verified device-quiescence contract exists.
- #823's old explicit-channel/PCI-IDE branch is not a current integration base; #814 has an evolved explicit probe API and deliberately disables unsafe generic PCI IDE discovery. Preserve the ProsenjitFS and ATA PIO → MBR → ProsenjitFS persistence regressions while reconciling this line.

### APIC / SMP current branch relationships

- #850 current head `7d3ae493c02e884c456e45de62195484b5a0798e`: Build/Boot `51489546123` PASS; Security `51489546069` PASS. It is based on the #790 ticket-lock/SMP branch, not main, and remains gated by the #787/#789/#790 dependency line.
- #851 current head `c3d666288c0baad215a991d828e9b81441d7d14c`: Build/Boot `51510545508` PASS; Security `51510545537` PASS. It remains stacked on #848 and deliberately does not activate APIC delivery or claim cross-CPU ISR/IRR quiescence.
- #864 current head `32cba11699ccf6d2be7bc7afbfb83aef027475a5`: Build/Boot `51536427839` PASS; Security `51536427893` PASS. Its QEMU acceptance is two preempting CPL3 threads in one BSP process/address space; it is not AP-online scheduling, multi-process SMP, or remote TLB/interrupt quiescence.
- #865 current head `336016f204b7e73a8139fb101537338804ba8493`: its isolated Build/Boot `51533299221` and Security `51533299228` passed. However, exact comparison against current #864 head `32cba11699ccf6d2be7bc7afbfb83aef027475a5` reports divergence: #865 is 25 commits ahead and 2 behind, with merge base `893a58c83ce136564803dd8381783ba7b6b8c330`. The two missing #864 commits change `boot/entry.asm` and `scripts/test_timer_irq_assembly.sh`; #865 also modifies the latter. The current #865 checks therefore do not validate the combined current-parent tree. A fresh selective reconciliation and exact-head rerun are required. This finding was posted to [PR #865](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/865) (comment `8027231956`).
- #787 remains Draft and non-mergeable. The #789/#790/#849/#857/#858/#864/#865 stack must not be merged out of order. APs remaining offline from production scheduling and the PIC/PIT fallback are intentional safety gates, not bugs to bypass.

### DML Phase 3 current validation

- #796 current head `4d0fe71eb9bbb573ccb8575f0571f482d17f9be9`: current-head Build/Boot run `51544506084` PASS; Security Architecture `51544506142` PASS.
- The successful QEMU path validates the native DML session parent/child STOP/ACK/wait/reap path and resource-baseline restoration. It does not close the documented production trust-anchor, negative real-CPL3, multi-session isolation, service-crash supervision, or suspend/resume gates.
- #796 remains Draft and stacked on Phase 2 receive-transaction work (#783/#781). #782 is overlapping earlier trust-gate work and must not be merged/cherry-picked over #796.

### Direct-main documentation candidates and review gate

- #729 current head `da21b3166f31a08466c6a313fb07e33156f533ee`: Build/Boot `51541536636` PASS; Security `51541536613` PASS; exact compare to main: 5 ahead / 0 behind.
- #812 current head `63a183f7242d1ee7d55496494c026d5919a8eb33`: Build/Boot `51541287612` PASS; Security `51541287701` PASS; exact compare to main: 2 ahead / 0 behind.
- #852 pre-update head `b0d7a8f84be266f6a992664c34b842e3d4540618`: Build/Boot `51542653766` PASS; Security `51542653773` PASS; exact compare to main: 10 ahead / 0 behind. This audit refresh adds one documentation commit; fresh exact-head workflows must validate the new head.
- Review submissions were rechecked: #729 has none; #812 has only a COMMENTED review (not APPROVED); #852 has none. These are dependency-free and review-ready, but **not merge-authorized** until an independent approving review satisfies branch protection.

### Current disposition

- No kernel/PCI/APIC/ACPI code was changed by this audit refresh, and no PR was merged.
- No local build or QEMU execution is claimed. Every PASS above is tied to the named GitHub workflow run and exact commit SHA; skipped checks are not counted as passes.
- Keep #848, #814, #827/#828, #787/#789/#790 and all stacked descendants Draft/unmerged until their stated dependency, runtime and review gates are satisfied.
- The only currently clean direct-main candidates identified here are documentation PRs #729, #812 and this #852 audit PR; all still require independent approval before merge.


### Audit refresh exact-head validation — 2026-12-24

- Audit refresh commit `20038e5e21d8076edc9fb5532c5c4af84e160539` passed Build/Boot run `51549887160` and Security Architecture run `51549887172`.
- Build/Boot verified the exact PR merge checkout, dependency-aware path selection and architecture/documentation contracts. Kernel build and QEMU were correctly not selected for this documentation-only change; they are not counted as runtime passes.
- Security Architecture contract validation passed.
- Exact comparison of that audit head to main: 11 ahead / 0 behind.
- This note records the validation result. The resulting documentation-only commit will receive its own exact-head CI run before this PR is considered fully validated.


## Current exact-head follow-up — PR #865 selective parent fix (2026-12-24)

- PR #865 selective reconciliation commit sequence: `e96d759888cd18b4f21acab704db8e3213feb20f` ports the CPL3 main-thread progress checkpoint in `boot/entry.asm`; `d69fc0a97c206c578610f89579be04deae015d50` ports the two matching source assertions in `scripts/test_timer_irq_assembly.sh`.
- This is the minimal functional/test fix from #864's two commits; the APIC/IDT implementation was not overlaid or rewritten. The child branch was not rebased or force-pushed.
- Exact current #865 head `d69fc0a97c206c578610f89579be04deae015d50`: Build/Boot run `51550993744` PASS; Security Architecture run `51550993730` PASS.
- Build/Boot completed architecture/docs contracts, CI mapping, desktop/DML/service checks, timer IRQ frame/EOI invariants, kernel and boot-artifact build, ProsenjitFS block-init diagnostic, exFAT formatter, ISO QEMU, reserved-LINT0 PM timer handoff, four-vCPU AP INIT/SIPI + per-AP C-entry READY fixture, and Native BIOS QEMU.
- The Native BIOS gate verified Boot Protocol v1, ATA PIO block-path and LBA-boundary diagnostics, `ATA PIO -> MBR -> ProsenjitFS persistent mount`, ACPI MADT discovery/parse, xAPIC/LAPIC/IOAPIC configuration, and APIC RTC GSI exactly-once EOI round-trip markers. The AP startup fixture explicitly leaves APs offline from production scheduling; no AP-online scheduler/SMP/TLB claim is made.
- The two #864 changes are now present in the #865 branch tree, but #865 remains Draft and stacked on #864 → #858 → #857 → #849 → #790/#789/#787. It is not dependency-free or merge-ready for main.

## SeaBIOS high-table-pool explanation for #848 (source audit, not yet a code fix)

- The #848 exact-head ISO failure remains Build/Boot `51539247612` FAIL / Security `51539247706` PASS. RSDT `0x5FFE233B` falls inside E820 `[0x5FFDF000, 0x60000000)`, type 2 (reserved); the existing ACPI page-range gate correctly rejects it.
- SeaBIOS `Memory_Model.md` documents `malloc_high` as a permanent high-memory pool chosen from top-of-RAM and used for runtime ACPI/SMBIOS/MP tables and DMA buffers; SeaBIOS reserves that pool in E820. Its `malloc_preinit()` source selects the upper range from an E820 RAM descriptor and adds it back as `E820_RESERVED`; the ACPI builder allocates MADT/RSDT objects with `malloc_high()`. References: [SeaBIOS memory model](https://github.com/qemu/seabios/blob/master/docs/Memory_Model.md), [SeaBIOS allocator](https://github.com/coreboot/seabios/blob/master/src/malloc.c), [SeaBIOS ACPI builder](https://github.com/roboard/seabios/blob/master/src/fw/acpi.c).
- The QEMU address/type pattern is therefore strongly consistent with a SeaBIOS high-table pool, but the exact BIOS build/config and the specific allocation identity have not been proven for every CI runner. This is a source-backed root-cause hypothesis, not permission to trust arbitrary reserved memory.
- Safe implementation remains open: add a narrow RAM/provenance descriptor or explicit firmware-table contract; authorize only bounded ACPI spans reachable via the validated RSDP/root chain; keep page-rounded bounds, read-only/NX mapping, checksum/signature/length checks, mapping budgets and PMM exclusion. A generic E820 type-2 allowlist change is explicitly forbidden. Add negative tests for MMIO/ROM, reserved holes, overflow, page boundaries, false pointers and tables crossing the authorized pool. Until then #848 stays Draft/unmerged.

## Continuation audit exact-head validation after #865 results

- Audit document head immediately before this update: `9f23772be6f6bbd272ec21307fb232c8215b9769`; Build/Boot `51550100212` PASS; Security Architecture `51550100276` PASS. Those checks covered that preceding docs-only head only; this new entry requires fresh exact-head CI.


## xHCI BAR ownership and post-halt sizing — exact-head completion (2026-12-24)

### Integrated feature branch

- Canonical feature PR: [#814](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/814), branch `fix/ci-native-bios-kernel-change-coverage-20261222`, current feature head after child integration: `501ad864707d3628a262f0f1f590bacb38fab6dd`.
- Validation-only child PR [#867](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/867) was merged **into #814's feature branch only**. It was not merged into main. All six child-changed file blobs were checked and found byte-identical between the tested child head and resulting #814 merge tree.
- Exact child head `22e1ecf4c05b05c07d2344c86db45f63355c2502`: Build/Boot run `51560315721` PASS; Security Architecture run `51560315719` PASS.
- The #814 branch remains Draft and is not merge-ready for main: current comparison is 57 ahead / 22 behind; GitHub reports mergeable=false. This large diverged firmware/ACPI/PCI feature stack still needs selective synchronization and independent review.

### xHCI lifecycle implementation

- `pros_xhci_probe()` now disables PCI bus mastering and verifies the command state before reading BAR0 via read-only `pci_read_bar_assignment()`. It no longer invokes destructive BAR sizing during probe.
- Added `pci_map_mmio_bar_bootstrap_page()`: accepts only xHCI BAR0 MMIO snapshots with matching BDF/vendor/device, page alignment and non-overflowing base; verifies BM-off before and after enabling memory-space decode; maps only the first 4 KiB and never enables bus mastering.
- Added a bootstrap capability parser restricted to that first page. It verifies CAPLENGTH/operational fields and rejects an xECP pointer outside the bootstrap aperture. Host selftest covers the normal layout, out-of-page xECP rejection, maximum valid aligned 8-bit CAPLENGTH 0xFC, invalid window size, and null output. (0xFF8 is not representable by the 8-bit CAPLENGTH field and was removed as an invalid negative test.)
- Lifecycle order in `kernel/kernel.c`: bootstrap probe → BIOS ownership claim → legacy SMI disable → controller halt/reset and HCHalted readback → `pros_xhci_finalize_bar()` → DMA resource allocation.
- `pros_xhci_finalize_bar()` is the single destructive sizing site: only after bootstrap active, ownership, SMI disable and reset-complete guards, it unmaps the bootstrap page, calls `pci_get_bar()` exactly once, checks same BAR0 base/type and bounded full extent, maps that same validated snapshot with `pci_map_mmio_bar_resource()`, and performs full capability parsing.
- Added `scripts/test_xhci_probe_order.sh` and path-selection regression. They assert no full BAR sizing in probe, one sizing call only in the guarded finalizer, and kernel lifecycle ordering. CI changed-path policy selects the kernel, ISO and Native BIOS gates plus the path-mapping regression for this contract.

### Exact-head QEMU/runtime acceptance

- Build/Boot run `51560315721`: PASS. Security Architecture run `51560315719`: PASS.
- The final workflow requires `ProsenjitOS: xHCI BAR sizing after halt and full resource mapping passed` in both ISO and Native BIOS serial logs; both were present.
- Other required markers verified in the same Native BIOS run:
  - PCI configuration/BAR fault-injection self-test passed.
  - xHCI capability/register bounds self-test passed.
  - xHCI PCI controller probe, ownership/SMI/halt-reset, polling No-op completion, port reset, Enable Slot, Address Device, descriptor, and MSC endpoint configuration passed.
  - USB MSC BOT/SCSI INQUIRY and READ CAPACITY passed; USB FAT32/exFAT write/flush/unmount/remount/readback passed for two partitions.
  - xHCI lifecycle summary reported reset=1 and failures=0.
  - Native Boot Protocol v1, ATA PIO real-disk block path, native filesystem LBA boundary, and `ATA PIO -> MBR -> ProsenjitFS persistent mount` passed.
  - ProsenjitFS format/mount/allocation/journal/recovery self-test passed.
- This is exact-head QEMU integration evidence for the selected QEMU xHCI controller and boot fixtures; it is not physical-controller certification or proof for every firmware ownership/SMM implementation. Keep PCI IDE discovery fail-closed; preserve the BAR rollback/quarantine fault-injection tests and do not merge #827/#828 as overlapping implementations.

### Remaining PCI integration gates

- #814 is still diverged against main (57 ahead / 22 behind) and not mergeable. Do not retarget or whole-file rebase its broad BIOS/ACPI/storage/APIC stack without selective review.
- Issue #825's device-ownership boundary is materially improved: no destructive sizing until BM-off, BIOS ownership claim, SMI disabled, and HCHalted/reset are verified. Remaining gates include exact hardware-spec review of the supported xHCI bootstrap-register layout, mapping/rollback behavior across physical controller families, and eventual hardware validation. No claim of full PCI/SMP production readiness is made.
- #827/#828 remain overlapping historical PCI BAR PRs. Keep them unmerged and do not overlay either implementation independently on #814.

## Exact-head audit provenance for this xHCI update

- The tested child tree head was `22e1ecf4c05b05c07d2344c86db45f63355c2502`; after merge into the feature branch, the six changed file blobs were verified identical at `501ad864707d3628a262f0f1f590bacb38fab6dd`.
- This audit append is documentation-only and requires its own fresh documentation-contract Build/Boot + Security checks. It does not re-run or supersede the exact-head kernel/QEMU evidence above.


## ACPI firmware-tail + Boot Protocol v1 snapshot lifetime — validated exact head (2026-12-24)

### Exact-head validation

- PR #848 head `99ea11edb9098a632a8fc7775b091b37853f0dba`
- Build/Boot run `51568739297`: **PASS** (kernel/boot build, host checks, ISO QEMU, Native BIOS QEMU)
- Security Architecture run `51568739317`: **PASS**
- #848 remains Draft. Its pinned base branch lineage is still diverged; do not treat the tested feature branch as mainline merge-ready.

### Correctness and security changes

- E820 Reserved remains denied by the ordinary ACPI RAM allowlist. A separate firmware-tail candidate is derived only from a narrowly bounded, page-aligned reserved extent contiguous with the highest large low-4-GiB usable range; overlap with the Boot v1 allocation, modules, framebuffer or kernel image invalidates the candidate.
- The reserved tail remains excluded from PMM and the RAM direct map. Firmware table bytes are mapped only through a distinct read-only, NX, uncached alias, after normal final page tables exist.
- ACPI discovery is moved after `paging_init()` and `paging_selftest()` because the table reader's aliases require `kernel_pml4`.
- The original Boot Protocol v1 handoff at physical `0x6000` is intentionally unmapped by the RAM-only paging transition. Therefore, after Boot v1 PMM initialization and before paging, the kernel snapshots the validated fixed header, bounded mmap records and bounded module records into static kernel-owned BSS. The late ACPI reader uses this owned snapshot and never dereferences the original handoff view after paging.
- No opaque boot-device payload is copied for ACPI because the ACPI memory-map admission path does not consume it.
- `scripts/test_native_stage2_memory_map.sh` now asserts bounded copy arrays/loops, snapshot ordering before paging, ACPI discovery ordering after paging/selftest and before heap, and rejects any late call with the original borrowed view. Existing CI path mapping executes this test with both ISO and Native BIOS build/boot gates.

### Runtime evidence

- ISO/GRUB: validated Multiboot2 RSDP; derived SeaBIOS reserved-tail candidate `0x5FFDF000 + 0x21000`; mapped root and table spans RO/NX/UC; discovered RSDT at `0x5FFE233B`; discovered and parsed MADT at `0x5FFE2263` (one CPU, one IOAPIC, five interrupt overrides).
- Native BIOS: kernel copied Boot v1 mmap/module metadata into owned storage, then explicitly logged `ACPI topology discovery skipped: no boot RSDP`. This is the correct optional-ACPI result for current native stage-2, which does not supply an RSDP; the original `CR2=0x601C` handoff-lifetime page fault is gone.
- Native storage: ATA PIO real-disk block-path self-test, native filesystem LBA boundary, `ATA PIO -> MBR -> ProsenjitFS persistent mount`, and ProsenjitFS format/mount/allocation/journal/recovery all passed in the same exact-head run.

### Dependency and merge posture

- Do not broaden the E820 reserved-memory exception.
- #848 is still Draft and behind/ahead its pinned #847 dependency history; synchronize only by a reviewed no-data-loss merge/rebase/port after the parent stack is reconciled. No mainline merge was performed.
- #847 current head has its own exact Build/Boot and Security PASS, but remains Draft on the APIC hardware-layer base. The broader APIC/SMP dependency graph remains separate from this ACPI mapping fix.


## Clean-base dependency stack and current-main input validation — 2026-12-24

### Current-main ACPI/APIC stack

- [PR #870](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/870) is the clean-base APIC/MSR/ACPI foundation on current main `e4037b9aa4d0e5100256e7f3222ed590411c4d27`. Head `8577bbf869b88432d79f0f4db5203caf09f9dbfd`, 30 paths ahead / 0 behind. Build/Boot `51572247497` PASS; Security `51572247574` PASS.
- [PR #871](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/871) is the six-path bounded ACPI root-reader child on #870. Head `d7ccb1bd211e43601fe408c870a0dab4ff1443e9`. Build/Boot `51573253103` PASS; Security `51573253034` PASS.
- [PR #872](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/872) is the 18-path bounded firmware-memory/Boot v1 snapshot grandchild on #871. Head `2d50a072a9d1e3a5a28083361a4cd486d5dc3aea`. Build/Boot `51573820103` PASS; Security `51573820006` PASS.
- Both ISO and Native BIOS QEMU passed on #872. ISO confirms bounded SeaBIOS firmware-reserved tail mapping via RO/NX/UC, RSDT/MADT discovery and parse. Native confirms Boot v1 mmap/module metadata copied to kernel-owned BSS before paging, explicit no-RSDP skip for current native stage-2, then ATA PIO real-disk, LBA boundary, ATA -> MBR -> ProsenjitFS persistent mount, ProsenjitFS journal/recovery and xHCI lifecycle reset=1/failures=0.
- The three PRs are non-draft/Ready for Review and GitHub reports mergeable in dependency order. None has independent approval yet. Merge order must remain #870, then #871, then #872.
- Original source wrappers #869, #847 and #848 are closed as superseded; #868 diagnostic-only child is also closed. All original branches remain in GitHub without deletion or history rewriting.

### Native PS/2 input capability follow-up

- PR #792 base refreshed to current main `e4037b9aa4d0e5100256e7f3222ed590411c4d27`, no rebase/force-push.
- Exact head `a244317ee37294c1b012062b6fda08025c6989af` adds a host test for non-destructive peek, invalid consume rejection, explicit consume and convenience read/consume.
- Build/Boot `51575419888` PASS, Security Architecture `51575419894` PASS. New regression marker `native input decoder/queue/peek-commit tests passed` confirmed.

### Outstanding integration risks

- #814 EDD3/native-root branch remains Draft and mergeable=false, 57 ahead / 22 behind current main; the mainline-only delta overlaps boot, IDT, kernel and build paths. Do not auto-port or rebase without a path-by-path conflict review.
- #843 MCFG parser remains Draft on a stale #814 base snapshot and changes ACPI root/Boot Protocol/build files. Do not retarget until #814 is reconciled and exact-head checks run.
- PCI BAR #828 stays Draft/unmerged. Preserve the no-overlapping BAR implementation rule, destructive-sizing rollback/fault-injection evidence, BDF quarantine and xHCI single-sizing-after-halt invariant.
- Main-based docs PRs #812 and #729 (and this handover #852) have non-draft/mergeable clean bases and green recorded exact-head workflows, but none has an independent approving review.



## GitHub state correction — exact-head and ancestry recheck (2026-12-24)

- Handover audit PR #852 exact head before this note: `9a2d6456d1f3a616e28ced27bbba05adbabc226e`. Build/Boot run `51576142508` and Security Architecture run `51576142470` both completed **PASS**. This is a documentation-only audit update; only the jobs selected by the documentation path policy are counted.
- PR #792 exact head: `a244317ee37294c1b012062b6fda08025c6989af`. Build/Boot `51575419888` and Security Architecture `51575419894` both **PASS** on that exact head.
- **Correction to the previous “current-main input capability” wording:** #792's base metadata points to current main `e4037b9aa4d0e5100256e7f3222ed590411c4d27`, but commit-graph comparison still reports **2 commits ahead / 15 behind** (diverged). The feature and mainline deltas overlap in `kernel/kernel.c`; the other changed paths are disjoint. A base-field refresh is not proof that those 15 mainline commits are in the feature branch. Do not describe #792 as fully synchronized or merge-ready until that ancestry/code integration is completed and exact-head CI is rerun.
- Main-based documentation PRs #729 and #812 remain ahead-only (5/0 and 2/0 respectively) with exact-head Build/Boot and Security checks passing. #852 is 21/0 ahead-only, with the exact-head checks above. All three still have no independent approving review.
- Clean-base APIC/ACPI stack remains #870 → #871 → #872. Its parent/child comparisons are ahead-only (30/0, 6/0, 20/0) and all six exact-head Build/Boot + Security workflows pass. No independent approving review is recorded on those three PRs.
- No PR was merged and no branch was force-pushed during this recheck. Older isolated runs and a green workflow do not replace current-base integration or an independent review.
