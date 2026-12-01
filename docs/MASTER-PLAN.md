# ProsenjitOS — Master Plan

**Authority:** The only implementation roadmap for ProsenjitOS.  
**Companions:** [ARCHITECTURE.md](ARCHITECTURE.md) defines topology and ownership; [TECHNICAL-SPECIFICATION.md](TECHNICAL-SPECIFICATION.md) defines normative contracts and tests.  
**Status:** Target plan. Every implementation claim requires current source and exact-commit evidence.  
**Conflict rule:** If a PR, issue, README checkbox, old roadmap or historical log conflicts with these three documents, stop and reconcile it here before implementation. Do not create another roadmap.

## 1. Mission and completion definition

ProsenjitOS is one independent native operating system with one kernel authority and one native hardware/security foundation. The target is to run:
1. Native ProsenjitOS applications through the native ABI.
2. A declared, tested subset of Linux ELF applications through a Linux/POSIX compatibility runtime.
3. A declared, tested subset of Windows PE32/PE32+ applications through a ProsenjitOS-owned Windows user-mode runtime.

All paths use the same OS installation, desktop/session, native services and hardware authority. No Windows/Linux kernel, second OS installation, full VM as the normal application path, or Wine runtime dependency is part of the target.

Completion does not mean every checkbox is ticked. It means every release-critical subsystem has stable contracts, implementation, security boundary, failure/recovery behavior, integration tests, reproducible build and release evidence; unsupported features are explicitly classified. Universal application or hardware compatibility is not a realistic completion criterion.

### Product invariants

- One ProsenjitOS OS/kernel authority; no second guest OS kernel.
- Native applications never pass through guest compatibility shims.
- Linux and Windows ABIs remain separate from each other and from the native ABI.
- ProsenjitFS is the native filesystem format/provider in the target user-space VFS stack; current kernel-resident VFS/ProsenjitFS code is transitional and is migrated only after the Phase 1–3 gates.
- Native drivers are preferred. Foreign drivers are isolated and brokered; never load arbitrary .sys/.ko as native kernel modules.
- Kernel authority, capabilities, memory protection, device access and security policy cannot be bypassed by compatibility runtimes or AI.
- Complex services move to user space incrementally, only after ABI, lifecycle, isolation and recovery gates pass.
- No silent success stubs, silent backend fallback, guessed filesystem mounts or unverified claims.

## 2. Three-document rule

Accepted Architecture Decision Records (ADRs) are maintained under [docs/decisions/](decisions/README.md). They preserve rationale and rejected alternatives; the three core documents remain the operational source of truth and must reflect every accepted decision.

| File | Owns | Does not own |
|---|---|---|
| docs/MASTER-PLAN.md | Phase order, dependencies, priorities, milestones, gates, release strategy and handoff | Low-level field layouts or historical event logs |
| docs/ARCHITECTURE.md | Whole-OS topology, component ownership, trust boundaries and data/control flows | Competing phase sequence or volatile implementation status |
| docs/TECHNICAL-SPECIFICATION.md | ABI/API contracts, data formats, lifecycle, errors, security invariants and tests | Independent project roadmap or unsupported completion claims |

AGENTS.md remains repository operating instructions. README.md is the entry point. docs/DEBUG_LOG.md and existing dated implementation/audit logs remain historical evidence, not planning authorities. Do not create additional subsystem plan/status documents. Add durable requirements to one of the three core documents; add dated evidence to logs.
### Consolidation coverage map

The former standalone documents were reviewed as source material. Their durable requirements now belong in these core locations; historical event-by-event implementation evidence remains in the retained logs.

| Former source document(s) | Consolidated destination |
|---|---|
| ROADMAP.md; COMPATIBILITY-FIRST-IMPLEMENTATION-MODEL.md | MASTER-PLAN.md §§3–8; ARCHITECTURE.md §§1–5; TECHNICAL-SPECIFICATION.md §§1, 7–10, 15 |
| UNIFIED-OS-ARCHITECTURE.md; V2-UNIFIED-APPLICATION-RUNTIME.md; ARCHITECTURE.md | ARCHITECTURE.md §§1–12; TECHNICAL-SPECIFICATION.md §§3–4, 7–10 |
| BOOT.md; BOOT-ARCHITECTURE.md | TECHNICAL-SPECIFICATION.md §2 (Boot Protocol v1, BIOS/E820, GRUB/Multiboot2, UEFI, memory ownership and acceptance tests) |
| FOUNDATION-AUDIT.md; NATIVE-SPAWN-CONTRACT.md; PROCESS-LIFECYCLE.md; IPC.md; FS13-LIFETIME-CONTRACT-AUDIT.md; SCHEDULER-AWARE-MUTEX-PREREQUISITES.md | TECHNICAL-SPECIFICATION.md §§3–4 and 26; source-backed findings remain in FOUNDATION-AUDIT-LOG.md and NATIVE-SPAWN-IMPLEMENTATION-LOG.md |
| FILESYSTEM.md; FILESYSTEM-INTEGRATION.md; NTFS-WRITE-STATUS.md; PROSENJITFS-ENCRYPTION-DESIGN.md; PROSENJITFS-PERMISSIONS-AND-ENCRYPTION.md | TECHNICAL-SPECIFICATION.md §5 (ProsenjitFS v1 layout, journal, permission boundary, release gates, provider and removable-media status) |
| DRIVER-MODEL.md; UNIVERSAL-DRIVER-COVERAGE.md; USB-HOTPLUG-RUNTIME-GATES.md | ARCHITECTURE.md §3.4; TECHNICAL-SPECIFICATION.md §6; phase order in MASTER-PLAN.md §§4.9–4.10 |
| WINDOWS-APP-INSTALLATION.md | MASTER-PLAN.md §§4.5, 4.6, 4.8; ARCHITECTURE.md §§5, 7; TECHNICAL-SPECIFICATION.md §§8, 11 |
| DESKTOP-IMPLEMENTATION-PLAN.md | MASTER-PLAN.md §§4.7–4.8; ARCHITECTURE.md §6; TECHNICAL-SPECIFICATION.md §18 |
| AI-AUTONOMOUS-SECURITY.md; SECURITY-MALWARE.md; SECURITY_MODEL.md | ARCHITECTURE.md §§8, 12; TECHNICAL-SPECIFICATION.md §§12, 19, 23, 28 |
| SYSTEM-HEALTH-MONITORING.md | ARCHITECTURE.md §9; TECHNICAL-SPECIFICATION.md §§13, 20, 22, 25, 27 |
| CI-VALIDATION-POLICY.md; REGRESSION-MATRIX.md | MASTER-PLAN.md §7; TECHNICAL-SPECIFICATION.md §§15, 22, 27 |
| PROJECT-STRUCTURE.md | TECHNICAL-SPECIFICATION.md §14; verify the live repository tree before edits |
| ORIGINALITY.md; DESIGN_NOTES.md | ARCHITECTURE.md §1; TECHNICAL-SPECIFICATION.md §16; repository-wide rules in AGENTS.md |
| Former README.md vision/security/AI/Office/OneDrive/release-hardening content | ARCHITECTURE.md §§1, 8, 12; TECHNICAL-SPECIFICATION.md §§8, 12, 16, 19, 23–25, 28; current README.md is entry-point only |
| DEBUG_LOG.md; FOUNDATION-AUDIT-LOG.md; NATIVE-SPAWN-IMPLEMENTATION-LOG.md; DESKTOP-IMPLEMENTATION-LOG.md | Retained as chronological evidence/logs; not competing specifications |

The consolidation is complete only if each durable requirement has exactly one normative owner among the three core documents. Other core documents link to that owner instead of duplicating a competing version.

## 3. How to select the next task

At every work session:
1. Read AGENTS.md and all three core documents.
2. Read the latest relevant log entry; inspect current default-branch source, headers, callers, tests, build rules and workflows.
3. Inspect open PRs/issues and recent commits for overlap, dependencies and stale branches.
4. Identify the earliest unmet dependency gate—not the easiest task or newest feature.
5. Produce a source-backed gap table: source/symbol, current behavior, missing behavior, security/lifetime risk, tests, exact commit and workflow evidence.
6. Work on one coherent dependent milestone/PR. Independent research/specification may proceed in parallel only if it does not assume an unfinished interface.
7. Run relevant exact-head checks and inspect logs. Update core documents only for durable design changes and append dated factual evidence to docs/debug/daily/YYYY/MM/YYYY-MM-DD.md; create an incident record only for a significant unresolved defect.
8. Never claim completion because a design exists, a parser accepts one sample, a PR is open/approved, or an older commit had green CI.

**Dependency rule:** A later phase cannot begin implementation until prerequisite exit gates pass. A failed gate stops dependent work. Fix it first; do not work around it with stubs, duplicate subsystems or security bypasses.

## 4. Canonical implementation sequence — Phase 0 to Phase 10

This is the authoritative sequence. It supersedes older broad roadmap numbering and desktop/compatibility sub-roadmaps. Work may be split into smaller PRs, but dependency order cannot change without reviewed owner approval.

### Phase 0 — Specification, source baseline and engineering contracts

**Goal:** establish the real baseline and freeze interfaces before dependent implementation.

- Audit source, tests, build, workflows, open PRs and existing implementations.
- Reconcile boot, memory, process/thread, scheduler, object/capability, syscall/usercopy, IPC, VFS/ProsenjitFS, device broker, security and desktop boundaries.
- Define versioning, ownership, permissions, errors, resource limits, timeout/cancel, teardown, rollback and test identifiers.
- Classify items as Implemented, Implemented-not-fully-verified, Partial, Planned, Deferred or Unsupported with source/test evidence.
- Maintain one compatibility matrix using Supported, Partial, Experimental and Unsupported tiers.

**Exit gate:** approved three-document architecture/specification; source-backed gap inventory; no conflicting implementation order; critical interfaces have owners and measurable tests. Documentation approval is not code completion.

### Phase 1 — Native microkernel core, process execution and security foundation

**Goal:** make the native OS foundation trustworthy enough to host isolated services and later compatibility runtimes.

Order:
1. Re-audit boot protocol and native BIOS/GRUB paths; preserve working boot paths. Complete normalized handoff and producer validation. UEFI is a separate future producer.
2. Stabilize PMM/VMM/address-space invariants, user/kernel boundaries, W^X/NX, ownership, mapping rollback, TLB invalidation and resource limits.
3. Stabilize interrupt/exception entry, context-frame ABI, TSS RSP0/IST ownership and scheduler handoff.
4. Complete transactional native process launch: non-runnable construction, executable admission, ELF load, user stack, initial CPL3 frame, initial thread, capabilities/policy, final publication and reverse-order rollback.
5. Complete process/thread exit, wait/reap preflight, exactly-once cleanup, references, stack ownership and retryable teardown.
6. Verify capability/object enforcement, usercopy fault recovery, syscall ABI and deterministic errors.
7. Resolve the driver/device trust boundary required by the kernel foundation. No dependent user-mode service migration until device authority and cleanup are safe.
8. Keep single-CPU status explicit until scheduler, run queue, locks, usercopy fault state, TLB and object lifetimes are proven SMP-safe.

**Exit gate:** real scheduler-created CPL3 process launch and return; malformed ELF/admission/argument rejection; failure injection at allocation/mapping/publication boundaries; no partial process publication or leaks; wait/reap failures leave resources retryable; capability-denial and cross-process isolation tests; ISO and native BIOS QEMU regression; required exact-head Build/boot and Security workflows pass.

### Phase 2 — Native object lifecycle and guest HANDLE/FD foundations

**Goal:** stable typed objects before guest runtimes depend on them.

- Typed native object references with generation/stale-reference protection, stable acquire/release semantics, reference-counted lifetime, exactly-once type-specific finalization and access checks.
- Stable handle lookup-acquire pins the object for the full operation; close/duplicate/transfer and final release have explicit synchronization and retry-safe teardown semantics.
- Separate per-process Windows HANDLE table and Linux FD/file-description table; never alias guest values to native pointers or each other.
- Define duplicate/close/inherit/close-on-exec/wait/cancel, object-type checks, access masks, exhaustion and process teardown.
- Preserve VFS mount/vnode/provider ownership; a file-operation busy gate is not an object-storage reference. IPC waiters and pending operations hold explicit lifetime references.
- Define synchronization objects and wait semantics only for named runtime targets; do not claim SMP safety until object/table locking and atomic reference semantics are tested.

**Exit gate:** lifecycle, stable lookup-acquire versus close, stale ID, type confusion, rights escalation, cross-process, refcount overflow/underflow, finalizer exactly once, exhaustion, duplicate-close, waiter cancellation, VFS lifetime and teardown tests; native process regression remains green.

### Phase 3 — Native VFS namespaces, IPC and shared-memory adapters

**Goal:** safe common resource services while preserving guest namespace semantics.

- Migrate the current kernel-resident VFS/ProsenjitFS foundations toward the target restartable user-space VFS and ProsenjitFS service/provider model. Kernel retains capability/object enforcement, memory/IPC primitives, block-device authority and DMA/IOMMU/IRQ enforcement; VFS owns namespace and filesystem policy.
- Preserve the existing on-disk format and tested filesystem behavior during extraction. Do not create a parallel second VFS/filesystem implementation; use a compatibility facade or staged provider boundary until the new service passes parity and recovery gates.
- Separate Linux POSIX path/mount namespace and Windows UTF-16 drive/device/path namespace, case rules, sharing, reparse/link behavior and error adapters.
- Versioned IPC contracts with generation-bound endpoint identity (C-01), immutable request identity and duplicate/response correlation (C-02), and strict message/buffer validation including checked bounds and TOCTOU protection (C-03); detailed contracts are normative in TECHNICAL-SPECIFICATION.md §4.4.1–§4.4.3.
- Capability transfer/attenuation, bounded copy transport, shared-memory lifetime, deterministic timeout/cancel/death cleanup and service crash recovery remain dependent on their own contracts and gates.
- Shared-memory/page mapping only after ownership, permissions, synchronization, revocation and teardown are complete; copy IPC is baseline.
- Exit gate includes VFS/provider service crash and restart, stale-generation rejection, mount drain/open-handle lifetime, block-device capability revocation, filesystem differential tests and rollback/recovery.

**Exit gate:** path traversal and namespace isolation; cross-process capability/IPC; oversized/malformed messages; peer death, timeout, cancellation, revocation and queue exhaustion; mount/provider lifecycle and stale-handle tests.

### Phase 4 — Linux/POSIX application compatibility

**Goal:** run a small named Linux application subset on the native kernel.

- Separate Linux ELF startup from native ELF startup.
- Define guest register/stack/TLS/auxv and architecture contract.
- Implement versioned Linux syscall translation and FD semantics; never dispatch guest syscall numbers directly to native syscall IDs.
- Add required libc-facing behavior incrementally: errno, signals, threads, futex/synchronization, clone/process, poll/epoll, mmap, pipes/sockets and filesystem behavior.
- Preserve Linux memory ordering, atomic, signal-frame, process and error semantics.
- CPU architecture support is independent from ELF/API support. Same-ISA first; cross-ISA DBT is optional and separately gated.

**Exit gate:** named real Linux binaries/versions pass positive, negative, boundary, permission, lifecycle and regression tests; unsupported calls fail deterministically; no POSIX-subset-to-full-Linux claim.

### Phase 5 — Windows PE loader and DLL/API-set resolver

**Goal:** safely load declared Windows executable formats before broad API work.

- User-space PE32/PE32+ parser/loader with machine/bitness/feature validation, DOS/PE headers, sections, relocations, imports, exports, TLS, exception/unwind metadata and strict bounds.
- Versioned Windows Compatibility Symbol Registry keyed by guest module/API-set identity, architecture/context, name/ordinal, function/data kind and ABI/semantic contract.
- Bounded offline import/export inventory and coverage report; deterministic sandboxed DLL search; API-set contracts; forwarded/delay imports; dynamic lookup; app-private dependencies; module reference lifetime and partial-load rollback.
- Windows startup state and process-image rollback.
- Do not confuse kernel-side PE inspection or NT driver metadata with a runnable user-space PE loader.

**Exit gate:** fuzzed malformed-image parser; valid image mapping and permission tests; relocations/import resolution; DLL lifetime; rollback; minimal controlled Windows console image. Parser-only success is not execution compatibility.

### Phase 6 — Windows Win32/NT user runtime and system semantics

**Goal:** support a declared Windows user-mode API subset.

- Separate Win32 and NT status/error semantics, HANDLE object model, UTF-16 path and namespace, Registry Engine, process/thread/synchronization, TLS, PEB/TEB, async I/O and cancellation.
- Implement SEH/exception records/context and x64 unwind behavior only for tested subsets.
- Classify API behavior as equivalent native operation, native service, composite implementation or unsupported.
- Keep Windows app compatibility in user space; kernel changes only for verified missing primitives.
- Registry is a distinct virtual hive/key/value service, not a folder alias.

**Exit gate:** named API/application conformance, malformed structures, access denial, handle lifetime, async cancellation, process/thread cleanup, SEH/unwind failures and deterministic unsupported errors.

### Phase 7 — Graphics, audio, networking, input and desktop integration

**Goal:** supported guest applications appear as normal applications on the one ProsenjitOS desktop.

- Keep native display/window service authoritative; use supported display stack rather than inventing a second desktop.
- Define native graphics backend and guest API frontends; Vulkan, OpenGL and Direct3D are separate contracts.
- Optional Direct3D-to-Vulkan translation (DXVK/vkd3d-style) requires license/provenance/security/portability review; references are not automatic runtime dependencies.
- Define GPU resource ownership, command validation, fences/synchronization, shader cache, presentation, device loss/reset, memory budgets and software fallback.
- Audio adapters define endpoints, formats, buffering, latency, clocks, callbacks/events, hotplug and permissions.
- Input/HID/controller, keyboard layout, pointer, focus, clipboard and window-message translation.
- Multimedia codecs/container support require format/profile, sandbox, licensing/provenance and hardware-acceleration evidence.
- Networking uses native services with guest-specific socket semantics and application policy.

**Exit gate:** named application rendering/audio/input/network tests; resource isolation, permissions, device loss/reset, process crash and fallback behavior; one desktop/session; exact GPU/backend/API support tiers. Window creation alone is not graphics compatibility.

### Phase 8 — Package, dependency, installer and application management

**Goal:** safe transactional application lifecycle.

- Native and guest package manifests, identity, provenance, signature/hash, architecture, version and dependency metadata.
- Per-app profile, private libraries, controlled search paths, Registry/config/data view and capabilities.
- Transactional install/update/uninstall, journal/recovery/rollback and interrupted-operation handling.
- EXE/MSI detection/parsing does not authorize arbitrary installer code. Custom actions remain untrusted and sandboxed; elevation is explicit.
- Application manager/launcher integrates with the same desktop.

**Exit gate:** trusted/rejected package paths, dependency resolution, interrupted transaction recovery, rollback, launch, update, uninstall, privilege and per-app isolation tests.

### Phase 9 — Isolated user-mode driver/device framework (UMDF-first compatibility)

**Goal:** extend device support without expanding kernel trust unnecessarily, with Windows UMDF 2 as the first explicitly scoped foreign framework candidate.

- Native drivers remain preferred; standard protocol/class drivers are the second coverage layer.
- Build an isolated user-mode driver host and device broker with private address spaces and capability-scoped device access.
- Start with one exact UMDF 2 framework version and one suitable device class. Specify only a tested subset of framework callbacks, queues, requests, PnP/power, synchronization, cancellation, completion and device-interface behavior.
- Device broker owns device identity, resource grants, DMA/IOMMU or safe bounce-buffer policy, IRQ/MMIO/port-I/O, watchdog, reset and quiescence.
- Define request lifecycle, cancellation, timeout, outstanding I/O cleanup, bounded restart and crash-loop quarantine.
- UMDF package/signature inspection or framework metadata parsing is not proof of binary execution compatibility. Unsupported APIs and unsafe resource paths fail closed. No universal UMDF support claim.

**Exit gate:** exact framework/device-class corpus; host isolation; driver crash/hang/malformed request; capability revocation; DMA cleanup; IRQ unregister; in-flight I/O cancellation; PnP/power transitions; reset and device-quiescence tests. Physical claims require physical hardware evidence.

### Phase 10 — Restricted WDM/KMDF and other foreign kernel-driver research

**Goal:** optional, narrowly scoped research only after native, protocol/class and UMDF-first user-mode driver stacks are stable.

- Select one exact WDM or KMDF framework/version and one device class; treat Linux .ko compatibility as a separate research track, not a shared driver ABI.
- Specify exact binary ABI, structures, calling convention, IRP/IO_STACK_LOCATION, pending/completion/cancel, MDLs, IRQL, PnP/power, DMA, interrupts, trust and rollback.
- Keep compatibility host isolated and brokered. Never load arbitrary .sys/.ko into native kernel. Prefer a user-mode or mediated implementation whenever feasible.
- This phase is optional and is not a prerequisite for broad application compatibility; unsupported drivers remain Unsupported.

**Exit gate:** framework-specific conformance, threat-model, privilege, device and recovery tests. No foreign kernel driver receives unrestricted native-kernel authority.

## 4.11 Platform-readiness milestones and release gates

These milestones are mandatory for a broadly installable desktop release, but they do not reorder the active Phase 1 engineering priority. They may be split into dependent PRs; each milestone must retain a single owner, test corpus and evidence record.

### P-UEFI — UEFI boot and installation
- **Specification:** Boot Protocol v1 producer contract, memory-map normalization, reserved-object inventory, ExitBootServices retry rules and post-exit restrictions are normative in TECHNICAL-SPECIFICATION.md §2.
- **Implementation:** add a native x86-64 UEFI application/loader that produces the same normalized handoff as BIOS/GRUB; preserve working BIOS/GRUB paths.
- **Installer:** implement GPT/ESP discovery and creation, EFI System Partition layout, boot-entry/fallback-path installation, uninstall/repair and safe rollback. Keep fixed-LBA BIOS bootstrap independent of GPT/ESP.
- **Trust:** add Secure Boot only after key ownership, signing, revocation, update and recovery policy are implemented. Measured boot is conditional on a trustworthy measurement root.
- **Exit gate:** OVMF/UEFI QEMU plus at least two recorded physical UEFI systems; cold boot, reboot, stale-map-key retry, descriptor normalization, memory ownership, install/upgrade/repair/uninstall, boot-entry fallback and recovery. Secure Boot is a separate gate and cannot be inferred from ordinary UEFI boot.

### P-MEM — memory above the early 1 GiB limit
- Extend PMM/VMM and all physical-address consumers to support RAM above 1 GiB; do not silently cap the installed-memory view or truncate descriptors.
- Prove page allocator coverage, high-memory mapping/unmapping, kernel mapping-window policy, page-table construction, DMA constraints, reserved-range exclusion, allocation failure rollback and reclamation.
- **Exit gate:** deterministic sparse/high-address fixtures and QEMU memory configurations above 1 GiB, then physical systems with more than 1 GiB; allocate/touch/release memory across the boundary, test fragmentation, exhaustion, reservations, page-table teardown and no alias/leak. Release claims state the tested RAM range.

### P-HW — reference hardware and compatibility matrix
- Maintain one normative device matrix in TECHNICAL-SPECIFICATION.md §6.6: platform profile, exact device IDs/revisions, firmware, driver/provider, tested features, limitations, test level and evidence link.
- Define minimum, reference and extended profiles. Begin with a deliberately narrow x86-64 baseline; add devices only after repeatable test evidence.
- **Exit gate:** each release lists exact tested machines/devices and Supported/Partial/Experimental/Unsupported tier. No generic claim such as “USB”, “Wi-Fi”, “GPU” or “all modern PCs” without exact class/device evidence.

### P-SVC — platform services and power lifecycle
- Implement ACPI/platform discovery, clock/time, network link and socket services, thermal/battery telemetry, power policy, suspend/resume and device reinitialization only after kernel/HAL contracts and device ownership are stable.
- Suspend/resume must coordinate DMA quiescence, storage flush, service checkpoint, interrupt/timer restore, device reset/re-enumeration and recovery from partial resume.
- **Exit gate:** per-device power-state matrix; repeated suspend/resume, lid/battery/thermal transitions, network reconnect, storage integrity, DMA revocation and injected device/service failure. Unsupported systems must remain safely awake or report the unavailable capability.

### P-AI — AI security and administration
- Implement the policy/decision service only after identity, capabilities, telemetry provenance, file admission, quarantine and recovery primitives are enforced independently of AI.
- AI is advisory and policy-bounded: no direct kernel authority, unrestricted shell, silent privilege grant or unreviewed destructive action. Timeout, malformed output, provider outage and prompt/data injection fail closed to deterministic local policy.
- **Exit gate:** adversarial prompt/data injection, false positives, provider offline/timeout, malformed/conflicting response, resource exhaustion, auditability, user consent and recovery tests. AI unavailability must not disable baseline security.

### P-CLOUD — OneDrive-style cloud synchronization
- Deliver as an optional user-space provider over the native VFS, credential and network services; never a kernel dependency or permission bypass.
- Gate authentication/token storage, selective sync, conflict semantics, offline queue, resumable transfer, integrity, deletion safety, quota, privacy and account isolation.
- **Exit gate:** token revoke/expiry, duplicate events, conflict, disk full, partial transfer, clock skew, provider outage, account switch and crash/restart tests. State exact provider/API/version and do not imply desktop Office support.

### P-PERF — measurable performance budgets
- First capture reproducible baselines on each reference profile; then approve numeric budgets for boot/session startup, idle CPU/RSS, input latency/frame pacing, IPC, storage, network, update/install and recovery.
- Every budget names workload, machine, power mode, build/compiler, warm/cold state, sample count, percentile/variance, measurement tool and regression tolerance.
- **Exit gate:** repeated measurements with variance reporting, no regression beyond approved tolerance without a documented waiver. Do not invent cross-hardware universal numbers.

## 5. Cross-cutting requirements

### Seven mandatory contracts

1. ABI/syscall: versioned Native/Linux/Windows contracts; validate numbers, widths, pointers, lengths, structure sizes, strings, errors and calling conventions.
2. IPC/shared services: endpoint identity, capabilities, bounds, ownership, synchronization, timeout/cancel, backpressure, peer death, restart and cleanup.
3. Filesystem/namespaces: separate guest namespace semantics; mount/path traversal/reparse/symlink/case/Unicode/permission policy.
4. Driver isolation: IOMMU or safe bounce buffers, DMA lifetime, IRQ/MMIO ownership, watchdog, reset, cancellation, quiescence and teardown.
5. Compatibility matrix: Supported / Partial / Experimental / Unsupported per exact binary/API/architecture/backend/version.
6. Package/dependency/rollback: provenance, signatures/hashes, dependency graph, transaction, recovery and rollback.
7. Determinism/telemetry: stable test IDs, exact commit/environment, bounded privacy-safe diagnostics and reproducible failure traces.

### Five non-negotiable rules

- Version stable ABIs and test backward-compatible client/service pairs.
- Fail closed on malformed, unsupported, unauthenticated, ambiguous or over-budget requests.
- No silent fallback; expose selected backend and degraded behavior.
- Restart services only after authority/resources are revoked and safely quiesced; bound retries and quarantine crash loops.
- Every regression records fixture, expected/actual result, test ID, exact commit, environment and failure trace.

## 6. Compatibility support tiers

- **Supported:** exact declared row passes positive, negative, boundary, permission, lifecycle, security and regression tests on recorded environment.
- **Partial:** useful bounded subset works; missing behavior and deterministic failure modes are listed.
- **Experimental:** incomplete, unstable, opt-in or development-only; not production-ready.
- **Unsupported:** not implemented or intentionally denied; deterministic error, no success stub.

A tier never propagates automatically to another app version, CPU architecture, GPU, driver, API level or codec.

## 7. Global engineering gates

Every implementation PR must:
- State earliest unmet phase and exact acceptance criterion.
- Show source-backed current behavior and gap.
- Reuse existing implementation; do not duplicate kernel, FS, USB, scheduler or broker subsystems.
- Add success, malformed, boundary, permission-denial, resource-exhaustion, timeout/cancel, rollback and teardown tests as applicable.
- Build on exact candidate SHA and run relevant exact-head workflows.
- Inspect workflow job logs; skipped, queued, cancelled-before-steps or offline-runner results are not passes.
- Use the runner-selection policy defined in the workflow: prefer the configured self-hosted Linux x64 runner when confirmed online; otherwise use the configured GitHub-hosted fallback. Record the actual runner and never report queued, skipped, cancelled-before-steps or unavailable-runner checks as PASS.
- Record QEMU evidence where applicable and physical hardware evidence separately.
- Update the three core documents only for durable design changes; update dated logs for implementation evidence.
- Accepted architecture decisions live under docs/decisions/ and must be reflected in ARCHITECTURE.md, TECHNICAL-SPECIFICATION.md and the phase plan; decision records do not override those canonical documents.
- Do not merge until review, branch protection and required exact-head checks are satisfied.

## 8. Current checkpoint and handoff — 2026-12-01

**Live documentation-PR status (rechecked before this update):** PR #669 is OPEN, Ready for Review (not Draft), mergeable according to GitHub's current conflict estimate, and UNMERGED. Current head before the gap-fix commit is `459cb1d7c9968b38cfabb6f83ed7ffe81c4bc6c0`; base is `main`. Exact-head Security and Build/Boot workflows reported SUCCESS on that pre-update head (runs [46574821384](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46574821384) and [46574821661](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46574821661)). These results do **not** validate commits added by this update. No merge is authorized or performed.

The PR's long-form historical tracking below records dependency snapshots from earlier checkpoints. Treat those PR states, SHAs and workflow outcomes as historical evidence only; always re-query live PR metadata and exact-head workflows before implementation or merge. Mergeability is only GitHub's conflict estimate, not approval or release readiness.

- **PR #642** (transactional process wait/reap): Open, non-draft, reported mergeable. Latest PR comment (2026-11-30) says no approving review is recorded; protected-main requires an independent approval. Draft PR #665 is a separate one-commit BLOCK-enforcement fallback stacked on its head; its reported Build/Boot and Security runs passed, but it remains Draft/unmerged and does not approve or complete #642.
- **PR #648**: Open, Draft, currently reported non-mergeable. Do not treat its source fix as integrated; inspect conflict and exact-head checks.
- **PR #651**: Open, non-draft, reported mergeable; overlaps #642. Reconcile source changes and dependency order before merge.
- **PR #652**: Open, Draft, reported mergeable. Historical CI-pass claims require exact-head revalidation.
- **PR #653**: Open, Draft, reported non-mergeable. Resolve conflicts without force merge.
- **PRs #658, #659, #660, #661**: Open, non-draft, reported mergeable. They form/affect the Phase 1 dependency chain; do not merge independently of their intended base/dependencies.
- **PR #662**: Open, Draft, reported mergeable. Keep its dependency position explicit.
- **PR #665**: Open, Draft, reported mergeable; one-commit BLOCK-enforcement fallback reported rebased onto #642 with Build/Boot and Security success on its exact head. Recheck its latest head and workflow logs before integration.
- **Driver trust:** an earlier self-test failure was reported as rc = 0xFFFFFFFFFFFFFBAC, with a suspected mismatch between a bundle-selection comment and the actual dependency-trust enforcement path. This audit did not re-run that self-test or prove the suspected defect remains. Locate the exact current source/test/PR and resolve it before dependent driver/runtime work; do not incorrectly attribute this issue to PR #642 without source evidence.
- **Filesystem:** retain existing ProsenjitFS, FAT32/exFAT and USB foundations. Do not recreate them. Physical USB hotplug/quiescence, physical-media validation and physical power-loss durability remain separate from QEMU/provider verification.


### Historical documentation consolidation checkpoint — PR #669 (2026-12-01; superseded by live status above)

- PR #669 is the active three-document consolidation branch, based on current `main` commit `495291ecf1f2eda34d507e1c8ed09af641e9bb86`; pre-correction audited head: `3882b65cd00fbc19f86b4424c393daba3963d1ca`, 80 commits ahead and 0 behind.
- The three authoritative documents are `docs/MASTER-PLAN.md`, `docs/ARCHITECTURE.md` and `docs/TECHNICAL-SPECIFICATION.md`. The README is an entry point; AGENTS.md is contributor policy; dated evidence is stored under `docs/debug/`; the four existing implementation/audit logs remain historical archives.
- The semantic audit additionally identified durable material from open documentation PRs #649 (Windows symbol-resolution plan), #654 (native object-lifecycle audit) and #650 (mandatory per-PR progress records). Their requirements are being migrated into the Technical Specification and AGENTS.md rather than preserving competing plans/audits. These source PRs remain open until explicitly reconciled; do not merge duplicate standalone documents.
- PR #657 is an auxiliary desktop application candidate catalogue, not a competing architecture or implementation roadmap. Keep candidates clearly marked untested and do not start app integration ahead of Phase 1.
- Exact-head Build/Boot run `46558211163` is pending and Security run `46558211101` is queued for the audited head. Neither is a pass. No kernel/runtime/driver/filesystem source change or runtime test is part of the consolidation.
- The consolidation branch must preserve the existing runner-selection policy from main. Documentation consolidation must not silently make Build/Boot or Security permanently self-hosted-only; runner policy is independent of document ownership.


### Historical PR #669 continuation checkpoint (2026-12-01; superseded by live status above)

- Latest documentation branch head after semantic migration and workflow-policy correction: `35f3e7909af157a8260e6c8bcdf2d13deddde763`; comparison with main: 88 commits ahead, 0 behind.
- At this historical checkpoint PR #669 was Draft/Open/Unmerged and no submitted reviews or inline review threads were returned. This state is superseded: the live PR is now Ready for Review / Open / Unmerged.
- The predecessor-head Build/Boot run `46558211163` and Security run `46558211101` do not validate the latest head. The commit-specific workflow query and combined status query for `35f3e7909af157a8260e6c8bcdf2d13deddde763` returned no runs/status entries: exact-head CI is **NOT RUN / NOT REPORTED**, not PASS.
- Static GitHub-content checks passed for the eight active entry/core/debug Markdown files: balanced code fences, no duplicate headings, and all discovered local links resolve to the three core documents, retained logs, AGENTS.md and the incident index.
- `.github/workflows/build.yml` was restored byte-for-byte to main. `.github/workflows/security-design.yml` now checks the consolidated core security markers while preserving main's self-hosted-preferred/GitHub-hosted-fallback runner selection.
- No kernel/runtime/driver/filesystem source, build rules outside the security workflow, or executable tests were changed/run. At that historical checkpoint the PR was to remain Draft until exact-head Build/Boot and Security checks executed. It was subsequently marked Ready for Review; current exact-head checks must still be rerun after each new commit and normal review/branch-protection requirements remain mandatory.


### Phase 1 cross-PR dependency refresh — 2026-12-01

This subsection supersedes older PR-state paragraphs where they conflict. PR heads and workflow results are branch-specific; a green dependent PR does not validate a combined integration.

- **PR #642 — transactional native process launch/wait/reap:** the Phase 1 tracking handover identifies head `a6df5f13d26d30a2f21587ad893b75f8089179ac`. Exact-head Build/Boot run [46412287902](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46412287902) and Security run [46412288029](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46412288029) both completed successfully. PR is Open/Ready for Review and unmerged. This does not complete Phase 1: the aggregate lifecycle zero-mutation snapshot still lacks complete thread-identity/run-queue-neighbour coverage across every rejection path; cleanup-failure retry, PMM/VMM/heap and crash/fault gates remain separately reviewable. The PR body contains a stale statement that independent review is not required, but the 2026-11-30 protected-main merge attempt returned HTTP 405 requiring an approving review from a write-access reviewer. Keep approval pending; never bypass branch protection.
- **PR #648 — older-base standalone Boot Protocol parser:** Open/Draft/Unmerged and based on an older main snapshot. Its parser/count-limit and canonical-header fixes are source-level work, but exact-head validation is absent in the latest tracking record. Its old documentation claiming there is no v1 producer/consumer is stale: current main already contains the native BIOS v1 producer and kernel consumer. Do not merge this older branch wholesale.
- **PR #667 — parser foundation reconciled onto #642:** Open/Draft; 13 commits ahead of #642 at the recorded review. Exact-head Build/Boot, parser/ABI, path-mapping and Security checks are pending. Reconcile its standalone validator against the already integrated production parser before accepting it.
- **PR #668 — production parser host regressions on #642:** exact head `5220481fb954441d24d94899b36ebcefaf46d0b7` has successful Build/Boot run [46472226714](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46472226714) and Security run [46472226702](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46472226702). It remains Draft/Open/Unmerged pending review. It tests the production parser already used by the v1 BIOS handoff; do not duplicate the older #648 validator.
- **PR #653 — E820 reserved-wins normalization:** separate boot-platform hardening. Earlier C/assembly normalizer and boot tests passed on recorded heads, but the newest maximum-32-record assembly fixture still requires exact-head Build/Boot and Security evidence. Main's current BIOS producer still documents its sorted/non-overlapping input restriction; do not claim full arbitrary E820 normalization until this PR's latest exact head is verified and integrated.
- **PR #651 — handle-table teardown preflight:** exact head `f48a2d170a3648a2a6acbbfb84a52c267022c2ca` has successful Build/Boot run [45874602404](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/45874602404) and Security run [45874602127](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/45874602127). It remains Open/Unmerged and overlaps #642 object/handle/process files. Do not merge independently or assume its old-base green runs validate the combined #642 head.
- **PRs #658–#662:** chained/overlapping scheduler, IPC, syscall and kernel work. Their individual historical checks do not validate a combined #642-based tree. The older chain retains context-switch assembly offset 80, while #642 carries the corrected offset 88 and matching compile-time assertion. Preserve offset 88; after #642 integration, re-audit each PR and port only missing behavior/tests.
- **PR #665 — fail-closed BLOCK fallback:** isolated `kernel/security_monitor.c` change based on #642. Exact head `c117e7a89343a44ba10974ceee2b691256f1e238` has successful Build/Boot run [46447239697](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46447239697) and Security run [46447239741](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46447239741). Draft/Open/Unmerged; integrate only after the #642 dependency/review decision.
- **Driver trust:** PR #656's older-base source fix passed its own checks, but it is not in main. PR #666 ports transitive dependency-trust revalidation and failed-import cleanup onto the #642 base; its own exact-head Build/Boot and Security checks are still required. The previously observed driver trust self-test failure is therefore not considered fixed in main.
- **PR #652 — three Phase 1 tracking files:** its current status, dependency findings and next actions are now summarized in this Master Plan and the dated debug record. Do not merge three additional tracking/status documents that would compete with the three-document policy; retain the PR as a source record until it is explicitly reconciled.
- **Legal/notice and branding artifacts:** PR #645 proposes a third-party notices inventory and license-scope clarification; PR #646 proposes separate non-binding naming/branding text. These are not architecture or implementation-roadmap documents and are outside PR #669. Keep the root `LICENSE` and any eventual third-party notices as separate legal artifacts; do not merge legal terms into the three core technical documents. Review those PRs separately and do not treat an unmerged notice inventory as a completed legal audit.

No source PR above is merged by this documentation consolidation. Phase 1 remains active and incomplete until the agreed dependencies are integrated and the full exit gate is revalidated on the combined exact head.

**Immediate policy:** Phase 1 remains the active priority. Refresh PR diffs, source, reviewers and exact-head workflow job logs before acting. Do not begin Linux/Windows application-runtime implementation or broader service migration until Phase 1 and device-trust prerequisites pass. Do not bypass branch protection or use old-head workflow results as current evidence.


### Batch B / Batch C documentation handoff — 2026-12-01

- Batch B Process & Capability design has eight recorded invariants: atomic process creation, complete rollback, unforgeable capabilities, generation-bound stale-reference rejection, explicit capability revocation policy, process EXITING revocation barrier, boot-scoped process identity/PID reuse, and deferred physical reclamation/quarantine.
- Batch C C-01 through C-03 are specified: endpoint identity and service-generation barrier; request identity, duplicate/replay and response correlation; message structure, bounds, safe-copy/shared-buffer ownership and TOCTOU validation.
- These are **design contracts only**. Implementation status is NOT_VERIFIED; no implementation, runtime test, fault-injection test or hardware evidence is implied. Remaining Batch C contracts C-04 onward are not complete.
- Normative details, stable Batch B test IDs/evidence matrix and Batch C C-01–C-03 contracts/test IDs belong exclusively to `docs/TECHNICAL-SPECIFICATION.md` §3.2.1–§3.2.2 and §4.4.1–§4.4.3. This Master Plan records phase ordering and handoff only; ARCHITECTURE.md records the high-level IPC trust/data-flow boundary. Do not duplicate the detailed state machines in multiple documents.
- Documentation update is on PR #669 branch `docs/three-core-documents-20261130`; prior head before this cross-document alignment was `aae586475a21e67706292de8d64ebe6856559c85`. PR remains open/unmerged. Exact-head CI for each subsequent documentation commit must be checked independently.

## 9. Completion and maintenance

When release-critical gates are met, freeze the tested support matrix and release artifacts, publish unsupported cases, verify recovery/update paths and retain reproducible build/test evidence. Architecture perfection is not a static promise: every new feature must pass the same review, security, compatibility and regression discipline.

**Session handoff prompt:**  
Continue ProsenjitOS strictly from the current default branch. Read AGENTS.md and the three core documents. Revalidate open PRs, source and exact-head workflows. Identify the earliest unmet phase/gate. Do not duplicate completed work, skip dependencies, bypass branch protection, or implement later phases over an unstable foundation. Make one coherent change, test it on the exact commit, update only the core documents and dated logs, and report exact evidence and remaining blockers.
