# Development Work Ownership and Duplicate-Prevention Rules

Status: Proposed repository-wide engineering process
Applies to: every subsystem, bug fix, feature, test, refactor, and pull request

## Goal

Avoid wasted implementation time, conflicting changes, duplicated mechanisms, and regressions. A new PR must extend or deliberately replace the existing implementation; it must not create a parallel implementation by accident.

## Mandatory pre-work gate

Before writing code or opening a PR, the task owner must:

1. **Define the exact scope.** Name the behavior, subsystem, expected outcome, and acceptance tests. Split unrelated concerns.
2. **Search the repository.** Search symbols, call sites, data structures, tests, documentation, build scripts, and configuration for existing implementations and equivalent behavior. Inspect callers and ownership/lifetime rules, not only matching names.
3. **Inspect active work.** Review open PRs, their base/head branches, changed-file lists, patches, commit history, and CI state. Check dependent branches and commits already present in the target ancestry. Do not assume PR number order equals dependency order.
4. **Compare overlaps.** For every overlapping file/function, state whether the work is the same behavior or a distinct layer. Compare actual hunks and call paths; same-file overlap alone is not proof of duplication.
5. **Choose one implementation owner.** Reuse and extend the canonical implementation where possible. If parallel work is necessary, define exact file/function ownership and integration order before coding.
6. **Record the decision.** Update the subsystem ownership register below or the relevant subsystem document before implementation. Record the canonical API/function and tests.

If the gate finds an existing implementation, do not create another. Extend it, fix it in place, or document why a separate implementation is required.

## Subsystem ownership register

Keep this table current. Each subsystem should have one canonical implementation owner and one documented public/internal interface. Add rows as the architecture grows.

| Subsystem | Canonical implementation / entry points | Owner branch or PR | Required tests | Notes / dependencies |
|---|---|---|---|---|
| CPU topology and per-CPU state | `cpu_topology.*`, `cpu_local.*`, `cpu_runtime.*`, `cpu_arch.*`, `segment_state.*`, `user_segment_state.h`, `kernel_cpu.h` | #885 (topology/lifecycle), #886 (CPU-local/descriptor preparation), #887 (BSP GS/FS state) | Host tests; ISO/Native BIOS QEMU boot checks | BSP GS/SWAPGS is integrated; APs remain offline, private GDT/TSS is prepared but not loaded, user timer preemption and SMP scheduling remain gated |
| APIC, interrupt and timer routing | `apic.*`, `apic_hw.*`, `idt.asm`, timer/IRQ paths | Record current owner before changes | APIC/IRQ unit and QEMU tests | Do not add a second interrupt-routing path |
| Scheduler and thread lifetime | `thread.c`, `thread_lifetime.*`, scheduler queue and CPU-local current-thread paths | Record current owner before changes | Lifetime stress; scheduler/QEMU tests | Keep queue, registry, CPU execution references distinct and documented |
| Objects, handles and capabilities | `object.c`, handle-table and capability APIs | Record current owner before changes | Object/handle/capability self-tests | One canonical refcount and handle-validation implementation |
| Wait coordinator and waitable owners | `thread.c`, `object.c`, wait registration/coordinator APIs | Record current owner before changes | WaitAny/WaitAll mixed-owner and blocking tests | EVENT/PROCESS/THREAD adapters must use the shared coordinator |
| Process lifecycle and syscalls | `process.c`, `syscall.c`, process registry APIs | Record current owner before changes | Process lifecycle, wait/reap and syscall tests | Retain/release and teardown ownership must be explicit |
| Address spaces and usercopy | `address_space.*`, `usercopy.c`, paging paths | Record current owner before changes | Pin/unpin, mapping and usercopy tests | Do not create parallel user-range validation/copy helpers |
| ACPI discovery | `acpi_root.c`, `acpi_madt.c`, `acpi_fadt.c` and firmware reader | Record current owner before changes | ACPI parser host tests; boot tests | Reuse bounded/checksummed parser and reader interfaces |

The table is an index, not a claim that every subsystem is complete or SMP-safe. Verify current code and status before relying on it.

## Required PR description

Every implementation PR must include:

- **Scope:** exact behavior being changed.
- **Existing implementation checked:** files, symbols, APIs and tests inspected.
- **Active PR/branch overlap:** PR numbers/branches and overlapping files/functions; write "none found" only after checking.
- **Reuse decision:** what canonical implementation is reused/extended, or why a separate path is necessary.
- **Ownership:** exact files/functions owned by this PR; identify any shared files and coordinate with their owners.
- **Dependencies:** required base branch/PR and integration order.
- **Tests:** new regression test(s), commands/workflows, and results at the exact tested head SHA.
- **Non-goals and limitations:** especially concurrency, SMP, hardware, and runtime claims not yet validated.

A PR with unclear ownership, unexplained overlapping behavior, or missing dependency mapping must remain Draft until resolved.

## Change coordination rules

- One canonical implementation per behavior. Avoid duplicate helpers, parallel state variables, alternate registries, and competing lifecycle paths.
- Do not split edits to the same critical function across concurrent PRs unless ownership of exact hunks and merge order are agreed and recorded.
- Before each push, refresh the target branch and relevant open PR heads; re-run overlap checks because the active set changes.
- If two PRs independently implement the same behavior, stop and reconcile before further coding. Select one canonical patch, port only unique tests/fixes, and close or retarget redundant work with an explanation.
- A refactor must not silently introduce a second API or state owner. Migrate callers and remove the old path only after tests prove equivalence.
- Update this register and PR descriptions when ownership moves or a canonical interface changes.

## Pre-merge duplicate and integration checklist

- [ ] Current PR head SHA and base SHA recorded.
- [ ] Open PRs and dependency ancestry refreshed.
- [ ] Changed-file and function/hunk overlap reviewed against active PRs.
- [ ] No duplicate implementation, registry, state machine, or test harness introduced.
- [ ] Shared-file ownership and integration order documented.
- [ ] Existing behavior covered by regression tests; new behavior has focused tests.
- [ ] Required CI passes on the exact current head SHA.
- [ ] Integrated result rechecked after dependency/base changes.
- [ ] No unsupported SMP, security, or hardware-validation claims.

## Audit log

Record material ownership changes and duplicate-work resolutions here, with date, PR/commit, decision, and tests. Do not record a review as complete until the exact source revisions were inspected.

- 2026-12-21: Initial policy drafted. PRs #788, #789 and #790 were compared at their then-current heads. Shared files were found, but the inspected changes had distinct responsibilities; no confirmed duplicate implementation was identified. This was a scoped review, not a proof that the entire repository contains no duplicates.

- 2026-12-26: PR #886 ports the bounded CPU-local registry and pure per-CPU GDT/TSS descriptor builder from the stale SMP source branch into the #885 current-main dependency chain. The port deliberately excludes scheduler, AP startup, GS_BASE, and SWAPGS paths. Host tests validate metadata/descriptor invariants; ISO QEMU validates integrated kernel build/boot.
