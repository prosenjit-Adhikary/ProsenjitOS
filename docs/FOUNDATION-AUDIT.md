# Foundation Audit & Application Runtime Architecture

## 2026-11-29 — Existing scheduler/security blockers relevant to Phase 1

The Phase 1 launch path depends on scheduler and security lifecycle guarantees that are already tracked in the repository. These are not new findings or reasons to create duplicate work items:

- [Issue #135 — Scheduler/security: stable syscall frames and quarantine-safe handoff](https://github.com/prosenjit-Adhikary/ProsenjitOS/issues/135) records unresolved context-frame publication, blocked/quarantined scheduling, no-successor behavior, IPC wake-before-block ordering and scheduler handoff requirements. Its follow-up describes partial frame-storage mitigations but does not mark the issue closed.
- [Issue #127 — Security enforcement: quarantine must stop scheduling; BLOCK must fail closed](https://github.com/prosenjit-Adhikary/ProsenjitOS/issues/127) records unresolved quarantine scheduling and fail-closed BLOCK behavior when process exit is refused.

These issues are broader scheduler/security correctness gates, not a substitute for the missing spawn transaction. A native spawn implementation must not assume that merely having a 20-qword frame struct makes context handoff race-safe. Keep Phase 1 implementation scoped to a verified scheduler contract and coordinate with the existing issue/PR owners rather than creating a parallel scheduler design.

---


## 2026-11-29 — Phase 1 native launch path: source-level confirmation

**Audited main ref:** `495291ecf1f2eda34d507e1c8ed09af641e9bb86` (main remains the branch base for this audit branch).

The source confirms that the current CPL3 proof is a boot-time test handoff, not a scheduler-created process launch:

- `kernel/process.c:147-171`: `process_create()` calls `process_init()`, sets the child to READY, and registers it immediately. It does not create a thread, load an ELF image, construct a first-user interrupt frame, or defer visibility until a final launch commit.
- `kernel/kernel.c:2128-2257`: the boot test synthesizes an ELF image from the kernel's `.user_text`, loads it into the already-created `init_process` address space with `pros_elf_load_with_args()`, validates the entry/stack mappings, switches to that process address space, then calls `enter_user_mode()` directly.
- `boot/entry.asm:128-147`: `enter_user_mode` builds the privilege-return state and executes `iretq`; it is a direct boot handoff, not a scheduler-created thread's saved initial frame.
- `kernel/thread.c:578+` and `kernel/include/thread.h:33-50, 58-63`: scheduler interrupt handling can preserve a CPL3 frame in per-thread storage, and the 20-qword frame ABI is statically asserted. This is useful infrastructure, but the audited code does not connect ELF load + new process/thread construction + initial CPL3 frame + final publication/enqueue into one spawn transaction.
- `include/abi/syscall.h:14-22`: the public syscall set remains IDs 1–7 (version, test completion, handle close/duplicate, IPC send/receive and handle transfer); there is no spawn/exec syscall.

**Phase 1 conclusion:** the kernel has a working boot-time CPL3/ELF test path and useful scheduler-frame primitives, but the master Phase 1 exit gate (scheduler-created user process enters CPL3, receives its defined initial stack/arguments, executes/exits, with rollback and wait/reap invariants) is not met by this source baseline. Do not start Phase 2 guest HANDLE/FD adapters on the assumption that Phase 1 is complete.

**Wait/reap ordering recheck:** `kernel/process.c:203-218` checks `thread_process_reapable()`, then closes handles and destroys the address space, then marks DEAD and calls `process_unregister()`. The latter calls `thread_reap_process()` (`process.c:45-54`), whose additional read-only stack/TSS/current-RSP preflight is at `thread.c:402-425`. The earlier `thread_process_reapable()` check at `thread.c:341-351` checks dead state, wait-channel and queue membership, but not those stack/TSS/current-RSP constraints. This confirms the ordering gap documented in `docs/NATIVE-SPAWN-CONTRACT.md`; it is a source-level hazard, not a reproduced runtime failure.

**No runtime claim:** this was a GitHub source audit only. No compiler, host test, QEMU launch, fault injection or hardware test was run.

---


## 2026-11-29 — Phase 2 gate and exact-head evidence refresh

**Authoritative phase:** `docs/COMPATIBILITY-FIRST-IMPLEMENTATION-MODEL.md`, Phase 2 — Native object lifecycle and guest HANDLE/FD adapters. Its exit gate requires distinct Windows HANDLE and Linux FD namespaces, no native pointer/capability exposure, and passing type-confusion, stale-value, rights-escalation, cross-process, exhaustion, double-close and teardown tests.

**Phase-order clarification:** the master specification's Phase 1 exit gate is the complete native spawn/process-execution transaction: a scheduler-created user process must enter CPL3 with its initial stack/arguments, execute and exit; rollback must be leak-free; wait/reap must be retry-safe; exact-head build, focused tests, QEMU launch and security workflows must pass. The source audit still records no general native spawn/exec transaction, so Phase 1 is not proven complete on the audited baseline. PR #642 is a partial prerequisite/hardening proposal in this area, not proof that the entire Phase 1 exit gate is satisfied.

**Dependency status:** the native object/handle prerequisite represented by PR #642 remains open, Draft and unmerged at the last review query. The review API returned no submitted reviews. Its exact recorded head `ea1eddc3eeef428985ca3ad4273492490177ac7a` has successful Build/boot-test run [46129397871](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46129397871) and Security architecture run [46129397868](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46129397868). Passing CI does not substitute for review or merge.

**Overlapping work:** PR #651 remains an overlapping object implementation that must be reconciled with #642 before either is treated as the accepted base. Do not merge or cherry-pick either branch blindly.

**Audit checkpoint PR:** PR #654 head `730d2c1561d7c9c2d43e643a05728493c3bc1265` has successful exact-head Build/boot-test run [46171007199](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46171007199) and Security architecture run [46171007246](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46171007246). This PR changes documentation only; those workflows do not verify object-lifecycle implementation. No review was returned for #654 in the review query.

**Phase 2 implementation decision:** do not start guest HANDLE/FD adapters or claim SMP-safe object lifetime while the native prerequisite is unreviewed and overlapping implementations remain unresolved. Once the dependency is accepted, the first code batch should establish a documented native reference acquisition/release/finalizer contract and a stable handle lookup-acquire operation, with concurrency semantics matching the kernel's actual scheduler/locking model. Then wrap the existing VFS file object without replacing VFS ownership, before adding the separate guest tables.

**Evidence boundary:** GitHub source and Actions APIs only. No local checkout, compiler, host test, QEMU, race test or hardware test was run in this checkpoint. Exact-head CI above applies only to the documentation audit PR and the earlier prerequisite PR, not to Phase 2 code.

---


## 2026-11-28 — Phase 2 native object-lifecycle and guest-handle audit

**Audited main commit:** `495291ecf1f2eda34d507e1c8ed09af641e9bb86`  
**Phase 1 dependency:** PR [#642](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/642) remains open and Draft at `ea1eddc3eeef428985ca3ad4273492490177ac7a`; it is not merged. Its exact-head Build/boot-test and Security architecture workflows passed, but independent review and merge remain outstanding. PR [#651](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/651) remains open and overlaps the same native object implementation. Neither PR is treated as integrated into main.

**Source evidence re-fetched from main:** `kernel/object.c`, `kernel/include/object.h`, `kernel/include/process.h`, `kernel/ipc.c`, `kernel/include/ipc.h`, `kernel/vfs.c`, `kernel/include/vfs.h`, `kernel/thread.c`, `docs/COMPATIBILITY-FIRST-IMPLEMENTATION-MODEL.md`, and `AGENTS.md`.

### Object and handle findings

- Mainline `struct pros_object` currently contains a type, reserved field, and ordinary 32-bit reference count. `object_retain()` and `object_release()` check zero/overflow conditions but use non-atomic increments/decrements and have no object-type finalizer callback.
- Mainline `handle_check()`, duplicate, transfer, allocation, and close inspect or modify table entries without a table lock or a stable lookup reference spanning the caller's subsequent operation. The 16-bit generation prevents ordinary stale-slot reuse until slot retirement, but does not itself pin object storage.
- The native handle table is the existing capability foundation. Phase 2 must extend it rather than create a parallel native object manager.
- PR #642 contains unmerged Phase 1 hardening. Its changes must be reviewed and integrated before Phase 2 code is based on those APIs. PR #651 changes overlapping object files and must be reconciled rather than merged as a second implementation.
- The current PR #642 object wrapper saves/restores interrupt flags and disables local interrupts around each public object/handle operation. Its source explicitly says this is **not an SMP lock** and requires a real per-table/object lock before multiple CPUs are enabled. It adds supervisor-writable mapped-pointer validation and a handle-table close-all preflight, but does not add a stable lookup-acquire API or object-specific finalizer. Its ordinary refcount is therefore serialized only under the documented single-CPU assumption, not proven SMP-safe.

### VFS and IPC lifetime findings

- `pros_vfs_file.operation_busy` serializes operations on a live file-handle object; the public VFS header explicitly states it is not a reference count for that object's storage and does not promise arbitrary SMP-safe close-versus-free behavior.
- VFS mount lifecycle pins and vnode reference counts already exist. These must be preserved; a future native file-object wrapper should own the VFS open-file storage and invoke its close path exactly once after the last stable reference is released.
- IPC channels already have bounded queues, waiter lists, wakeup and cancellation paths. A common waitable-object contract must define waiter references, cancellation, wakeup ordering and destruction without duplicating the IPC subsystem.
- Thread source still documents single-CPU allocator assumptions; this audit does not claim SMP-safe object, scheduler, or process lifetime behavior.

### Phase 2 dependency decision

The next implementation unit is **native object lifetime and atomic handle lookup/acquire**, but it is gated on PR #642 review/merge and reconciliation of PR #651. Only after that gate should the work proceed to a VFS-backed shared file object, then separate Windows HANDLE and Linux FD adapters, then process-exit/inheritance integration. Guest HANDLE and FD namespaces must remain distinct from native capability handles.

**Verification boundary:** this was a GitHub source/documentation audit only. No local checkout, build, QEMU run, host test, race test, or hardware test was performed in this session. No Phase 2 implementation is claimed.


Audit date: 2026-10-29  
Audited ref: `main`  
Starting commit: `fc8604aca130561182e0e1b50077654569ba5e80`  
Repository: [prosenjit-Adhikary/ProsenjitOS](https://github.com/prosenjit-Adhikary/ProsenjitOS)  
Evidence boundary: GitHub source and Actions APIs. No local checkout or local build was available. "Verified" below means supported by checked-in implementation and/or a reported test marker; it does not imply physical-hardware or production readiness.


## 2026-11-14 — current-main revalidation for the Master Architecture Completion

**Audited ref:** `main`  
**Audited commit:** `98ed2f76c5a03fecba38b742423619bfe8238d97`  
**Scope:** native kernel/microkernel prerequisites, user-mode execution, Linux/Windows compatibility, shared guest abstractions, driver isolation, security and verification.

**Evidence boundary:** source and documentation were re-fetched from GitHub. The source audit inspected `19a86627a57b75b15f1611650e6da897132b6e42`; main then advanced to `98ed2f76c5a03fecba38b742423619bfe8238d97` with a one-commit delta limited to `README.md` and `docs/FILESYSTEM.md`, so the audited kernel source is unchanged at the latest main ref. This session did not have a local repository checkout and did not run a build, QEMU, host test, fuzz test or physical-hardware test. The available Actions lookup returned no PR-triggered runs and no combined status contexts for this main commit; that lookup does not expose push-run history. Therefore no current-head CI pass or failure is asserted below.

### Source-backed implementation matrix

| Subsystem | Existing implementation | Missing functionality / security risk | Tests or evidence inspected | Status |
|---|---|---|---|---|
| x86-64 boot, CPU entry and interrupts | BIOS/Multiboot boot paths, IDT/ISR assembly, timer and exception entry | Physical/UEFI coverage and current-head CI evidence are not established here | `boot/`, `kernel/kernel.c`, `kernel/idt.asm`, build workflow markers | IMPLEMENTED_NOT_FULLY_VERIFIED |
| PMM | Multiboot memory-map parsing, reserved-range exclusion, page bitmap allocator, explicit user-page classification, contiguous allocation/free | No physical-page reference counts or shared-page ownership model; no SMP allocator synchronization; managed physical range is capped at 1 GiB | `kernel/memory.c`, `kernel/include/memory.h`, `physical_memory_selftest()` and boot self-test call | IMPLEMENTED_NOT_FULLY_VERIFIED |
| VMM and address spaces | Per-process page-table roots, supervisor/user separation, W^X-oriented user mapping checks, owned-page list, unmap and teardown | No SMP TLB shootdown; shared mappings/reference ownership are not a complete facility; current design is single-CPU | `kernel/paging.c`, `kernel/address_space.c`, `kernel/include/address_space.h` | IMPLEMENTED_NOT_FULLY_VERIFIED |
| Process lifecycle | NEW/READY/RUNNING/BLOCKED/ZOMBIE/DEAD states, parent-child relation, handle table, exit/wait/reap and resource teardown | No general transactional spawn/exec; `process_create()` publishes READY before an executable and initial user thread exist. Also harden wait/reap preflight: `process_wait()` destroys the address space before `process_unregister()` calls the stronger `thread_reap_process()` stack/TSS preflight; a late reap failure can leave a ZOMBIE with already-released resources and no clean retry path | `kernel/process.c` (`process_create()`, `process_wait()`, `process_unregister()`), `kernel/thread.c` (`thread_process_reapable()`, `thread_reap_process()`), `docs/PROCESS-LIFECYCLE.md` | IMPLEMENTED_NOT_FULLY_VERIFIED |
| Thread lifecycle and kernel stacks | Per-thread owned kernel stacks in a guarded stack arena, TSS RSP0 publication, stack release during reap | Caller still owns the thread object storage; no production spawn-owned process/thread allocation lifecycle | `kernel/thread.c`, `kernel/include/thread.h`, `thread_reap_process()` | IMPLEMENTED_NOT_FULLY_VERIFIED |
| Scheduler/context switching | Cooperative and interrupt-frame scheduling; CPL3 frame includes user RSP/SS, is copied into per-thread storage and validated; syscall entry uses per-thread RSP0 | CPL3 timer preemption remains deliberately disabled; no scheduler-created initial CPL3 frame for a newly spawned thread; no dedicated idle thread or SMP-wide scheduler lock | `kernel/thread.c`, `kernel/idt.asm`, `kernel/kernel.c`, `scripts/test_timer_irq_assembly.sh` | IMPLEMENTED_NOT_FULLY_VERIFIED |
| Native ELF loader | Bounded ELF64 x86-64 ET_EXEC validation, PT_LOAD mapping, argument/environment stack construction, BSS zeroing and rollback tests | PT_DYNAMIC, PT_INTERP and PT_TLS are rejected; no dynamic linker; loading is not connected to general process spawn/exec | `kernel/elf_loader.c`, `kernel/include/elf_loader.h`, `kernel/init.c`, `pros_elf_selftest()` | IMPLEMENTED_NOT_FULLY_VERIFIED |
| Native spawn/exec | Existing process, ELF, address-space, usercopy and scheduler primitives are reusable | No spawn syscall/ABI; no initial user-thread frame construction and final publish/enqueue transaction; rollback across PID, process, thread, mappings, handles and VFS refs is not integrated | `include/abi/syscall.h` currently defines syscall IDs 1–7; `docs/NATIVE-SPAWN-CONTRACT.md` | BLOCKED_BY_DEPENDENCY |
| Syscall ABI and user-copy | Versioned native ABI, syscall policy, capability checks, validated copy helpers and page-fault fixup | No spawn/wait/exit ABI; usercopy fault state is single-CPU, not per-CPU; no SMP proof | `include/abi/syscall.h`, `kernel/syscall.c`, `kernel/usercopy.c` | IMPLEMENTED_NOT_FULLY_VERIFIED |
| Objects and capabilities | Typed kernel objects, per-process handle tables, generation-tagged handles, rights attenuation, duplication and transfer | Object reference counts are not atomic; no SMP-safe lifetime/revocation protocol; guest HANDLE/FD semantics are not present | `kernel/object.c`, `kernel/include/object.h`, `kernel/intent.c` | IMPLEMENTED_NOT_FULLY_VERIFIED |
| IPC | Bounded 8-slot/64-byte channels, capability-mediated send/receive, blocking wait/wakeup and waiter cancellation | No user-space channel creation/lifecycle service; lock/scheduler ordering is single-CPU only; no shared-memory transport | `kernel/ipc.c`, `kernel/include/ipc.h`, `docs/IPC.md` | IMPLEMENTED_NOT_FULLY_VERIFIED |
| Native VFS and ProsenjitFS | Existing native VFS and ProsenjitFS path with permission checks and provider interface | No Linux mount namespace or Windows drive namespace; guest path semantics must remain adapters above the native VFS | `kernel/vfs.c`, `kernel/vfs_provider.c`, `docs/FILESYSTEM.md` | IMPLEMENTED_NOT_FULLY_VERIFIED |
| Native user-space services | Kernel-only service registry with dependency ordering, callback start/stop and bounded retry bookkeeping | Callbacks are kernel function pointers; no service process identity, user-space IPC endpoint ownership, process launch, watchdog isolation or crash restart boundary | `kernel/service_manager.c`, `kernel/include/service_manager.h`, `kernel/kernel.c` | PARTIALLY_IMPLEMENTED |
| Microkernel boundary | Kernel has separable process, memory, IPC, object, VFS and driver subsystems | Current implementation still keeps major services and driver registry in kernel space; no verified user-space service process, service identity broker or crash/restart isolation | `kernel/` source layout, `docs/PROJECT-STRUCTURE.md`, `docs/IPC.md` | PARTIALLY_IMPLEMENTED |
| Linux ELF/syscall runtime | No Linux execution path found on main | Linux ABI loader, initial stack/auxv, syscall translation, FD table, signal model, libc/runtime services and executable tests are absent | `docs/COMPATIBILITY-FIRST-IMPLEMENTATION-MODEL.md`; current native syscall ABI is not Linux ABI | NOT_IMPLEMENTED |
| Windows PE/Win32 runtime | Kernel-side PE metadata inspection and NT/driver policy scaffolding | No user-space PE image mapper, relocation/import resolver, DLL loader, Win32/NT user runtime or executable test. Separately audit optional-header field bounds: the current size guards should be checked against every field read (including subsystem and PE32/PE32+ import-directory offsets) with malformed-size tests | `kernel/pe_inspect.c`, `kernel/nt_compat.c`, `docs/V2-UNIFIED-APPLICATION-RUNTIME.md` | NOT_IMPLEMENTED |
| Separate Windows HANDLE and Linux FD models | Native ProsenjitOS handle/capability table | No guest-specific HANDLE table or Linux FD/file-description table; must not alias guest values to native pointers/handles | `kernel/object.c`, `kernel/process.c`, compatibility master guide | NOT_IMPLEMENTED |
| Guest VFS namespaces | Native VFS exists | No POSIX mount namespace or Windows drive/UTF-16 path namespace and semantic adapters | `kernel/vfs.c`, compatibility master guide | NOT_IMPLEMENTED |
| Exceptions, Linux signals and Windows SEH | Native exception/interrupt entry and kernel fault handling foundation | Guest signal delivery and SEH records/context/unwind are separate, absent compatibility subsystems | `kernel/idt.asm`, exception entry in `kernel/kernel.c`, compatibility master guide | PARTIALLY_IMPLEMENTED |
| Shared memory / zero-copy IPC | Address-space mapping primitives | No reference-counted shared-memory object, capability-mediated cross-process mapping lifecycle, revocation or benchmark | `kernel/address_space.c`, `kernel/object.c`, `kernel/ipc.c` | NOT_IMPLEMENTED |
| Native driver registry and device broker | Driver registry, PCI matching/bind lifecycle, bounded device grant/revoke/check table | Grants are policy records, not an isolated driver host; no general driver process, watchdog/restart or process-bound device capability ABI | `kernel/driver.c`, `kernel/device_broker.c`, `docs/DRIVER-MODEL.md` | PARTIALLY_IMPLEMENTED |
| Linux .ko / Windows .sys compatibility | Documentation and limited NT policy/dispatch scaffolding | No supported Linux kernel-module or WDM/WDF execution framework; arbitrary foreign kernel binaries remain unsupported | `kernel/nt_compat.c`, `kernel/include/nt_compat.h`, `docs/DRIVER-MODEL.md` | NOT_IMPLEMENTED |
| Physical DMA/IOMMU/interrupt and device validation | Some controller, PCI, DMA and interrupt source plus QEMU/synthetic tests | IOMMU mediation, real-device ownership/teardown and physical fault-injection evidence are not established | Driver and hardware source; physical lab evidence absent in this audit | REQUIRES_PHYSICAL_HARDWARE_TEST |
| Build/test infrastructure | Warnings-as-errors freestanding build, host-test scripts, ISO/native BIOS QEMU and security workflows | Exact latest main-head run results were not retrievable through the available PR-only workflow lookup in this audit | `Makefile`, `.github/workflows/build.yml`, `.github/workflows/security-design.yml` | IMPLEMENTED_NOT_FULLY_VERIFIED |

### Architecture finding

The repository has a substantial native-kernel foundation, but it is **not yet a completed microkernel**. The current mainline still hosts major services and the driver registry in kernel space. The safe path is not to move code into user space prematurely: first complete user-mode process creation, capability-backed service identity, IPC endpoint lifecycle, memory isolation, and service crash/teardown behavior. Only then can non-critical services be moved behind stable user-space boundaries without weakening the trusted computing base.

### Reusable implementation and smallest safe next changes

Do not recreate PMM, VMM, process lifecycle, ELF validation/loading, usercopy, object handles, IPC, native VFS or the driver registry. The first implementation PR should be limited to the native execution transaction:

1. Add an internal non-runnable process-construction path while preserving existing `process_create()` callers.
2. Construct and validate the initial CPL3 interrupt frame for a new thread using the existing 20-qword frame ABI; do not enable CPL3 timer preemption yet.
3. Stage executable admission, ELF load, user stack, kernel stack, thread record, initial capabilities and syscall policy before publication.
4. Make publication/enqueue the final commit point with explicit ownership flags and complete reverse-order rollback.
5. Add a read-only full thread-stack/TSS reap preflight before irreversible process resource release; test failed reap and retry invariants. Add wait/exit ABI only after user output-copy and reap ordering are defined and tested.
6. Add negative tests for every allocation/admission/mapping/queue/publication failure and a real QEMU user-mode launch test.

No Linux or Windows compatibility implementation should begin until the native process launch and service/IPC security gates are stable.

### Relevant PR and branch audit

- **PR #472:** merged into main by commit `05fdcd8561327ca1122626378297edae4be56565`; it is the documentation baseline, not runtime implementation.
- **PR #183:** older Part 1 kernel/boot/hardware audit branch is 93 commits ahead and 682 behind current main, with a broad 20+ file source diff. Its own acceptance is explicitly PARTIAL; it includes allocator/interrupt/paging hardening and tests that must be individually reconciled against later mainline changes. Do not merge the stale branch wholesale.
- **PR #157:** documentation-only native-spawn audit branch; comparison showed 1 commit ahead and 693 behind current main. Do not merge this stale branch as-is.
- **PR #152:** interrupt-frame documentation-only branch; comparison showed 1 commit ahead and 691 behind current main. Main already contains a later 20-qword CPL3 frame implementation; reconcile source before considering any part of the old branch.
- **PR #155:** scheduler wake-frame fix is stacked on #153 and explicitly not SMP-safe. Main has later scheduler frame-publication/rollback commits (#635 and subsequent IPC/process waiter regressions); compare exact diffs before considering this PR.
- **PR #125:** ELF rollback branch is 12 commits ahead and 865 behind main. Its latest branch description says exact-head build/QEMU verification was pending. Main must remain authoritative; do not merge or cherry-pick the stale branch without a fresh source diff and tests.
- **PR #122/#123/#124:** Windows inspection hardening, WinBridge loader contract and user-space PE metadata parser are stacked historical work. #123 is documentation-only; #124 is parser-only and its latest import-reader tests were explicitly unrun. The parser branch is 128 commits ahead and 865 behind main; no automatic merge/cherry-pick.
- **PR #137:** desktop dependency orchestration is preflight/adapter scaffolding, not native spawn/exec or a running user-space service manager.
- **PR #171/#175:** native hardware/desktop integration contracts and host models are stacked, acceptance-incomplete work. Reuse only after checking their ABI and device/service dependencies; they do not establish a running microkernel service environment.
- **PR #180/#143:** earlier compatibility and universal application/driver planning documents. PR #472 is the merged, newer compatibility master guide; avoid duplicating or merging superseded plans.
- **PR #164:** app registry/transaction coordinator is not a concrete VFS installer or executable launcher; its current self-hosted test status was reported pending.
- Other open PRs outside this architecture slice are left untouched.

### Verification status

This is a source/documentation audit only. No code was changed in this audit section, no build or runtime test was run, and no PR was merged. Exact current-main CI remains **UNVERIFIED** in this session. Physical hardware remains **NOT TESTED**.

## Executive finding

The repository has substantial kernel, native ELF, process, memory, VFS/filesystem, IPC, security, and device foundations. Native process execution has a boot-time CPL3/init path with extensive QEMU markers, but there is no general public spawn/exec syscall or complete native application workflow. The desktop manager is an in-memory registry/preflight module, not an installer or launcher.

Windows application execution is **not implemented**. The installation specification says so. The checked-in `kernel/pe_inspect.c` and `kernel/nt_compat.c` are kernel-side inspection/NT-driver ABI scaffolding, not a user-space PE image loader or Win32 runtime. This is a direct mismatch with the intended user-space WinBridge boundary and must be resolved before implementation expands. Open PRs #123 and #124 are proposals/work in progress, not main-branch implementation evidence.

## Status labels and evidence

| Subsystem | Status | Evidence on main and gap |
|---|---|---|
| Boot and x86-64 entry | IMPLEMENTED_NOT_FULLY_VERIFIED | `boot/`, `kernel/kernel.c`, `.github/workflows/build.yml`; build workflow defines ISO and native BIOS QEMU marker checks. ISO and native BIOS QEMU marker suites passed locally and on hosted run #9000; UEFI/physical hardware not verified. |
| Physical memory, paging, address spaces, heap | IMPLEMENTED_NOT_FULLY_VERIFIED | `kernel/memory.c`, `kernel/paging.c`, `kernel/address_space.c`, `kernel/heap.c`; boot workflow requires allocator, paging isolation, and heap self-test markers. Exact current-main workflow success was not established in this audit. SMP/TLB shootdown and hardware behavior remain outside those markers. |
| Process/thread lifecycle and scheduler | IMPLEMENTED_NOT_FULLY_VERIFIED | `kernel/process.c`, `kernel/thread.c`, headers and `docs/PROCESS-LIFECYCLE.md`; workflow asserts process/thread lifecycle, teardown, scheduler-frame markers. `docs/NATIVE-SPAWN-CONTRACT.md` explicitly says process creation does not load ELF/create a runnable thread and no spawn/exec syscall exists. Caller-owned thread-stack lifecycle remains a risk documented in open PR #183. |
| Native ELF validation/loading | IMPLEMENTED_NOT_FULLY_VERIFIED | `kernel/elf_loader.c`, `kernel/include/elf_loader.h`, `kernel/init.c`; bounded PT_LOAD validation/mapping and startup load of `/init`; workflow checks ELF validation and CPL3 markers. This is not a general application launch contract. Dynamic/interpreter/TLS support is rejected. |
| Syscalls and user-copy | IMPLEMENTED_NOT_FULLY_VERIFIED | `kernel/syscall.c`, `include/abi/syscall.h`, `kernel/usercopy.c/.asm`; capability-mediated IPC and syscall policy markers exist. ABI lacks spawn/exec; user-copy fixup is documented as single-CPU. |
| VFS, native ProsenjitFS, permissions | IMPLEMENTED_NOT_FULLY_VERIFIED | `kernel/vfs.c`, `kernel/prosenjitfs.c`, `kernel/vfs_provider.c`, `docs/FILESYSTEM.md`; workflow requires mount/journal/recovery and permission markers. Canonical filesystem doc explicitly tracks incomplete release gates; alternate provider registry is scaffolding and VFS currently recognizes ProsenjitFS only. Do not generalize historical test claims to the audited head. |
| IPC | IMPLEMENTED_NOT_FULLY_VERIFIED | `kernel/ipc.c`, `docs/IPC.md`; bounded capability-based channels and blocking/wakeup paths with QEMU marker. Docs call it single-CPU, note locking/scheduler ordering concerns and no SMP proof. |
| Security/capabilities/admission | IMPLEMENTED_NOT_FULLY_VERIFIED | `kernel/object.c`, `kernel/intent.c`, `kernel/security_*.c`, `docs/SECURITY_MODEL.md`; policy and security runtime markers are required by workflow. Full compatibility runtime isolation and package admission flow are not implemented. |
| Native app registry/runtime | PARTIALLY_IMPLEMENTED | `user/desktop/desktop_manager.[ch]`, `tests/desktop_manager_test.c`; fixed-size manifest registry, dependency preflight, selection and host unit test target. Header explicitly says metadata entry point is not opened/executed and this is not a process launcher. |
| Graphics/desktop | PARTIALLY_IMPLEMENTED | Kernel display/device interfaces and desktop/security service stubs exist; `docs/V2-UNIFIED-APPLICATION-RUNTIME.md` places desktop/runtime pieces in userspace. No verified full native desktop or installer workflow in the checked-in tree. |
| Network | IMPLEMENTED_NOT_FULLY_VERIFIED | `kernel/network.c`; workflow requires network protocol/socket marker. Hardware coverage and broad application networking API not demonstrated by that marker. |
| PE inspection | PARTIALLY_IMPLEMENTED | `kernel/pe_inspect.c`, `kernel/include/pe_inspect.h`; bounded PE metadata inspection is present and exposed to kernel-side compatibility code. It is not a mapped/runnable PE loader. |
| WinBridge / Win32 compatibility | NOT_IMPLEMENTED | No user-space WinBridge runtime or Windows API implementation exists in the main tree. `docs/WINDOWS-APP-INSTALLATION.md` labels itself a design specification and says implementation is not verified. PR #124 is open and does not change main. |
| NT driver compatibility | DOCUMENTATION_ONLY | The current `kernel/nt_compat.[ch]` offers a policy/dispatch/resource contract but explicitly does not load Windows PE drivers as native modules. Windows kernel drivers remain out of scope for app compatibility. |
| Installer, MSI, dependencies, rollback | DOCUMENTATION_ONLY | Windows install design describes detector, dependency broker, transaction manager, isolation and rollback. No installer/prefix/package transaction implementation is present in the tree. |
| Application sandbox / isolation policy | PARTIALLY_IMPLEMENTED | Kernel process policies, handles, security admission and filesystem authorization exist; per-app filesystem view, quotas, complete syscall/API policy and WinBridge containment are not established. |
| Build/test infrastructure | IMPLEMENTED_AND_VERIFIED | `Makefile`, scripts and Actions define host tests, ISO build and QEMU boots. Local `make`, host tests, both QEMU marker suites, script syntax, and security contract checks passed; hosted Security #8495 and Build/boot #9000 also passed on the audited executable source. Physical hardware and UEFI are unverified. |

Statuses deliberately distinguish source presence, test hooks, and end-to-end readiness.

## Architecture and integration contracts

### Native execution (current path and target)

`native ELF file -> VFS/admission -> pros_elf_load() -> address_space -> pros_process/thread -> CPL3 -> syscalls/IPC -> kernel services`

The checked-in path loads `/init`; it is not a general spawn/exec contract. Use `docs/NATIVE-SPAWN-CONTRACT.md` as the starting proposed contract. Its required sequencing—bounded user input, VFS executable reference, admission, isolated address space, ELF load/rollback, process/thread publication, stable interrupt-frame/CPL3 entry, and cleanup—is consistent with current ownership APIs. A spawn syscall, thread-stack ownership contract and tested user entry handoff remain prerequisites. Do not duplicate or silently alter the existing syscall ABI.

### Windows execution (target; not implemented)

`installer/file manager -> bounded format detection -> install transaction/dependency broker -> user-space WinBridge PE loader -> user-space Windows API/runtime registration and resolution -> existing native process/address-space, VFS, IPC, graphics and network services`

WinBridge should remain in userspace. Kernel work should be limited to verified missing primitives behind stable syscalls, capabilities and VFS APIs. The existing kernel PE inspection and `nt_compat` driver ABI are separate inspection/driver scaffolds, not the application runtime. Do not treat the driver compatibility contract as a way to run Windows applications.

### Interfaces and missing contracts

- **Executable loading:** native interface is `pros_elf_load()` from `kernel/include/elf_loader.h`, used by init. A user-space WinBridge PE loader contract is absent on main. PR #123 proposes one; review and reconcile it with the actual native ABI before adoption.
- **Process create/terminate:** `process_create/exit/wait` in `kernel/include/process.h`; create publishes a process but does not construct a loaded runnable process. Public spawn/exec missing.
- **Address space/protection:** `pros_address_space` APIs map user pages under user permission/W^X checks. PE loader needs reserve/map/unmap/protect, per-section permissions, relocation support, image lifetime and rollback. Only expose required safe operations through syscall/capability gates.
- **Runtime lifecycle/API resolution:** no WinBridge init/shutdown or DLL/API registry exists in main. Proposed userspace runtime must define module lifetime, import resolution, versioned API sets, unsupported-call errors, logging, and process exit cleanup.
- **Filesystem/permissions:** route installation and file access through VFS handles and existing identity/authorization. Per-app roots and transaction journal are missing. Never bypass VFS using raw host/kernel paths.
- **Dependencies/isolation:** no trusted Windows runtime dependency resolver or complete per-app sandbox. Require trusted provenance/hash/version/architecture, explicit capability manifest, constrained search paths and quotas before launching.
- **Errors/logging:** reuse kernel error conventions only at syscall boundary; user-space runtime should return structured stage/API/module diagnostics and persist logs through authorized VFS. No compatibility log/telemetry ABI exists.
- **Build boundary:** kernel remains freestanding C/assembly. WinBridge is a separately built userspace component and must not link compatibility implementation into kernel core. Current user tree has no general runtime loader/build target, so that boundary must be added deliberately.

## Dependency-based roadmap

1. **Foundation audit & architecture** — this document plus this turn's log; reconcile with open #123/#124/#183 and current-main contracts.
2. **PE parsing and loader** — userspace bounded PE32/PE32+ parser; architecture/machine checks; sections, imports, relocations and protections; fuzz/property and malformed-image tests. May prototype parser independently, but cannot launch until process/memory prerequisites hold.
3. **Process execution and memory foundations** — complete native spawn/exec, thread stack allocation/ownership, safe CPL3 first entry, VM reserve/protect and rollback. Required before executable PE mapping or user runtime.
4. **WinBridge runtime and API compatibility** — runtime lifecycle, module/API registry, explicit supported API subset, syscall/native-service adapters and executable tests. Requires steps 2–3.
5. **Filesystem, installer transactions and dependency handling** — VFS-backed per-app profile, trusted dependency catalogue, journaling, interrupted recovery/rollback. Can design in parallel; execution/install depends on step 4 contracts.
6. **Application isolation/security policy** — per-app identity/capability sandbox, quotas, child process policy, security logging, adversarial tests. Design in parallel; must gate installation/execution before broader compatibility claims.
7. **Native GUI integration and installation workflow** — file-manager/Software Center flow after registry, process API, install transaction and permissions are stable.
8. **MSI support** — only after EXE loader/runtime, transactions, custom-action sandbox and recovery are tested.
9. **Microsoft Office feasibility investigation** — begin with official deployment requirements and API/COM/Click-to-Run dependency gap analysis after API registry exists; no compatibility assumption or installer execution before prerequisites.
10. **End-to-end integration, recovery, security and release verification** — exact-head CI, malformed-input/fuzz, permission and rollback tests, reproducible install/launch/uninstall and supported-app matrix.

## Checks and limitations

The private repository was assembled into a local source snapshot from the authenticated GitHub API at audited base `fc8604aca130561182e0e1b50077654569ba5e80`. The PR changes documentation only; executable source and test inputs are identical to that base.

- `make` **PASS** (exit 0): built `build/prosenjitOS.iso` and `build/prosenjit-native-bios.img`; formatted the disposable native ProsenjitFS image.
- `make desktop-unit-test security-service-test` **PASS** (exit 0): both desktop manager and security control-center dispatcher tests passed.
- Workflow script syntax checks: `bash -n scripts/desktop_complete.sh`, `bash -n scripts/test_desktop_manager.sh`, and `bash -n scripts/test_security_control_center_service.sh` **PASS**.
- ISO QEMU boot: `timeout 20s qemu-system-x86_64 -cdrom build/prosenjitOS.iso -display none -serial file:build/qemu-serial.log -no-reboot -no-shutdown -d int -D build/qemu-debug.log`; expected timeout exit 124. All **37/37** `require_log` markers in `.github/workflows/build.yml` were present.
- Native BIOS QEMU boot: `timeout 20s qemu-system-x86_64 -drive format=raw,file=build/prosenjit-native-bios.img,if=ide -display none -serial file:build/native-qemu-serial.log -no-reboot -no-shutdown -d int -D build/native-qemu-debug.log`; expected timeout exit 124. All **41/41** `require_native_log` markers were present.
- Security architecture workflow contract check **PASS**: all required markers in `docs/SECURITY-MALWARE.md` and `docs/ROADMAP.md` validated.
- Static analysis was not run; no static-analysis target is defined in the inspected Makefile/workflows.
- On the current audited source PR head `d0f9e933f298da7a2760dee605850e83fcab4bbe`, GitHub hosted Security run #8495 and Build/boot run #9000 both **passed**. Their executable source is identical to audited main; the PR changes documentation only.
- Earlier Actions observations: PR #305 run #8990 was in progress, and #8989/#8988 were cancelled as newer commits superseded those runs under workflow concurrency. The cancellation is not a source/test failure diagnosis.

Open PRs relevant to scope: #305 (scheduler/VFS audit), #183 (kernel/boot/hardware audit), #123 (WinBridge user-space loader contract), #124 (user-space PE metadata parser), and #164 (native app registry). Their proposals remain distinct from implementation on `main`.

## Next task

Start Part 2 with a source-first **native process execution and VM integration gate**: reconcile `docs/NATIVE-SPAWN-CONTRACT.md` with `process_create()`, `pros_init_load()`, `thread_init()`, syscall policy, user address-space APIs, and thread stack ownership; specify and test a general safe CPL3 spawn path. In parallel, review open PR #124's user-space PE parser as parser-only work. Do not implement API compatibility or claim Windows execution until the native spawn and user-memory/protection contracts are verified.
