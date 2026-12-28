# ProsenjitOS SMP v1 — Acceptance Criteria

Status: proposed execution gate; not a claim that SMP v1 is complete.

## 1. Scope and supported configuration

SMP v1 means the current xAPIC implementation can boot and execute the validated multi-CPU kernel workload under UEFI/OVMF with:
- 2 virtual CPUs: BSP + 1 application processor (AP).
- 4 virtual CPUs: BSP + 3 APs.

The v1 claim is limited to those tested configurations and the exact boot/runtime paths below. It does not claim Native BIOS AP startup, x2APIC, CPU hot-plug/stop, eight-vCPU scalability, physical-hardware certification, arbitrary DMA ownership, or the absence of every possible concurrency race.

Native BIOS, no-APIC ISO, filesystem, security, desktop and other existing boot/regression gates remain mandatory regressions where selected by the dependency-aware CI policy. A Native BIOS boot is not counted as SMP runtime evidence unless it independently discovers, starts and validates APs.

## 2. Pre-merge boot gate

Before integration runtime tests:
1. Build the exact latest-main baseline and the exact SMP integration candidate with the same toolchain and boot artifacts.
2. Run the same UEFI/OVMF, ISO, no-APIC ISO and Native BIOS configurations used by CI.
3. Require all existing early-kernel/self-test milestones, including APIC MSR #GP fault-containment, paging, PMM, process/thread, IPC, ProsenjitFS and security checks. The reserved IA32_APIC_BASE write probe must read the register before and after the attempt; accept either exact-site #GP or an emulator-ignored write only when the read-back equals the baseline. A failed read or changed value is fatal. CPUID.APIC=0 must fail the BSP feature gate before this MSR probe is reachable.
4. Do not skip a failing self-test or weaken a hardware/fault-containment assertion merely to continue boot.
5. When a failure differs between local QEMU and CI, record CPU model, accelerator (TCG/KVM), firmware, QEMU command line, commit SHA and complete serial/debug log. Classify it only after reproduction.

A boot that hangs during any mandatory kernel self-test is a failed boot, not an SMP test skip.

## 3. Repeated multi-vCPU acceptance

Use one immutable kernel/ISO artifact per exact candidate SHA for each 50-run series. Recreate disposable OVMF variable storage for each boot where required; do not reuse mutable guest state in a way that masks a boot failure.

Required consecutive runs:
- 2-vCPU UEFI/OVMF: 50/50 successful boots.
- 4-vCPU UEFI/OVMF: 50/50 successful boots.

Every boot must emit and validate its expected CPU topology and all applicable runtime markers. At minimum:
- MADT topology matches the requested vCPU count.
- Exactly 1 AP (2-vCPU) or 3 APs (4-vCPU) reach ONLINE only after per-AP private descriptor/GS setup, READY publication, local timer and EOI proof, and scheduler admission.
- Reschedule IPI fanout and EOI reach every ONLINE AP.
- Each test's TLB shootdown invalidation/ACK completes for every active remote target before an owned page is reclaimed.
- Multi-CPU scheduler admission and CPL3 execution are valid.
- Process teardown removes current-process/current-thread and pending acquire/release ownership from every target before stack/address-space reclamation.
- Cross-CPU blocked IPC wakes on a different CPU, retries the syscall from its published USER frame, and resumes successfully.
- No fatal kernel error, CPU exception, triple fault, missing mandatory marker or unexpected QEMU exit occurs.

Remote AP timer tick/EOI seqlock reads during startup and admission must use a bounded retry policy: transient odd/changing sequence observations may retry, but a persistent unstable sequence or tick/EOI mismatch remains a hard failure. The legacy short snapshot API must remain fail-closed for its caller-defined budget.

The 2-vCPU test must use expected target counts derived from the actual topology; it must not require the 4-vCPU marker constants. The 4-vCPU test must verify all three remote APs, not just the BSP plus a selected pair.

A single failed or incomplete run resets that configuration's consecutive count to zero after the fix. Retrying the same failed artifact and counting a later pass as 50/50 is prohibited. Preserve a per-run serial/debug log, QEMU exit status/intentional marker-stop status, test index and exact source SHA. Once the final CPL3/IPC success marker is emitted, terminate that disposable QEMU instance cleanly instead of idling for the full per-boot timeout. Report the full 50/50 result for each configuration.

## 4. Functional and safety acceptance

All of the following must pass on the same integration candidate:

| Area | Required evidence |
| --- | --- |
| AP startup/lifecycle | INIT/SIPI delivery, trampoline admission, private GDT/TSS/IDT, GS identity, READY before ONLINE |
| CPU-local state | Correct local identity, stack/TSS RSP0, descriptor and per-CPU fault state |
| Scheduler | Shared run-queue synchronization, affinity, acquire/release pinning, multi-CPU scheduling and CPL3 handoff |
| Thread/process lifecycle | Creation, exit, remote quiescence, zombie/wait/reap, no stack reclaimed while current/pending/TSS-owned |
| IPC | Operation/waiter lifetime pins, blocked receiver wake from another CPU, saved USER-frame retry/resume |
| TLB | Active-CPU residency snapshot, remote invalidation, EOI-before-ACK ordering, generation ownership, retry/timeout quarantine |
| Memory | Paging-tree synchronization, PMM metadata serialization, no frame/page-table reclamation before all required acknowledgements |
| Segment/entry ABI | Per-thread FS/GS, SWAPGS and interrupt/syscall frame correctness on each participating CPU |

Required host/source regression coverage includes CPU-local identity, AP startup mailbox/trampoline, ticket-lock IF restore/FIFO/wraparound/contention, scheduler admission/locking, process reap admission, IPC/object lifetime, paging locks, PMM concurrency, TLB IPI/shootdown and segment/interrupt assembly contracts.

## 5. Existing regressions are part of the gate

The exact candidate's dependency-aware CI must execute—not silently skip or downgrade—the applicable:
- CI changed-path mapping and QEMU timeout-policy tests.
- Desktop scripts and DML unit tests.
- Security Control Center service validation and Security Architecture workflow.
- Timer/IRQ assembly frame and EOI checks.
- Strict kernel build, required boot-artifact build and architecture/documentation contracts.
- ProsenjitFS format/mount/allocation/journal/recovery and block-init diagnostics.
- exFAT formatter tests.
- ISO QEMU and Native BIOS QEMU regressions.
- No-APIC ISO test where required by the boot workflow.

A conditional skip is acceptable only when the dependency-aware policy proves the check is irrelevant to the changed paths. The run report must list every skipped job/step and its policy reason. A check named above may not be skipped for the SMP integration candidate.

## 6. Integration and merge controls

- PR #954 is the sole canonical SMP v1 integration PR. Its current dependency history is preserved; PRs #931, #940, #944 and #953 are not merged independently ahead of it.
- Integrate the latest main and required foundation changes without force-pushing or rewriting existing PR history. Keep pre-integration reference branches and exact SHAs.
- Resolve conflicts as a single-owner change. Review every changed path against latest main and the SMP parent implementation. No unrelated main feature, storage, PCI, VFS, desktop or security change may be dropped.
- The read-only test auditor may execute tests and report defects but must not edit source.
- Do not mark ready or merge before the complete diff review, independent approval, exact-head Build/Boot + Security success, both 50/50 boot series, and all functional acceptance gates.
- Record the exact tested head SHA and merge result SHA. Run the required verification again on the actual resulting main SHA. Do not report completion from a PR-head run alone.
- Close redundant dependency PRs only after their commits are proven present in the merged main history. Leave unrelated PRs untouched.

## 7. Explicitly deferred beyond SMP v1

These remain follow-up work and must not be silently represented as v1 guarantees:
- Repeated eight-vCPU and higher scalability / stress, including PRs #959 and #961. PR #968 adds one supplemental eight-vCPU UEFI/OVMF boot gate (all seven APs online, timer/EOI and IPI fanout, process/thread teardown, plus a three-remote-CPU TLB/IPC workload); this is a bounded smoke/integration test, not repeated eight-vCPU scalability acceptance or an expansion of the SMP v1 supported-configuration claim.
- Expanded fault-injection matrices beyond the safety-critical gates above.
- General asynchronous user-page/DMA pinning and IOMMU/IOVA ownership.
- x2APIC, CPU hot-plug/stop and physical-hardware certification.

A future DMA implementation must not permit an asynchronous device to retain a page after the kernel has made it reclaimable. Until a complete device/PMM lifetime contract is implemented and tested, unsafe DMA/page ownership must remain unavailable.

## 8. Baseline snapshot for this execution

The following immutable references were preserved before integration work:
- main: `b4cf95e1b9b4e487ceda9bcc230d5c43ebc4a4bc` at `safety/smp-v1-main-20261228`.
- PR #954 head: `eb42236746493b879be9fa09fa853b4a37161392` at `safety/smp-v1-pr954-20261228`.
- PR #960 head: `8597982fd310f01391beb4da3674bf96cdee84cf` at `safety/smp-v1-pr960-20261228`.

Baseline Build/Boot on main:
- Run [52265964814](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/52265964814): PASS.
- Its ISO, no-APIC ISO and Native BIOS logs emitted the APIC MSR fault-containment PASS marker and ProsenjitFS format/mount/allocation/journal/recovery PASS marker.
- This demonstrates the current CI environment did not reproduce the reported local early boot failure. It does not establish that a different local QEMU/CPU/accelerator configuration is fixed; reproduce and record that configuration before closing the report.

Baseline PR #954 four-vCPU evidence is documented in the PR's exact-head CI records. It is a bounded runtime milestone, not the repeated 50/50 v1 acceptance defined here.


### Supplemental eight-vCPU validation

Eight-vCPU UEFI runtime testing is supplemental and is not part of the SMP v1 acceptance claim. SMP v1's mandatory topology matrix remains UEFI/OVMF at 2-vCPU and 4-vCPU, each with 50 consecutive successful boots. The eight-vCPU validation remains available as a separate test on PR #959 or an explicit `workflow_dispatch` with `smp_8cpu_runtime=true`; its result must be reported independently and must not substitute for either v1 repeated series.
