# External OS Architecture Research Register

**Status:** Living research document — documentation only  
**Created:** 2026-12-31  
**Release boundary:** First Native Release (v1.0) remains native-only. This document creates no implementation requirement or release gate.

## 1. Purpose and evidence rules

This register tracks external OS projects whose public designs or implementations may inform ProsenjitOS. It distinguishes:
- **Reference:** useful material to study.
- **Candidate design:** an idea requiring ProsenjitOS-specific evaluation.
- **Adopted decision:** only a decision explicitly reviewed and recorded in an authoritative ProsenjitOS document.

An upstream feature is not evidence that ProsenjitOS implements it. Before any source reuse, inspect the exact upstream revision, license, dependencies, provenance, security implications, and architectural fit.

## 2. Release boundary and change control

### First Native Release
- v1.0 remains native-only, as stated in ARCHITECTURE.md and ROADMAP.md.
- Do not implement Windows/Linux compatibility, binary translation, guest kernels, or foreign-driver execution as part of this research.
- Do not change kernel code, syscall ABI, native loader, drivers, filesystem implementation, build scripts, CI workflows, boot path, or release acceptance gates because of this research.
- Work in this track is limited to documentation, diagrams, comparison matrices, source references, threat models, test plans, and license/provenance notes.
- Any proposal affecting v1.0 requires separate justification and explicit approval.

### Future release tracks
Windows and Linux compatibility remain future tracks. Windows user-mode application compatibility and Windows kernel-driver compatibility are separate engineering problems. A future Windows .sys driver must never be treated as an ordinary native kernel module.

## 3. Reference project catalogue

These are research references, not dependencies or endorsements. Check the exact revision and license before any source-level reuse.

| Project | Primary research value | ProsenjitOS topics | Limitation |
|---|---|---|---|
| [Fuchsia / Zircon](https://fuchsia.dev/fuchsia-src/concepts) | Component-oriented OS architecture and Zircon primitives | Component boundaries, handles, IPC, service lifecycle, driver framework, update model | Different platform and kernel/service model; contracts do not map automatically |
| [MINIX 3](https://www.minix3.org/) | Reliability-oriented microkernel and user-space services | Driver/service fault isolation, restart policy, recovery and monitoring | Restart requires explicit state recovery and resource ownership |
| [Genode OS Framework](https://genode.org/documentation) | Capability-oriented component framework | Least privilege, resource budgets, nested sandboxes, component composition | Must map to actual ProsenjitOS kernel primitives |
| [seL4](https://sel4.systems/) | Formally verified microkernel and capability security | Small trusted computing base, capability authority, proof boundaries, threat modelling | Guarantees apply only to specified configurations and assumptions |
| [Redox OS](https://github.com/redox-os/redox) | Rust-based operating-system implementation | Kernel/userspace split, drivers, filesystem and service organization | Different language and architecture; compare interfaces, not fashion |
| [SerenityOS](https://github.com/SerenityOS/serenity) | End-to-end hobby OS and desktop | Kernel, userspace libraries, GUI, applications, developer workflow | Integrated implementation is not automatically the right security model |
| [ReactOS](https://github.com/reactos/reactos) | Windows NT-compatible OS research | NT object/process concepts, PE loading, Win32 behavior, API coverage and tests | Compatibility is incomplete; not a guarantee of Windows behavior |
| [Wine](https://gitlab.winehq.org/wine/wine) | Windows API compatibility on a non-Windows host | Win32/NT behavior, DLL loading, API mapping, application test corpus | ProsenjitOS policy: do not embed or depend on Wine as runtime |
| [Box64](https://github.com/ptitSeb/box64) | Dynamic binary translation for x86-64 applications | Translation dispatch, code cache, host ABI bridging, performance/correctness tests | Not a Windows compatibility layer; translation does not implement OS APIs |

## 4. Research questions and candidate lessons

### 4.1 Kernel and service architecture
Study Fuchsia, MINIX 3, Genode, and seL4:
- Which operations must remain kernel-authoritative: address spaces, scheduling, interrupt/DMA authority, and capability checks?
- Which services could be isolated in user space without destabilizing native release contracts?
- What is the IPC trust boundary: sender identity, endpoint rights, message validation, quotas, cancellation, timeout, and process-death cleanup?
- How should service restart reconstruct state and notify dependent clients?
- What is the minimum trusted computing base, and which assumptions remain outside formal verification?

**Candidate principle:** prefer narrow service contracts and least authority. Do not describe ProsenjitOS as a microkernel or claim service isolation unless implementation and tests establish those properties.

### 4.2 Driver reliability and device authority
Study Fuchsia and MINIX 3 alongside DRIVER-MODEL.md:
- Separate discovery, matching, binding, lifecycle, resource ownership, and user-facing access.
- Define timeout/cancellation behavior for probe/remove/suspend/resume and callback re-entry.
- Record ownership of DMA mappings, interrupt routing, MMIO, reset, and teardown ordering.
- Investigate user-mode drivers only as a future design question.
- Specify failure containment and recovery before proposing driver restart.

**Constraint:** native drivers remain the v1.0 path. No foreign .sys/.ko loading and no driver-model rewrite is authorized.

### 4.3 Capability security and isolation
Study seL4 and Genode:
- Capability derivation, transfer, revocation, and authority attenuation.
- Object identity and handle lifetime under process exit and concurrent close.
- Resource accounting for memory, IPC queues, CPU time, and device access.
- Auditability of privileged operations and fail-closed behavior.
- Threat models for compromised services and confused-deputy attacks.

Compare findings with SECURITY_MODEL.md. Do not claim formal verification or complete capability enforcement based on architectural intent alone.

### 4.4 Native OS and desktop integration
Study Redox and SerenityOS:
- Kernel/user boundary and service startup.
- Native executable and library contracts.
- Filesystem/VFS interfaces and error semantics.
- Display server, compositor, input, audio, and application lifecycle boundaries.
- Build/test organization and regression strategy.

Compare against ARCHITECTURE.md, IPC.md, and desktop architecture documents. Do not import an entire desktop stack without a ProsenjitOS-specific evaluation.

### 4.5 Future Windows application compatibility
Study ReactOS and Wine as behavioral/implementation references:
- PE32/PE32+ validation, relocation, imports, forwarded exports, TLS, exception/unwind metadata, and architecture matching.
- DLL search policy, API-set resolution, dependency cycles, module lifetime, and safe failure.
- Distinct Windows process/thread, HANDLE, NTSTATUS, Win32 LastError, UTF-16 path, registry, synchronization, and SEH semantics.
- GUI message/input/windowing and graphics API coverage.
- Test corpus and per-application/API compatibility reporting.

**ProsenjitOS policy:** future runtime is ProsenjitOS-owned user-space code using native services through explicit adapters. Wine may be studied but is not a runtime dependency. Windows kernel-driver compatibility is deferred and separate.

### 4.6 Binary translation
Study Box64 only if future architecture support or foreign instruction-set execution becomes a real requirement:
- Static versus dynamic translation boundary.
- Translation block validation and code-cache invalidation.
- Host/guest calling conventions and signal/exception mapping.
- Self-modifying code, concurrency, and security implications.
- Performance measurement against correctness and determinism.

Binary translation is not a substitute for implementing the guest OS ABI or APIs.

## 5. ProsenjitOS comparison and decision matrix

| ProsenjitOS area | References | Questions before adoption | Current decision |
|---|---|---|---|
| Kernel/service boundary | Fuchsia, MINIX 3, Genode, seL4 | Are required primitives present? What is migration and regression risk? | Research only |
| Capability/security | seL4, Genode | Can current kernel objects enforce authority and revocation? | Research only; compare SECURITY_MODEL.md |
| Driver lifecycle | Fuchsia, MINIX 3 | Does a proposal preserve native driver ABI and resource ownership? | Research only; v1 native driver work unchanged |
| Native OS organization | Redox, SerenityOS | Does it improve maintainability without duplicating contracts? | Research only |
| Windows user-mode compatibility | ReactOS, Wine | Which APIs are needed by a named app and what semantics are required? | Future release only |
| Binary translation | Box64 | Is another ISA in scope and can correctness be validated? | No v1 scope; future investigation only |

## 6. Research and validation workflow

For each update:
1. Identify the canonical upstream repository and official documentation.
2. Record exact revision/commit or documentation access date for implementation claims.
3. Read the project's license and relevant dependency licenses before discussing reuse.
4. Separate upstream facts from interpretation and ProsenjitOS proposals.
5. Identify security assumptions, failure modes, resource ownership, and portability limits.
6. Map findings to existing ProsenjitOS documents and source contracts.
7. Label each result reference-only, candidate proposal, or approved design.
8. Keep code changes out of this workstream unless the owner explicitly changes the release boundary.

### Evidence template

| Field | Required record |
|---|---|
| Project and upstream URL | Canonical repository/documentation |
| Revision/date | Exact commit or access date |
| License/provenance | SPDX/license and relevant dependencies; unknown if unchecked |
| Observed design | Source-backed facts only |
| Potential lesson | Clearly labelled interpretation |
| ProsenjitOS mapping | Existing document/interface and exact gap |
| Security/reliability risks | Threats, assumptions, failure and recovery |
| Release impact | v1 documentation-only / future release / rejected |
| Decision | Reference-only / candidate / approved, reviewer/date |

## 7. Initial research backlog

- [ ] Fuchsia: component lifecycle, handles, IPC and driver framework.
- [ ] MINIX 3: driver/service recovery and fault containment.
- [ ] Genode: capability hierarchy and resource budgets.
- [ ] seL4: capability model and verification scope.
- [ ] Redox: native subsystem and service organization.
- [ ] SerenityOS: GUI and native application stack.
- [ ] ReactOS: PE/NT/Win32 subsystem map and test strategy.
- [ ] Wine: DLL/API behavior and compatibility test corpus; no runtime dependency.
- [ ] Box64: binary translation design, only if future ISA requirements justify it.
- [ ] Complete license/provenance checks before proposing source reuse.

## 8. Relationship to authoritative documents

- ARCHITECTURE.md remains the concise OS-wide architecture authority.
- SECURITY_MODEL.md remains the security policy and trust-boundary design.
- DRIVER-MODEL.md remains the native device/driver contract.
- IPC.md remains the IPC design reference.
- COMPATIBILITY-FIRST-IMPLEMENTATION-MODEL.md remains the sole authority for future compatibility dependency order and acceptance gates.
- V2-UNIFIED-APPLICATION-RUNTIME.md remains subordinate Windows runtime design.
- ROADMAP.md remains the release-scope and milestone roadmap.

This is a living research register. Updating it does not authorize implementation, change a release milestone, or imply that any referenced project's code has been adopted.
