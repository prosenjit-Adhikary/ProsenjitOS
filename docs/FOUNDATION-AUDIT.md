# Foundation Audit & Application Runtime Architecture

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


## 2026-12-26 — CPU topology/lifecycle policy foundation

- Ported bounded CPU candidate construction and atomic lifecycle transitions onto the current ACPI/E820 integration base.
- Candidate admission rejects duplicate APIC IDs/processor UIDs, reserved MADT flags, malformed x2APIC indicators, unsupported x2APIC candidates, and an absent/disabled BSP. Output remains unchanged on failure.
- Lifecycle compare/exchange permits one caller to claim a state transition; APIC identity is checked before ONLINE publication; BSP cannot enter ordinary stop.
- Host tests include a concurrent two-caller STARTING claim race.
- This is not AP startup: no INIT/SIPI, GS_BASE/SWAPGS, per-CPU descriptor installation, AP scheduler participation, remote TLB shootdown, or SMP-safe scheduler/process/IPC is delivered.


## 2026-12-26 — BSP GS_BASE/SWAPGS and FS/GS state integration (Draft #887)

- Added BSP-only CPU topology fallback and initialized the validated CPU-local registry after ACPI discovery; APs remain offline.
- Cleared firmware FS_BASE/GS_BASE/KERNEL_GS_BASE before IDT load and disabled CR4.FSGSBASE.
- Added per-thread FS/GS state, scheduler save/restore with local interrupts disabled, current-thread/RSP0 mirrors in the BSP CPU-local record and a process_set_current()-owned current-process mirror, syscall ownership validation, and a lock-free NMI observer.
- Reused the existing bootstrap TSS setup in cpu_security_init: RSP0, IST1/2/3 at offsets 36/44/52, and I/O-map base 104 are already initialized before LTR.
- Added SWAPGS to CPL3 syscall, timer and keyboard entry/exit; exception/NMI path uses paranoid GS_BASE classification for transition-window safety.
- Corrected the timer no-switch frame cleanup to skip only vector/error (16 bytes), preserving saved RAX; replaced the old incorrect source invariant with an explicit regression assertion.
- Not yet validated: exact-head Build/Boot, Security Architecture, ISO QEMU, Native BIOS QEMU. CPL3 timer preemption remains gated off; AP startup, AP-online scheduler participation, SMP queue/registry/IPC safety, and remote TLB shootdown remain incomplete.

- Scheduler park/error paths now detach FS/GS and the current-thread mirror, update active and prepared RSP0, switch to kernel CR3, then move the actual RSP to the bootstrap stack before STI/HLT. This avoids idling on a blocked/dead thread stack; it is BSP-only and does not complete SMP reclamation or remote TLB quiescence.


## 2026-12-26 — ticket-lock foundation status

- Selectively ported the IRQ-state helper and fair ticket-lock primitive to the current-main dependency chain; the prior PR #884 branch was not merged wholesale because its base was substantially stale and GitHub reported the current-main comparison as conflicted.
- The shared ticket lock combines per-CPU maskable-IRQ exclusion with atomic FIFO ticket ownership. Its contract forbids recursion, sleep, yielding/context switches, blocking I/O and NMI acquisition.
- PCI Configuration Mechanism #1 now uses the common ticket lock for each address/data dword transaction. Separate public calls are not one atomic multi-register transaction.
- This narrow prerequisite does not make the scheduler SMP-safe: PMM, paging, address spaces, scheduler queues, thread/process registries, IPC waiter transitions, allocator metadata, and object lifetimes still need complete lock/lifetime protocols. The integrated two-live-CPL3 timer-preemption gate must also be retained and revalidated.
- APs remain offline. No INIT/SIPI startup, AP scheduler participation, active-CPU address-space tracking, remote TLB shootdown, or deferred reclamation is claimed by this prerequisite.
- Exact current-main Build/Boot + Security, ticket-lock host contention, ISO QEMU, Native BIOS QEMU and ProsenjitFS/ATA persistence validation are required before merging this slice.

## 2026-12-26 — per-CPU identity and GS_BASE resolution prerequisite

- Replaced the BSP-global current-CPU accessor with lookup from the executing CPU's CPUID.01H xAPIC ID against the validated CPU-local registry. The candidate resolver deliberately accepts an offline AP record during private C-entry setup.
- The normal `kernel_cpu_current_local()` accessor now additionally requires the record's release-published `online` bit and `IA32_GS_BASE == cpu->self`; it no longer silently returns the BSP record to another processor or through a user-GS window.
- Added host regressions proving an offline AP candidate can be identified, while the online accessor rejects it; reserved ID-register bits and unknown IDs leave outputs untouched.
- Current kernel topology bootstrap passes `x2apic_available=0`; this resolver intentionally uses CPUID leaf 1's 8-bit xAPIC ID. x2APIC IDs above 255 remain unsupported and must fail closed until an x2APIC ID-register/MSR path is integrated.
- This does not start APs or publish any AP online. It does not make scheduler queues, process/thread/IPC lifetime, PMM/VMM, or TLB shootdown SMP-safe. AP admission remains blocked until those gates and multi-vCPU tests pass.


## 2026-12-26 — SMP current-CPU identity reconciliation and exact-head validation

- Exact source head: `57a513f857f59cc9e12684e33f70842aa3a9d478`.
- Reconciled the duplicate CPU-local candidate implementations from the overlapping identity branches. Candidate lookup validates the immutable CPU identity tuple (logical/topology index, xAPIC ID, UID, BSP role, self-pointer, reserved fields and duplicate identities) without reading mutable AP descriptor/IDT/IPI/TLB preparation state. The normal current-CPU path still requires acquire-published `online == 1` and validates the selected record's complete descriptor/IDT/TLB invariants.
- `kernel_cpu_current_local()` also reads `IA32_GS_BASE` and requires it to equal the selected record's `self` pointer. The kernel resolver cross-checks the selected record against the ACPI-derived topology and rejects x2APIC in this 8-bit xAPIC implementation.
- Host regression coverage verifies that an offline AP candidate can be resolved while its private descriptor preparation is partial, while the online/current accessor rejects that same incomplete record. The CI path-mapping suite explicitly covers the kernel current-CPU resolver.
- Build/Boot run [51923408157](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51923408157): **PASS**. Exact-head Security Architecture run [51923408147](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51923408147): **PASS**.
- Build logs confirm: CI changed-path dependency mapping PASS; QEMU timeout policy PASS (ISO, no-APIC ISO and Native BIOS each >=30 seconds); desktop script validation and DML unit tests PASS; Security Control Center service dispatcher tests PASS; timer/IRQ invariants PASS; kernel/ISO/native image builds PASS; ProsenjitFS format/mount/allocation/journal/recovery PASS; ISO QEMU PASS; Native BIOS QEMU PASS; ATA PIO -> MBR -> ProsenjitFS persistent mount PASS. The two-CPL3-thread timer handoff marker remains at exactly two handoffs on ISO and Native BIOS.
- Safety boundary: this is identity/lookup hardening only. No AP is started, published online or admitted to the scheduler by this change. AP startup, scheduler/registry/thread/process/IPC lifetime synchronization, LAPIC IPI dispatch, active address-space residency, remote TLB shootdown/acknowledgement and deferred reclamation remain separate mandatory gates.


## 2026-12-26 — ticket-lock foundation status

- Selectively ported the IRQ-state helper and fair ticket-lock primitive to the current-main dependency chain; the prior PR #884 branch was not merged wholesale because its base was substantially stale and GitHub reported the current-main comparison as conflicted.
- The shared ticket lock combines per-CPU maskable-IRQ exclusion with atomic FIFO ticket ownership. Its contract forbids recursion, sleep, yielding/context switches, blocking I/O and NMI acquisition.
- PCI Configuration Mechanism #1 now uses the common ticket lock for each address/data dword transaction. Separate public calls are not one atomic multi-register transaction.
- This narrow prerequisite does not make the scheduler SMP-safe: PMM, paging, address spaces, scheduler queues, thread/process registries, IPC waiter transitions, allocator metadata, and object lifetimes still need complete lock/lifetime protocols. The integrated two-live-CPL3 timer-preemption gate must also be retained and revalidated.
- APs remain offline. No INIT/SIPI startup, AP scheduler participation, active-CPU address-space tracking, remote TLB shootdown, or deferred reclamation is claimed by this prerequisite.
- Exact current-main Build/Boot + Security, ticket-lock host contention, ISO QEMU, Native BIOS QEMU and ProsenjitFS/ATA persistence validation are required before merging this slice.

## 2026-12-26 — per-CPU identity and GS_BASE resolution prerequisite

- Replaced the BSP-global current-CPU accessor with lookup from the executing CPU's CPUID.01H xAPIC ID against the validated CPU-local registry. The candidate resolver deliberately accepts an offline AP record during private C-entry setup.
- The normal `kernel_cpu_current_local()` accessor now additionally requires the record's release-published `online` bit and `IA32_GS_BASE == cpu->self`; it no longer silently returns the BSP record to another processor or through a user-GS window.
- Added host regressions proving an offline AP candidate can be identified, while the online accessor rejects it; reserved ID-register bits and unknown IDs leave outputs untouched.
- Current kernel topology bootstrap passes `x2apic_available=0`; this resolver intentionally uses CPUID leaf 1's 8-bit xAPIC ID. x2APIC IDs above 255 remain unsupported and must fail closed until an x2APIC ID-register/MSR path is integrated.
- This does not start APs or publish any AP online. It does not make scheduler queues, process/thread/IPC lifetime, PMM/VMM, or TLB shootdown SMP-safe. AP admission remains blocked until those gates and multi-vCPU tests pass.


## 2026-12-26 — SMP current-CPU identity reconciliation and exact-head validation

- Exact source head: `57a513f857f59cc9e12684e33f70842aa3a9d478`.
- Reconciled the duplicate CPU-local candidate implementations from the overlapping identity branches. Candidate lookup validates the immutable CPU identity tuple (logical/topology index, xAPIC ID, UID, BSP role, self-pointer, reserved fields and duplicate identities) without reading mutable AP descriptor/IDT/IPI/TLB preparation state. The normal current-CPU path still requires acquire-published `online == 1` and validates the selected record's complete descriptor/IDT/TLB invariants.
- `kernel_cpu_current_local()` also reads `IA32_GS_BASE` and requires it to equal the selected record's `self` pointer. The kernel resolver cross-checks the selected record against the ACPI-derived topology and rejects x2APIC in this 8-bit xAPIC implementation.
- Host regression coverage verifies that an offline AP candidate can be resolved while its private descriptor preparation is partial, while the online/current accessor rejects that same incomplete record. The CI path-mapping suite explicitly covers the kernel current-CPU resolver.
- Build/Boot run [51923408157](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51923408157): **PASS**. Exact-head Security Architecture run [51923408147](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51923408147): **PASS**.
- Build logs confirm: CI changed-path dependency mapping PASS; QEMU timeout policy PASS (ISO, no-APIC ISO and Native BIOS each >=30 seconds); desktop script validation and DML unit tests PASS; Security Control Center service dispatcher tests PASS; timer/IRQ invariants PASS; kernel/ISO/native image builds PASS; ProsenjitFS format/mount/allocation/journal/recovery PASS; ISO QEMU PASS; Native BIOS QEMU PASS; ATA PIO -> MBR -> ProsenjitFS persistent mount PASS. The two-CPL3-thread timer handoff marker remains at exactly two handoffs on ISO and Native BIOS.
- Safety boundary: this is identity/lookup hardening only. No AP is started, published online or admitted to the scheduler by this change. AP startup, scheduler/registry/thread/process/IPC lifetime synchronization, LAPIC IPI dispatch, active address-space residency, remote TLB shootdown/acknowledgement and deferred reclamation remain separate mandatory gates.

## 2026-12-26 — AP startup protocol and trampoline artifacts

- Selectively ported the old AP startup mailbox, bounded INIT/SIPI callback state machine, SIPI-page selector, flat real-mode trampoline, and 32-bit-to-64-bit transition stub onto the current #900 dependency head.
- Integrated host tests for the reserved low-memory SIPI page and versioned mailbox/state transitions; assembled the trampoline and rejected any image larger than 0xC00 bytes.
- Embedded the real-mode trampoline blob as read-only kernel data for the next AP C-entry integration. The transition stub is assembled but not linked until its C-entry symbol is added.
- Normal boot remains unchanged: it does not copy the trampoline to low memory, invoke INIT/SIPI callbacks, publish any AP online, or schedule an AP.
- This stage is protocol/artifact readiness only. AP private descriptor installation at runtime, real QEMU INIT/SIPI entry, AP-local IPI/NMI/TLB acceptance, online publication, remote TLB quiescence, and AP scheduler admission remain pending.

## 2026-12-26 — AP READY lifecycle gate restacked on reconciled CPU identity

- Rebased the CPU lifecycle READY prerequisite onto the reconciled current-main CPU identity branch; the prior lifecycle branch had diverged from its base after seven identity commits and is retained unchanged for audit history.
- Added the explicit `DISCOVERED -> STARTING -> READY -> ONLINE` lifecycle. `pros_cpu_runtime_mark_ready()` is AP-owned and validates observed xAPIC identity; `pros_cpu_runtime_mark_online()` accepts READY only. READY is not an online CPU and does not contribute to online_count.
- Failure is allowed only from STARTING or READY using CAS; once ONLINE wins, normal STOPPING/OFFLINE handling is required. BSP lifecycle transitions remain prohibited.
- Host tests preserve terminal FAILED state in an independent fixture and cover READY gating, APIC identity mismatch, online-count isolation and concurrent start-claim arbitration.
- CI path mapping now requires the desktop script/DML and Security Control Center service gates for CPU topology/lifecycle changes, in addition to kernel build, ISO/Native BIOS boot, FS diagnostics and timer/IRQ checks. The mapping test asserts both extra gates; changing the selector/test selects the full matrix.
- This is a lifecycle policy boundary only. It sends no INIT/SIPI, does not execute AP C-entry, does not install AP-private live descriptors/GS, does not publish AP online at boot, and does not enable AP scheduling, IPI delivery, remote TLB shootdown or reclamation.

## 2026-12-26 — shared physical allocator synchronization prerequisite

- Added one IRQ-safe FIFO ticket lock around every public PMM metadata operation: single-page allocation/free, contiguous allocation/free, bounded contiguous allocation, user-page allocation/classification, managed/allocated queries, managed-extent queries, high-memory allocation enablement, and page-count/failure counters.
- Split public wrappers from lock-held implementation helpers. The PMM self-test acquires the lock once and calls only internal helpers, avoiding recursive ticket-lock acquisition. PMM internals do not call paging; boot memory-map initialization remains boot-only and must complete before any AP can be published online.
- Added an eight-pthread host stress test (9,600 worker batches; 115,200 single-page allocation/free attempts) with a separate atomic live-page bitmap to detect duplicate simultaneous allocation, plus user-page classification, aligned/bounded contiguous allocation, free-count restoration, and PMM invariant checks.
- CI path selection for PMM source/header/test/script now requires the concurrency host test, kernel build, ISO build/boot, Native BIOS build/boot and filesystem diagnostics. Because the classifier, mapping test and workflow changed, the full matrix is selected. The required CI mapping/QEMU timeout, Desktop/DML and Security Control Center service steps must remain enabled and are checked on the exact PR head.
- Locking boundary: this protects PMM allocator metadata only. It does not make page-table mutation concurrent-safe, protect address-space lifetime, pin user pages, or authorize freeing any page that may still be translated/cached by another CPU. Paging/address-space synchronization and TLB shootdown acknowledgements are still mandatory before SMP address-space activation or reclamation.

## 2026-12-26 — shared kernel paging-tree serialization prerequisite

- Added an IRQ-safe FIFO ticket lock around the public kernel paging-tree map/unmap, region map/unmap, translation/query and physical-limit APIs. Region mapping rollback uses an internal leaf-unmap helper while the outer transaction already owns the paging lock; it never recursively enters a public wrapper.
- The sole nested lock order is `paging_lock -> pmm_lock`: page-table growth obtains PMM pages while the paging lock is held. PMM code never calls back into paging. The page-table root pointer is no longer exported; address-space creation copies the kernel-owned PML4 entries under the paging lock.
- `paging_init()` remains BSP/boot-only and must finish before AP online publication. It builds the initial tree without concurrent AP access.
- Added a source-level regression contract for wrapper lock boundaries, rollback helper use, no raw PML4 pointer escape, and the locked root snapshot. This contract is not a hardware SMP/TLB test.
- Explicitly not solved by this prerequisite: user address-space per-space mutation locks, kernel PML4-root propagation to address spaces created before new root slots appear, active-CPU residency tracking, remote TLB shootdown/IPI acknowledgements, page-table reclamation, scheduler/process/thread/IPC lifetime, or AP startup. Local `INVLPG` only invalidates the current CPU; APs remain offline until remote invalidation is implemented and tested.
