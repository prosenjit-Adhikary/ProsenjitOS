# DML Session Runtime — Phase 3 Status

Date: 2026-12-11  
Scope: userspace Desktop Management Layer (DML) session orchestration and native process adapter.

## Implemented on the DML branch

- Bounded dependency-first startup with shared-dependency de-duplication and cycle/missing-dependency rejection.
- One active root session per runtime; explicit profile lifecycle states; reverse-order shutdown.
- Transactional startup rollback, retained ownership after stop failure, cleanup retry, and failure-event reporting.
- Bounded lifecycle event queue with monotonically sequenced events and runtime/session generation tags.
- Runtime-local session references bind root slot + generation + runtime cookie + runtime address. Stop/restart and runtime-lifetime changes invalidate stale references. These tokens are identity only, never authorization capabilities.
- One global atomic nonblocking operation gate serializes init/start/stop/query/event/session-reference APIs. Concurrent operations and backend callback re-entry fail closed with ESTATE; a deterministic pthread regression covers this behavior.
- Native DML backend adapter constructs the versioned PROCESS_SPAWN V2 request, creates per-child IPC control endpoints, sends STOP/ACK, polls process wait, supports an explicitly opted-in force-termination fallback, and retains ownership for retry after timeout or provider-cleanup failure.
- Native backend initialization requires a package-manager preflight callback. It can reject a normalized path/manifest before IPC or process creation, but it is not an authenticity proof and cannot bind a decision to the later VFS object or bytes. Kernel PROCESS_SPAWN must independently enforce executable admission against the exact stable file snapshot; production authenticated trust-grant provisioning remains incomplete.
- Session-control child helper validates STOP/ACK messages and makes ACK retry idempotent if shutdown has already completed.

## Architecture and security boundaries

- The DML session reference is not a kernel object, capability, or cross-process authorization token. Kernel process handles/capabilities and IPC authorization remain authoritative.
- DML lifecycle events are userspace runtime notifications. They do not replace the kernel EVENT object subsystem or establish kernel session-scoped EVENT authorization.
- The native backend has both mock-transport host coverage and a real CPL3/QEMU smoke path. In parent mode, the smoke ELF uses the default `int 0x80` transport, starts a nested VFS-backed child through PROCESS_SPAWN V2, sends STOP, validates ACK, waits for child exit, closes both endpoint handles, and verifies the backend slot/runtime session are inactive. The child receives the two control capabilities, services STOP/ACK, and exits with the fixture's expected status. Exact-head QEMU evidence is recorded below.
- The integrated Phase 3 branch is stacked on the Phase 2 IPC operation-pinning/receive-transaction branch. Its ancestry contains the canonical PROCESS_SPAWN V2, PROCESS_WAIT, PROCESS_TERMINATE, IPC_CREATE, IPC_TRY_RECEIVE, and SCHED_YIELD kernel ABI implementation. `dml_native_abi.h` aliases `include/abi/process.h` and `include/abi/syscall.h` directly; the compatibility fallback and locally duplicated syscall-number values have been removed. Exact-head host/security CI and ISO + native BIOS QEMU now exercise the real CPL3 native-backend parent/child STOP/ACK/wait/handle-close path.
- The runtime supports one active root session per instance. Parallel multi-session orchestration is not implemented.
- Suspend/resume is not implemented: the current native process ABI has no process suspend/resume contract, and the DML backend operations expose only start/stop.
- Session-associated processes are dependency-ordered by DML. Full registration/ownership inside the kernel service manager, service restart policy, and service-health supervision are not implemented.
- The native adapter's package root and manifest path are inputs, not proof of package authenticity. It must remain unavailable for filesystems/packages whose executable trust state is UNKNOWN.

## Integrated Phase 3 branch checkpoint

- Integration branch: `phase3/dml-kernel-integration-20261211`, stacked on Phase 2 IPC receive transaction PR #783.
- The branch imports the DML catalog, dependency manager, runtime, native process adapter, STOP/ACK helper, host tests, and scripts into the same ancestry as the Phase 1 process ABI and Phase 2 IPC syscall implementation.
- The DML native ABI now consumes the canonical shared ABI headers with no local syscall number table or fallback process request layout.
- The mandatory preflight callback pattern from PR #782 remains required, but it is not an authenticity proof; kernel PROCESS_SPAWN must admit the exact executable object/snapshot. Production authenticated trust-grant provisioning remains an open gate.

## Exact-head verification evidence

The executable trust-gate implementation is at exact PR #782 head `e37cb8704850817c9c84f122b647d49239a4bee9`. Build and boot-test run `48696491345` completed successfully; its host DML test step ran `scripts/test_desktop_manager.sh` and reported `desktop manager tests passed`, `desktop runtime tests passed`, and `desktop native process backend tests passed`. Security architecture run `48696491349` completed successfully. The PR targets the DML adapter branch, so kernel build/ISO QEMU/native BIOS QEMU steps were skipped by the workflow's base-branch selection; these results are not a combined kernel+DML integration or real CPL3 launch.

| Scope | Exact commit | Build/Boot | Security Architecture | What the evidence covers |
|---|---|---|---|---|
| DML runtime, event queue, native adapter, session refs, atomic gate | `90809abd55e5a1ec580d26cb4ea5cc168ebe1e2d` | Run `48692840244` PASS | Run `48692840192` PASS | DML host tests and security checks; not a real DML CPL3 launch |
| Native executable trust verifier gate | `e37cb8704850817c9c84f122b647d49239a4bee9` | Run `48696491345` PASS | Run `48696491349` PASS | DML host tests include verifier-denial/no-syscall regression; kernel/QEMU jobs skipped for this feature-branch target |
| Phase 1 process ABI positive request/reap regression | `4bffbb05858c67dbce0b386f4c494bcb04993492` | Run `48689633646` PASS | Run `48689633625` PASS | Kernel build/boot test and process request regression on that exact Phase 1 stack |
| Phase 2 IPC object pinning/control syscalls and EVENT timeout regression | `939623848940ca1c716c672533102c5ff4267fc6` | Run `48689801617` PASS | Run `48689801410` PASS | Kernel build/ISO QEMU/native BIOS QEMU and security checks on that exact Phase 2 stack |

The PR #784 results below are historical checkpoints and do not validate the current integration tree. The current synchronized PR #796 head `60368be3e12bb5b33626a98fbb6f7fe0af58ecc7` now has combined exact-head Build/Boot and Security Architecture success, including ISO and native BIOS QEMU evidence for the real CPL3 DML native-backend parent/child transaction (see the 2026-12-24 checkpoint below).

## Remaining Phase 3 gates

1. Production authenticated package trust-grant provisioning bound to the exact executable object/snapshot. The current QEMU fixture uses a test-only verifier callback; it is not production package trust.
2. Explicit before/after kernel process, handle, and IPC-channel count assertions for the nested native-backend transaction. Current QEMU evidence proves the DML adapter slot is cleared, both endpoint-close operations succeed (required for native_stop success), and the DML parent is fully reaped, but does not yet report a complete global resource-count baseline.
3. Negative CPL3/QEMU cases for missing session-control feature support, unauthorized/forged control handles, trust denial, malformed ACK, child crash, STOP timeout, and retryable cleanup.
4. Kernel-enforced multi-session isolation and concurrent session ownership, after the process/IPC/SMP synchronization contract is reviewed and tested.
5. Suspend/resume remains unsupported until a reviewed native process/scheduler contract exists; it must fail closed.
6. Bounded service-crash supervision/restart policy and failure/retry tests. The current runtime provides dependency ordering, rollback, and explicit retry, not production supervision.
7. Independent review and dependency-stack merge gates. PR #796 remains Draft/Open and unmerged; successful exact-head CI does not authorize merge.
8. Complete Windows waitability (wait-any/wait-all, timeout, guest syscall/result mapping, CPL3 tests) on its own Phase 2 branch before claiming cross-platform wait compatibility.

**Status: real CPL3 native-backend parent/child STOP/ACK/wait/endpoint-close/reap integration PASS on exact-head ISO and native BIOS QEMU; Phase 3 production completion remains IN PROGRESS / NOT COMPLETE.**


### Combined DML + Phase 1/2 ABI source verification — 2026-12-11

- Exact combined source head `f5abe6256934f8624c332e30eb373abba05b8257` (PR #784): Build/Boot workflow `48697652774` SUCCESS and Security Architecture workflow `48697652792` SUCCESS.
- The combined-head build job ran the DML host suite and logs confirm: `desktop manager tests passed`, `desktop runtime tests passed`, `desktop native process backend tests passed`, `DML session control protocol tests passed`, and `desktop catalog tests passed`.
- Kernel build/QEMU steps were skipped for this DML-only diff. The unchanged kernel/IPC base head `ed84a255983283b867ce0ffa7687f7327d89e89f` (PR #783) separately passed warnings-as-errors kernel build and ISO QEMU boot in Build/Boot run `48697198051`; Security Architecture run `48697198027` also succeeded. PR #783's Native BIOS QEMU step was skipped by path policy.
- This proves source/ABI compilation and host tests across the stacked ancestry, not a real CPL3 DML start/STOP/ACK/reap. The kernel's existing CPL3 IPC/EVENT smoke test is not the same as exercising the DML native backend.


## 2026-12-13 — refreshed Phase 2 base integration gate

- The current base dependency PR #783 has advanced to exact head `86836dc0c10d776863ae5a84ff02e088506f0b24`; Build/Boot #49067604879 and Security Architecture #49067604859 both succeeded.
- This DML integration branch must be validated again against that updated base ancestry. Earlier PR #784 runs #48698256797 (Build/Boot) and #48698256781 (Security) passed on the previous base snapshot and are historical evidence only for that exact merge ref.
- The DML host tests validate runtime lifecycle/rollback, generation-bound session references, mandatory executable preflight rejection, native spawn-v2 request construction, STOP/ACK protocol retry behavior, and cleanup retention through injected syscall transports. They do not validate production package authenticity.
- No actual CPL3 DML application has yet been launched by QEMU through the integrated native backend to prove trusted spawn, STOP/ACK, exit, parent wait/reap, both endpoint closes, and return of process/handle/channel counts to baseline. Suspend/resume, session-associated service restart/supervision, and multi-session isolation remain unimplemented.


## 2026-12-13 — freestanding CPL3 compilation gate

- Added a second compilation mode to `scripts/test_desktop_manager.sh` for the native DML manager, runtime, process backend, and session-control implementation. It uses the project's x86-64 freestanding constraints: `-ffreestanding`, `-fno-builtin`, `-fno-pie`, `-fno-stack-protector`, `-mno-red-zone`, `-mno-sse`, `-mno-mmx`, and warnings-as-errors.
- Exact source head: `4670f81c5e68e866316d3081d63920548f3e1f5e`.
- Build/Boot workflow `49134494742` completed SUCCESS; its build job `151145028303` ran `scripts/test_desktop_manager.sh` and all existing DML host tests completed successfully. The freestanding object compilation is part of that script and the job's successful exit confirms all four translation units compiled with the additional flags.
- Security Architecture workflow `49134494732` completed SUCCESS on the same exact PR head.
- This closes the freestanding compile-compatibility gap only. It does not link or launch a DML executable in CPL3 and does not verify PROCESS_SPAWN V2, STOP/ACK, wait/reap, or handle/channel count restoration in QEMU. Phase 3 remains IN PROGRESS / NOT COMPLETE.


## 2026-12-13 — freestanding object-set link gate

- Extended `scripts/test_desktop_manager.sh` beyond per-translation-unit freestanding compilation: the four native DML objects are now combined with an x86-64 relocatable link (`ld -m elf_x86_64 -r`).
- This verifies compatible ELF object formats, resolves cross-translation-unit references where possible, and detects duplicate symbol definitions before a future final userspace link.
- The gate deliberately does not claim a final executable: unresolved platform/runtime symbols remain the responsibility of the future native userspace runtime/link contract. No user executable is embedded into the kernel and no production spawn path is changed.
- Source commit: `59f7c715bd579faabdb01e02479cf308910939b6`. CI for this exact head must pass before this gate is considered verified.
- Phase 3 remains IN PROGRESS / NOT COMPLETE. Real CPL3 DML launch, STOP/ACK, process wait/reap, handle/resource restoration, and kernel-enforced session isolation remain open requirements.


## 2026-12-13 — real CPL3 launch-path audit

A source-level audit of the current integration branch found that the remaining CPL3 smoke test cannot safely be added by merely linking the existing DML objects:

- `scripts/build.sh` compiles kernel translation units only. It has no `user/desktop` executable target, user linker script, user entry/startup object, or packaging/install step.
- `user/README.md` describes the intended user-mode path but explicitly records that a complete userspace exec/service-launch path is not yet present.
- The kernel's current CPL3 fixture is not a standalone userspace program: `kernel/kernel.c` copies the kernel-linked `.user_text` section into a synthetic ELF image. Its process lifecycle test entry is likewise a kernel-linked test symbol.
- `kernel/elf_loader.c` accepts static x86-64 ET_EXEC images and rejects PT_INTERP, PT_DYNAMIC, and PT_TLS. A first DML executable therefore needs a freestanding static link contract and must avoid unsupported dynamic-loader features.
- The DML adapter's mandatory `verify_executable` callback is a userspace path/manifest preflight only. It cannot bind its decision to the exact VFS object or bytes later opened by the kernel. The repository audit did not identify production authenticated trust-grant provisioning or a boot-time trusted package fixture that can admit the DML test executable. Host mocks cannot stand in for that authority.
- The shared PROCESS_SPAWN V2 ABI and kernel path-spawn implementation exist in the branch ancestry, but the adapter cannot prove its complete runtime path until a real executable is installed in a trusted VFS provider and the verifier is connected to that provider's authenticated admission result.

### Safe next implementation boundary

Do not add a test that bypasses executable admission, marks a package trusted from a manifest field, embeds DML code into the kernel image, or substitutes a mock syscall transport in boot. Those would produce a false-positive integration result and weaken the trust boundary.

The next prerequisite is a separately reviewed minimal freestanding userspace executable pipeline: user entry/stack contract, static ELF linker script, build artifact validation against the current ELF loader, trusted installation/admission fixture, and a verifier adapter that consumes the kernel/package manager's authenticated result. Once that exists, the CPL3 test can exercise the existing DML native backend through PROCESS_SPAWN V2, STOP/ACK, WAIT/reap, and resource-baseline checks without changing the kernel ABI.

**Audit conclusion:** the blocker is not missing PROCESS_SPAWN V2 numbers or missing DML host tests. It is the absent trusted userspace executable/build/install path required to execute the existing DML adapter as a real CPL3 program. Phase 3 remains IN PROGRESS / NOT COMPLETE.


## 2026-12-13 — first static CPL3 DML runtime artifact

- Added `user/desktop/dml_user.ld` and `user/desktop/dml_user_smoke_entry.S` to define a freestanding x86-64 ET_EXEC entry/link contract. The entry exits through the existing PROCESS_EXIT syscall; it does not add a syscall or embed userspace code into the kernel.
- Added `tests/dml_cpl3_runtime_smoke.c`, which links the actual DML manager/runtime/native-backend/session-control translation units and exercises DML registry registration, runtime initialization, start/active/stop transitions, and ordered lifecycle event delivery using a deterministic in-process backend.
- Added `scripts/test_dml_user_elf.sh` and `make dml-user-elf-test`. The artifact gate requires a fully resolved static executable, validates ELF64/x86-64 ET_EXEC headers, PT_LOAD bounds and page congruence, executable entry coverage, non-overlapping load ranges, no W+X segment, and rejects PT_INTERP/PT_DYNAMIC/PT_TLS.
- The desktop CI entry point now invokes the artifact gate. This is a real final static link and ELF-loader-contract check, stronger than the earlier relocatable object link.
- Exact source head after these changes: `7cc856ac32f99417d5b51162f3bef64d31800f36`. Workflow runs were not yet visible when this note was written; treat the new artifact gate as pending until exact-head CI logs confirm it passed.
- Explicit limitation: this artifact has not yet been admitted from a trusted package/VFS provider or launched by PROCESS_SPAWN V2 under QEMU. Its mock lifecycle callbacks exercise the DML runtime, not the native process adapter's real IPC STOP/ACK and WAIT/reap path. The trust-provider/install integration remains a hard prerequisite; Phase 3 remains IN PROGRESS / NOT COMPLETE.


## 2026-12-13 — ELF magic validation regression and correction

- Exact-head Build/Boot run `49135557042` for `7001262f06c972393b137dd8ec7b1806e9fc406f` failed in the new DML artifact gate after all four existing DML host tests passed. The failure was isolated to the Python ELF validator comparing the ELF magic against a double-escaped byte literal (`b"\\\\x7fELF"` in the generated script), not to compilation or linking.
- Corrected the validator to compare against Python's actual ELF magic byte escape (`b"\\x7fELF"`) in commit `811dd6a0d18fb93bc99c2fdf8e2963159c6ae88e`.
- The correction is not considered verified until the subsequent exact-head CI run completes successfully. No QEMU boot or real CPL3 DML launch was reached by the failed run; its QEMU and kernel-build steps were skipped by path classification.


## 2026-12-13 — align DML ELF with the real kernel virtual-address contract

- A deeper comparison with `kernel/elf_loader.c` found that the first static ELF layout used `0x400000`, while the kernel requires every loadable segment to start at or above `PROSENJIT_USER_CODE_VA` (`0x0000008000000000`). That earlier artifact could be linked but would be rejected by the real kernel loader. The initial artifact gate had not checked this minimum; the successful CI on `3a6a9ae95bdc7503dc622e2915cbaafe0c180710` therefore verified only its own incomplete structural checks, not kernel-loadability.
- Corrected `user/desktop/dml_user.ld` to place the DML image at `0x0000008000004000`, above the kernel-reserved user stack interval (`0x0000008000002000`–`0x0000008000003000`).
- Tightened `scripts/test_dml_user_elf.sh` to mirror the loader's minimum user VA, stack exclusion, supported PF bits, no-W+X rule, maximum `p_align` (`0x10000000`), page congruence, and `p_align` congruence. It still rejects PT_INTERP/PT_DYNAMIC/PT_TLS and overlapping PT_LOAD ranges.
- Commits: `5ecba3dc10650f7ecdca4f0fd22b64e7370f76e8`, `25949c3d3074adbfb250c13150202476f54ea4fd`, `0f666b92fff37c91d2c18906189be625f08c355d`.
- Exact-head CI for the updated loader-compatible artifact is pending. The earlier `3a6a...` Build/Boot and Security workflows passed, including the DML host/artifact test, but must not be treated as validation of the later address-contract correction. No actual CPL3 launch has been performed; Phase 3 remains IN PROGRESS / NOT COMPLETE.


## 2026-12-13 — high-address ELF relocation correction

- The exact-head Build/Boot run `49135982625` for `8a9ee6ca831d7584edf7ef46173464f36b2d231b` passed the four existing DML host suites but failed the new static ELF link: default x86-64 small-model relocations could not represent the kernel's high user VA (`0x8000004000`), producing `R_X86_64_32` / `R_X86_64_32S relocation truncated` diagnostics.
- Updated the freestanding C and assembly compile commands in `scripts/test_dml_user_elf.sh` to use `-mcmodel=large`, matching the high userspace virtual-address layout. Commit: `9aad5ec8b759521cfd03078871835983e84a87fb`.
- The corrected high-address final ELF link and the kernel-matched structural validator are pending exact-head CI. The failed run did not proceed to kernel build or QEMU; those steps were skipped after the DML artifact gate failed. Phase 3 remains IN PROGRESS / NOT COMPLETE.


## 2026-12-13 — CPL3 entry fallback hardening

- Review of `user/desktop/dml_user_smoke_entry.S` found a privileged `cli; hlt` fallback after the PROCESS_EXIT syscall. If that syscall unexpectedly returned to CPL3, either instruction would fault rather than provide a safe terminal loop.
- Replaced that fallback with the unprivileged `pause; jmp` loop in commit `8862772b6f7c399d10643984f8d349ecc663d074`.
- Added a source-level gate to `scripts/test_dml_user_elf.sh` that rejects `cli` or `hlt` instructions in the CPL3 entry source (commit `8790d1fddf612e3db04048b2d17f76c8671e44df`). Exact-head CI is pending.
- The latest build workflow had progressed through dependency selection, architecture/docs contract validation, and all DML desktop tests successfully; kernel/boot artifact build was still running when the next hardening commits superseded that head. No exact-head build/QEMU pass is claimed.

## Trusted executable admission remains a hard integration dependency

- `pros_dml_native_backend_init()` requires a caller-supplied `verify_executable` callback and rejects startup if it is absent or returns anything other than trusted.
- Repository searches and source inspection did not find a userspace file-open/read syscall or a completed package-signature/manifest trust service that could safely implement that callback. The package/security docs describe package hashes, publisher identity, signatures, revocation, and rollback as planned rather than implemented foundations.
- Therefore the current smoke ELF is a static lifecycle fixture, not an installable DML desktop executable. Do not wire a permissive callback, trust a path/manifest string, or bypass the kernel's process-spawn admission checks to make the demo launch. The next legitimate integration step is a kernel-owned executable-admission contract (or a trusted package service with authenticated kernel handoff) that binds the exact VFS object/content identity to the spawn operation and enforces authorization at the kernel boundary.
- Phase 3 remains IN PROGRESS / NOT COMPLETE; real DML CPL3 launch, cross-session authorization, suspend/resume, and end-to-end service recovery are not yet proven.


## 2026-12-13 — exact-head CI evidence and remaining lifecycle dependencies

- Exact current PR head `b45003f042c6cba341d4dbcab33d39a79cd07950`: Build/Boot workflow run `49136341944` completed **SUCCESS**; Security Architecture run `49136342028` completed **SUCCESS**.
- On that head, the desktop validation step (including DML manager/runtime/native-backend/session-control host tests, relocatable link, static ELF build/validator, and the new CPL3 entry privileged-instruction source guard) completed **SUCCESS**. Kernel and required boot artifacts also built **SUCCESS**.
- The workflow explicitly **SKIPPED** path-conditional QEMU ISO and native BIOS boot steps, plus unrelated CI path gates. Thus this is a compile/artifact/host-test pass, not a QEMU boot or CPL3 launch pass.
- The process syscall ABI currently exposes EXIT, WAIT, SPAWN, SPAWN_CLEANUP_RETRY, TERMINATE and SCHED_YIELD; it has no process SUSPEND/RESUME operations. The DML runtime exposes start/stop only. A real suspend/resume feature therefore requires an explicit kernel scheduler/process state ABI with authorization, ownership, race handling and tests; user-space bookkeeping alone would not suspend a process.
- The current DML lifecycle tests cover generation-tagged session refs, stale/cross-runtime rejection, rollback and callback re-entry/concurrency. They do not establish kernel-level multi-session isolation or process suspension. Those remain open requirements.

## 2026-12-13 — refreshed PR #784 exact-head and dependency audit

- Re-fetched GitHub REST state for PR #784. It remains Draft/Open and unmerged; head branch `phase3/dml-kernel-integration-20261211` is exactly `786d4f6b23e40161b23f712b2edc20f9b73dcb49`. Its base branch `phase2/ipc-receive-copyout-transaction-20261211` currently points to `86836dc0c10d776863ae5a84ff02e088506f0b24`, exactly matching PR #783's head.
- PR #784 exact-head Build/Boot run `49136487501` and Security Architecture run `49136487449` both completed SUCCESS. The Build/Boot job ran the DML desktop validation step successfully, including the native DML host tests, freestanding object/link checks, static CPL3 ELF link/validator, and catalog checks. Kernel and required boot artifacts built successfully.
- The same exact-head Build/Boot job explicitly SKIPPED both ISO QEMU and native BIOS QEMU boot steps. This is not evidence of a QEMU boot or an actual CPL3 DML process launch.
- PR #784 has no submitted independent reviews and remains Draft/Open. PR #783 is also Draft/Open and unmerged; its exact head is `86836dc0c10d776863ae5a84ff02e088506f0b24`, with Build/Boot run `49067604879` and Security Architecture run `49067604859` both SUCCESS. Its head matches the current #784 base branch.
- PR #782 remains Draft/Open and unmerged at exact head `c65753ba5467bba25eb3b87db66f64ef23cb2ab0`; Build/Boot run `48696628698` and Security Architecture run `48696628562` both SUCCESS. Its mandatory verifier callback is a fail-closed adapter gate, not kernel-authoritative cryptographic/package admission.
- Review queries returned no submitted reviews for PRs #782, #783, or #784. No PR was merged or marked ready during this audit.
- The real CPL3 DML launch/STOP/ACK/WAIT/reap and process/handle/channel baseline restoration remain unproven. Trusted executable admission, multi-session kernel isolation, suspend/resume, and service supervision remain open. **Phase 3 remains IN PROGRESS / NOT COMPLETE.**

## 2026-12-13 — kernel executable-admission boundary audit

- The DML userspace verifier callback is only a preflight decision. It receives a path and manifest, but it cannot bind that decision to the exact VFS object or byte snapshot later consumed by the kernel. It must not be treated as authoritative authorization.
- The kernel already has a stronger path-spawn transaction in `process_spawn_path_owned_internal()`: it opens the executable with `PROS_VFS_O_READ | PROS_VFS_O_EXEC`, takes the provider snapshot lock, reads the complete bounded image, validates the ELF in kernel space, obtains provider security metadata, evaluates admission over the exact image bytes, closes the provider snapshot, and only then publishes the child. Providers without the required snapshot/metadata support fail closed.
- `vfs_file_admit()` does not trust a bare metadata bit. A provider's `local_trusted` claim is accepted only when the mount is backed by a registered, non-userspace provider carrying `PROS_VFS_PROVIDER_EXEC_TRUST_AUTHORITY`; the kernel computes the image digest and creates a temporary exact-digest trust hold. The generic admission evaluator independently recomputes SHA-256 and ignores caller-supplied local-trust/signature claims.
- The kernel trust table is kernel-private and volatile. Its header explicitly requires grants to be re-established from an authenticated boot/install source after each boot. The signed admission entry point also explicitly refuses to establish trusted-key provenance from a caller-supplied key. No completed package-manager or authenticated install/boot trust-anchor handoff was found in this branch.
- User FD_OPEN/FD_READ syscall facilities exist, but they do not solve package authenticity or bind the DML callback's path decision to the kernel's later executable snapshot. DML's PROCESS_SPAWN V2 request still supplies a path; the kernel performs the authoritative file snapshot/admission itself.
- Therefore, do not add a second userspace file-verification path, trust a manifest/path string, or bypass the mandatory callback. The remaining design task is a kernel-owned package provenance/trust-grant source (or authenticated installer handoff) that can establish digest grants from a trusted boot/install authority, with revocation and rollback semantics. The existing exact-byte VFS/ELF/admission transaction should remain the sole spawn enforcement point.
- This source audit is not an implementation of package signatures or a completed package trust service. Real DML CPL3 spawn/STOP/ACK/reap and baseline-restoration gates remain open; Phase 3 remains IN PROGRESS / NOT COMPLETE.
## 2026-12-13 — stacked-branch ancestry correction

- A fresh GitHub comparison found that PR #784's head is **7 commits behind** the current #783 base-branch tip `86836dc0c10d776863ae5a84ff02e088506f0b24`. Comparing old base `ed84a255983283b867ce0ffa7687f7327d89e89f` to the current #783 head shows exactly seven Phase 2 commits touching `kernel/ipc.c`, `kernel/kernel.c`, and `scripts/test_timer_irq_assembly.sh`.
- Comparing current #783 head `86836dc0c10d776863ae5a84ff02e088506f0b24` to current DML head `afa15ca90251c2993cf847992b5da9b2a1bbbf6c` reports a diverged history: 54 commits ahead and 7 behind. The PR API's recorded base SHA is still the old `ed84...` snapshot even though the named base branch ref currently points to `86836...`.
- Consequently, the successful #784 exact-head workflows on `afa15ca...` validate the older Phase 2 base snapshot plus DML changes; they do **not** validate the latest #783 IPC commits combined with DML. Earlier statements implying the current #783 head was already in #784 ancestry were incorrect and are superseded by this comparison.
- Before treating #784 as a combined integration candidate, its branch must be synchronized with the current #783 head and the resulting merge/rebase must pass fresh exact-head Build/Boot and Security Architecture workflows. Do not force-update the branch or manually overwrite shared kernel files. Preserve both histories and resolve the three-file base delta through a normal merge/rebase operation.
- PR #783 remains Draft/Open and unreviewed; PR #784 remains Draft/Open and unreviewed. No merge was performed. Phase 3 remains IN PROGRESS / NOT COMPLETE.
## 2026-12-20 — refreshed stacked-PR integration audit

- Re-fetched PR metadata and branch refs. PR #783 is Draft/Open at `86836dc0c10d776863ae5a84ff02e088506f0b24`; PR #784 is Draft/Open at `af26ba1428f48df0bd56fa8963f84bc6dc697317`; PR #782 is Draft/Open at `c65753ba5467bba25eb3b87db66f64ef23cb2ab0`. No PR is merged.
- Exact-head runs currently listed for #784 `af26ba...`: Build/Boot `49141772566` SUCCESS; Security Architecture `49141772620` SUCCESS. For #783 `86836d...`: Build/Boot `49067604879` SUCCESS; Security Architecture `49067604859` SUCCESS. The #784 result is for its own head and old base snapshot, not a combined build on the latest #783 base.
- Git tree comparison against current #783 head confirms the DML branch has not incorporated the latest #783 base. The changed tree includes overlapping paths `kernel/ipc.c`, `kernel/kernel.c`, and `scripts/test_timer_irq_assembly.sh`, alongside independent DML files and shared build/docs files. The IPC implementation is a real source overlap, not merely a metadata discrepancy.
- The PR #783 diff also changes `kernel/include/ipc.h`, `kernel/syscall.c`, and `docs/PROCESS-LIFECYCLE.md`; these are absent from the current #784 tree comparison as new Phase 2 changes. A safe integration requires applying the complete current #783 delta onto the DML line and resolving source-level conflicts, particularly the IPC wake/reservation logic and the timer-script source gate.
- No GitHub API in the connected workflow provides a safe automatic merge/rebase operation for this divergent stacked branch. Do not manufacture a merge tree from file names or overwrite the IPC source. Integration is therefore intentionally held until a real merge/rebase can be performed and exact-head CI rerun.
- PR #784 remains Draft/Open and unreviewed. Phase 3 remains IN PROGRESS / NOT COMPLETE.


## 2026-12-20 — clean DML transplant onto current Phase 2 base

- The original DML branch and the current Phase 2 IPC branch had diverged from merge base `ed84a255983283b867ce0ffa7687f7327d89e89f`. A path-level comparison showed the Phase 2 side changed exactly `kernel/ipc.c`, `kernel/kernel.c`, and `scripts/test_timer_irq_assembly.sh`; the DML side changed 26 paths under the DML/build/test/docs scope. The changed-path intersection was empty.
- Created `phase3/dml-kernel-integration-synced-20261220` directly from the current Phase 2 head `86836dc0c10d776863ae5a84ff02e088506f0b24`, then applied the 26 DML-side file blobs as one ordinary child commit. This produces a linear history: one commit ahead and zero behind the current Phase 2 base.
- Verified that the resulting tree preserves the exact Phase 2 blob identities for `kernel/ipc.c`, `kernel/kernel.c`, and `scripts/test_timer_irq_assembly.sh`. No Phase 2 kernel or timer-gate file was replaced by the DML transplant.
- The resulting integration commit is `b9611aced8d3494552a9176d69ad0b3f4bd37cec`; Draft PR #796 targets the current Phase 2 IPC branch. The older divergent PR #784 remains open/draft and is not the synchronized integration candidate.
- The native DML backend now closes distinct endpoint handles returned by a malformed `IPC_CREATE` pair, avoids double-closing aliased handles, and retains the slot/runtime cleanup handle when closing an endpoint fails so `native_stop()` can retry. Regression cases cover a missing receive endpoint, aliased endpoints, and close-failure retry.
- Exact-head CI for PR #796 must be read against the final PR head before claiming validation. Earlier PR #784 workflow results do not validate this transplanted tree. No actual QEMU-launched DML CPL3 process/STOP/ACK/WAIT/reap/resource-baseline cycle is claimed.
- Phase 3 remains **IN PROGRESS / NOT COMPLETE**. Authenticated executable trust-grant provisioning, real CPL3 launch/teardown, kernel multi-session isolation, suspend/resume, and service supervision remain open gates.


## 2026-12-20 — shutdown send-status hardening

- The DML session-control helper previously treated any non-error return from IPC_SEND as successful ACK delivery. The native backend had the same assumption for STOP delivery. Both syscalls are status-returning operations; only PROSENJIT_SYSCALL_OK (zero) is a confirmed success.
- Updated both paths to reject unexpected positive return values and retain retryable state: session control keeps shutdown_complete with ack_sent == 0, while the native backend keeps stop_sent == 0 and retains the process slot.
- Added host regression tests that inject a positive byte-count-like return from IPC_SEND, verify the operation is not marked delivered, then retry and confirm successful ACK/STOP without losing the live process/session.
- These tests are part of scripts/test_desktop_manager.sh and run through make desktop-unit-test. The changes are covered by the current PR head's queued Build/Boot and Security Architecture workflows; wait for exact-head completion before claiming a pass.
- The previous successful exact-head run for 28e7b8d74b9c9921acc946f5a9cabf3c53f7582c passed the DML unit tests and kernel build, but its ISO QEMU and native BIOS QEMU steps were SKIPPED because this DML-only file set did not select boot testing. It is not evidence of a DML process boot/launch.
- The DML ELF smoke target still produces and validates a static CPL3 ELF artifact only. It does not place that artifact into the boot filesystem or launch it from the kernel. Real CPL3 DML launch, STOP/ACK, WAIT/reap and resource-baseline restoration remain unproven.
- Phase 3 remains IN PROGRESS / NOT COMPLETE.

## 2026-12-21 — independent DML hardening audit (in progress)

- Found and corrected a CPL3 stack-budget violation in `dml_native_backend.c`: the native spawn adapter reserved the shared ABI's full 9-KiB request maximum as an automatic local buffer even though the current initial userspace stack is one 4-KiB page. The adapter now reserves only the bounded v2 header plus two maximum package-path strings (1,088 bytes), checks serialization bounds before issuing IPC_CREATE, and has compile-time assertions for both the shared ABI limit and a 2-KiB per-frame budget.
- Found and corrected a second stack-budget violation in the CPL3 smoke program: its manager and runtime registries were automatic locals whose combined size exceeded the initial stack. They now reside in zero-initialized process-lifetime BSS storage.
- Added `-Wframe-larger-than=2048` to both freestanding DML compilation paths so future large automatic frames fail the warnings-as-errors build.
- Hardened ELF loading against tiny files requesting enormous BSS or sparse PT_LOAD virtual spans. The complete page-rounded image span is now capped at 32 MiB, with a kernel self-test for an oversized request. The static DML ELF validator applies the same span limit and rejects shared load pages with conflicting permissions.
- Canonicalized fixed-width manifest strings: bytes after each NUL terminator must be zero, and unused dependency slots must be empty. The manager and native backend enforce this independently; host regressions cover hidden suffix data.
- Restricted opt-in force termination to a bounded graceful-shutdown timeout. Unexpected PROCESS_WAIT errors now retain the process/handle owner slot and return an error without force-killing the child; a regression injects EBADF after ACK.
- Added native-backend ownership-state validation and regressions for corrupted reserved/state fields, plus request-layout checks for the bounded serialized spawn blob.
- Audited status-returning syscalls: HANDLE_CLOSE, PROCESS_SPAWN_CLEANUP_RETRY, PROCESS_TERMINATE, IPC_SEND, and SCHED_YIELD now require their documented success status rather than treating arbitrary positive values as success. PROCESS_WAIT and IPC_TRY_RECEIVE retain their distinct EAGAIN/byte-count contracts. Positive-status fault injection verifies that close/cleanup/terminate ownership is retained.
- Added compile-time size assertions for the 16-byte STOP/ACK wire message and session-control retry state.
- Hardened manager/runtime boundaries to revalidate public registry entries, manifest structure, reserved bytes, lifecycle state and selected-index bounds before lookup or session operations. Native backend independently validates dependency identifier syntax, self-dependencies, duplicates and canonical fixed-width storage.
- Native backend slot validation now also checks monotonic runtime-handle bounds, unique active PIDs/capability handles, canonical desktop IDs, and impossible FREE/RESERVED/ACTIVE state combinations.
- Backend initialization now requires clean zero-initialized storage, refuses to overwrite dirty storage, and rejects reinitialization while any child/cleanup token/endpoint remains owned. Slot reservation occurs before invoking the verifier callback so callback re-entry cannot reset or race the adapter.
- Removed duplicate STOP/ACK wire constants and message layout from the native backend; both sides now consume the shared session-control ABI definition. Compile-time assertions pin the message and retry-state sizes.
- Bounded desktop-catalog ID lookup, snapshot the runtime's requested desktop ID before lifecycle callbacks, and strengthened empty-manager/unused-registry validation so a zero count cannot hide dirty storage.
- ELF hardening now also rejects a program-header table that overlaps the ELF header or is misaligned, clears caller result metadata before attempting a load, and mirrors those checks in the static DML artifact validator.
- Address-space owned mapping now reports distinct invalid-physical, alias, metadata-allocation, page-table, invalid-space, invalid-VA and invalid-permission failures. ELF load errors preserve those distinctions; self-tests assert alias rejection, non-user-page rejection, invalid argument rejection, and transactional metadata-allocation failure.
- Root cause of the observed QEMU `-1009` PT_LOAD mapping failure found: `segment_page_flags()` returned `int`, and both ELF page-selection loops stored the result in `int`, although x86 NX is bit 63. Narrowing discarded NX; writable data pages consequently reached the mapper without NX and were rejected by its W^X validation. The helper and both callers now use `uint64_t` with an explicit `UINT64_MAX` no-segment sentinel; regression tests assert executable, read-only/NX, writable/NX and out-of-range results.
- ELF load result structures are cleared before validation, so rejected loads cannot leave stale success metadata. Program-header tables must be aligned and begin after the ELF header; both kernel self-tests and the static DML artifact validator cover this.
- Native backend now cleans up an unexpected IPC_CREATE RDX endpoint even when the syscall reports failure, retaining it for retry if close fails. A fault-injection test covers this contract violation.
- Catalog lookup rejects unterminated/unsafe identifiers. Runtime start snapshots the requested desktop ID before dependency resolution and callbacks; tests cover bounded unterminated IDs.
- Verifier callback re-entry is blocked by reserving the native backend slot before invoking caller code. Tests attempt to reinitialize the backend from the verifier and confirm fail-closed behavior.
- The first post-NX QEMU run advanced past DML ELF admission/mapping but exposed a scheduler-fixture issue: the terminate-probe child was still on the run queue and could execute before the CPL3 parent explicitly terminated it. Added process-scoped run-queue removal that leaves the child READY but unscheduled; the CPL3 parent can then terminate it through the public ABI. The boot harness asserts exactly one queued child thread was held.
- Corrected native-backend negative-test isolation: after deliberately corrupting a FREE slot or package-root padding to prove reinitialization fails closed, each test restores the exact field before subsequent independent initialization cases. Retryable malformed-ACK tests now finish cleanup before backend reuse.
- The QEMU V2 spawn harness also exposed a contract mismatch: its child fixture receives real control handles and the parent waits for STOP/ACK, while the DML smoke entry previously ignored RDI/RSI and exited immediately. The smoke entry now accepts the two handles, runs the real session-control helper when both are present, and exits only after STOP/ACK; kernel-only VFS smoke launches with no handles still run the mock lifecycle test and exit with status zero. The public V2 child preserves the existing ABI test's required exit status 38 after ACK. The native convenience poll cooperatively yields on empty receive.
- The scheduler fixture keeps the terminate-probe child READY but removes its queued thread until the parent terminates it. The new process-scoped queue-removal helper preserves READY state and is checked by the boot harness.
- These edits have been committed to the PR branch, but **have not yet been validated by the requested post-hardening CI run**. Do not treat host tests, static ELF validation, or source inspection as a pass until exact-head workflows complete.
- This is an independent hardening checkpoint, not completion of Phase 3. Real native-backend CPL3 STOP/ACK, authenticated production trust-grant provisioning, multi-session isolation, suspend/resume, bounded service supervision, exact-head QEMU execution/reap/resource-baseline proof, and independent review remain open gates.


### 2026-12-21 — independent DML hardening and exact-head QEMU checkpoint

- Independently audited DML manager/catalog validation, runtime lifecycle/event/session-reference state, native backend ownership and syscall return contracts, session-control protocol, static CPL3 ELF validation, ELF loader permissions/rollback, and address-space page ownership/unmap behavior.
- Exact tested PR #796 head: `367bd70dcb41c9163c76219031bd8cfed03bba8b`.
- Build/Boot workflow run `50737376674`: SUCCESS. DML desktop scripts/unit tests, timer IRQ invariants, kernel build, ISO QEMU boot, and required CPL3 markers passed. Native BIOS QEMU was skipped by the workflow's selected-path policy; no native BIOS pass is claimed.
- Security Architecture workflow run `50737376786`: SUCCESS.
- QEMU confirmed the CPL3 IPC/EVENT test, public PROCESS_SPAWN V2 STOP/ACK exchange, PROCESS_WAIT/REAP path, and DML smoke child execution. The kernel reap worker observed child exit status zero and verified the child was absent from the process registry, object refcount was zero, address-space root was released, thread was DEAD/unowned, and kernel stack was released before cleaning up the VFS fixture.
- The QEMU harness intentionally ends in its approved idle/halt continuation, so the runner reports QEMU timeout status 124 after all required milestones; the workflow validates those markers and succeeds.
- Remaining Phase 3 gates: the real CPL3 DML application has not yet invoked the native DML backend itself as the parent-side session orchestrator (native backend remains mock-transport tested); authenticated production package trust-grant provisioning, multi-session isolation, suspend/resume, bounded service supervision, and independent review remain open. This checkpoint does not claim Phase 3 production completion or authorize merge.

### 2026-12-21 — Native-backend QEMU failure and scheduler handoff follow-up

- Exact tested predecessor 65b3545b9f9ee8bb2c3f5271288940bf116f47c5: Security Architecture run 50863706100 passed; Build/Boot run 50863706111 failed the QEMU ISO milestone.
- QEMU serial output proved the embedded DML smoke ELF was admitted and staged through VFS PROCESS_SPAWN V2, but the bootstrap callback observed the queued DML child had not yet reached ZOMBIE/DEAD before the reaper handoff. QEMU timed out with exit status 124.
- Root cause indicated by the trace: this smoke path has CPL3 timer preemption disabled, while the DML child was queued READY. The harness asserted child exit without explicitly scheduling the queued child.
- Commit 13e5ae67016f2a99e32e44a3847d6710a86bac97 adds a bounded explicit scheduler handoff loop before that assertion, allowing queued work to run and return to the bootstrap continuation.
- This correction is NOT yet QEMU-verified. No Actions workflow run was returned for commit 13e5ae6 at the time of this update. Do not claim the native backend CPL3 transaction passes until exact-head QEMU serial evidence confirms STOP/ACK, child exit, WAIT/reap, endpoint close, and resource cleanup.
- Phase 3 remains incomplete. Native BIOS boot, authenticated production trust-grant provisioning, multi-session isolation, safe suspend/resume, bounded service supervision, and independent review remain open gates.


### 2026-12-21 — Exact-head QEMU scheduler-handoff failure (b6fbe50)

- Exact-head Build/Boot run 50865219523 completed with failure; Security Architecture run 50865219805 completed successfully.
- Host DML tests, architecture/documentation contracts, timer IRQ checks, exFAT formatter verification, and kernel/boot artifact build passed.
- QEMU ISO serial output confirms the embedded DML smoke ELF was admitted/staged through VFS PROCESS_SPAWN V2 and the existing CPL3 IPC/EVENT plus PROCESS_SPAWN validation and PROCESS_TERMINATE/PROCESS_WAIT/REAP tests passed.
- The required milestone `bootstrap process threads retired; clean scheduler handoff ready` was absent. QEMU was terminated by timeout (124); native BIOS QEMU step was skipped as a consequence.
- The new bounded scheduler handoff in `user_mode_test_complete()` did not establish the required continuation. The captured tail contains no successful DML native-backend STOP/ACK marker and no completed bootstrap-thread retirement marker. Do not claim the native DML backend transaction or cleanup passed.
- Next diagnostic task: trace the DML smoke child's CPL3 syscall path and scheduling/yield behavior from `IPC_CREATE` onward, then inspect the bootstrap/reaper continuation ordering. Do not merely increase the retry bound or relax the required milestone.
- PR #796 remains Draft/Open and unmerged; Phase 3 remains incomplete. Native BIOS boot, production trust provisioning, multi-session isolation, suspend/resume, bounded service supervision, and independent review remain open.


### 2026-12-21 — Native backend ownership-table hardening

- [x] Hardened `backend_valid()` to reject duplicate nonzero PROCESS_SPAWN cleanup tokens across active slots. A duplicated token would alias a kernel rollback capability and could cause one slot to retry or release another slot's cleanup ownership.
- [x] Added a regression case that constructs two otherwise distinct active slot records sharing one cleanup token, verifies public backend validation fails closed before further syscall activity, restores the deliberately corrupted slot, and confirms the original cleanup owner can still stop and release its resources.
- [ ] Exact-head CI must compile and run the new regression. No test pass is claimed until the run for the commit containing both source and test changes completes.
- [ ] The earlier QEMU bootstrap/scheduler milestone failure remains unresolved; this local ownership invariant does not claim to fix the DML CPL3 integration hang.

**Status:** Hardening increment committed; Phase 3 remains incomplete and PR #796 must remain Draft/Open pending exact-head CI and architecture gates.


## 2026-12-24 — real CPL3 native DML backend integration verified

- The current `tests/dml_cpl3_runtime_smoke.c` is not mock-only: when launched as the parent with no control handles, it initializes `pros_dml_native_backend` with its default `native_int80` transport, wires the backend into `pros_dml_runtime`, starts the `smoke` manifest, and verifies an active native backend slot/session.
- The parent-side backend creates an IPC control pair, issues PROCESS_SPAWN V2 for the same VFS-backed ELF, sends STOP, validates the child's ACK and nonce, waits for child exit, and closes both endpoint capabilities. It then verifies the backend active count is zero and the runtime reports no active session before returning success.
- The nested child receives the two V2 control handles in its initial arguments, runs the real session-control poll helper, sends ACK after STOP, and exits with fixture status 38. This is a deterministic trusted VFS fixture, not production package trust provisioning.
- The kernel-level reap worker waits for the DML parent process to exit with status zero and checks that its process registry entry is gone, object refcount is zero, address-space root is released, thread is DEAD/unowned, and kernel stack is released before VFS fixture cleanup.
- A prior QEMU failure was caused by a stale CI assertion expecting the old “CPL3 timer preemption remains disabled” text. The kernel now emits the accurate kernel-mode timer handoff milestone; both ISO and native BIOS CI assertions were updated to match that message. No runtime milestone was weakened.
- Exact PR #796 head: `60368be3e12bb5b33626a98fbb6f7fe0af58ecc7`.
- Build/Boot run `51516553490`: SUCCESS. DML desktop tests, architecture/docs contract, timer/IRQ checks, kernel build, ProsenjitFS diagnostics, exFAT, ISO QEMU, and native BIOS QEMU all passed.
- Security Architecture run `51516553493`: SUCCESS.

### Remaining Phase 3 production gates

1. Replace the smoke fixture's test-only verifier callback with authenticated production package trust-grant provisioning bound to the exact executable object/snapshot; manifest/path preflight alone is not a trust anchor.
2. Add negative real-CPL3/QEMU cases for trust denial, missing session-control feature, unauthorized/forged handles, malformed ACK, child crash, STOP timeout, and retryable endpoint cleanup.
3. Add explicit before/after kernel process, handle, and IPC-channel count assertions for the nested native-backend transaction; current evidence proves the adapter slot is cleared and the parent process is fully reaped, but does not yet report a complete global resource-count baseline.
4. Implement kernel-enforced multi-session isolation and concurrent session ownership only after the process/IPC/SMP synchronization contract is reviewed and tested.
5. Define suspend/resume only after a reviewed native process/scheduler contract exists; until then it remains unsupported and must fail closed.
6. Add bounded service-crash supervision/restart policy and failure/retry tests; the current runtime handles ordered start/stop and rollback, not production supervision.
7. Complete independent review and dependency-stack merge gates. PR #796 remains Draft/Open; this successful exact-head validation does not authorize merge or mark Phase 3 production-complete.

**Updated status: real CPL3 native-backend integration and exact-head boot validation PASS; Phase 3 production completion remains IN PROGRESS.**


### 2026-12-24 — kernel resource-baseline instrumentation audit

- [x] Inspected the exact Phase 3 head's process, object/handle, IPC, and thread ownership implementations before adding counters.
- [x] Confirmed `kernel/thread.c` already exposes read-only runnable/blocked/dead population counters and a test-only allocated kernel-stack-slot count. These are thread/scheduler metrics, not process/handle/channel totals.
- [x] Confirmed `kernel/process.c` maintains a private process registry and per-process handle tables, but `kernel/include/process.h` exposes no read-only process-registry or aggregate native-handle snapshot API.
- [x] Confirmed `kernel/ipc.c` owns a fixed 16-slot static channel registry. `pros_ipc_channel.count` is queued-message count, not the number of allocated channels; it must not be misused as a channel-leak metric.
- [x] Confirmed native handle tables are per-process (`struct pros_handle_table`) and contain generation-tagged entries. A global sum cannot safely be inferred from the DML adapter's local active-slot count.
- [ ] Add a kernel-private, test-only resource snapshot interface that reports process registry population, allocated IPC-owned channel slots, and aggregate live native handle entries under their respective ownership/interrupt-safety rules. Do not expose raw pointers, handle values, or a production userspace syscall for this test instrumentation.
- [ ] Capture a baseline immediately before the nested DML native-backend start/stop transaction and compare after parent/child reap and endpoint closure. Assert equality and emit explicit serial markers in both ISO and native BIOS QEMU.
- [ ] Include failure-path baselines (spawn rejection, malformed ACK, child exit failure, STOP timeout, close retry) only where the kernel fixture can deterministically inject the fault without weakening the production admission path.

**Audit result:** resource-count verification is not currently implemented. Existing thread counters and adapter slot counts are insufficient substitutes. The next implementation must add narrowly scoped kernel test instrumentation first; no resource-baseline pass is claimed.


### 2026-12-24 — resource snapshot synchronization safety gate

- [x] Followed the process-registry and IPC-owned-slot mutation paths rather than assuming local interrupt masking provides SMP exclusion.
- [x] Confirmed the process registry uses `process_irq_save()`, a local-CPU `cli` critical section with a non-atomic per-CPU-style depth variable; it is explicitly documented in source as UP-only. It does not serialize registry traversal/mutation across CPUs.
- [x] Confirmed IPC-owned channel-slot allocation and finalizer release also use local `cli` only; the 16-slot registry has no registry-wide SMP spinlock. Per-channel locking and the object/handle subsystem's global atomic lock do not protect this separate slot registry.
- [x] Therefore, adding a supposedly global process/handle/channel snapshot now would either race on SMP or falsely label a single-CPU observation as globally safe. No such counter API or misleading baseline assertion has been added.
- [ ] Before global resource-baseline instrumentation, establish and test SMP-safe synchronization for the process registry/lifecycle and IPC-owned-slot registry, with a documented lock order relative to the object/handle lock and channel locks. Preserve callback/finalizer dispatch outside locks where required.
- [ ] Then implement a read-only kernel-test snapshot that counts registered processes, live native handle entries, and allocated owned-channel slots while holding the appropriate synchronization; never expose raw pointers, handle values, or a userspace syscall.
- [ ] Capture/compare the snapshot around nested DML start/STOP/ACK/reap/endpoint-close in ISO and native BIOS QEMU, plus deterministic failure paths.

**Safety decision:** the resource-baseline gate remains OPEN. Current process-registry and IPC-slot ownership are UP-only, so the instrumentation is blocked on the relevant SMP synchronization contract; do not work around this by merely disabling local interrupts or by reusing unrelated thread/adapter counters.


### 2026-12-24 — deeper process/IPC lock-contract review

- [x] Confirmed the kernel already has `kernel/include/spinlock.h`: an IRQ-save atomic spinlock with inter-CPU exclusion, but its documented lock-order contract currently covers only the allocator stack (`heap -> paging -> PMM`). It does not define process-registry, object/handle, IPC-slot, or channel lock ordering.
- [x] Confirmed `process_lookup()` traverses `process_list` without synchronization and returns a raw process pointer without acquiring a lifetime reference. A registry spinlock alone would not make that pointer safe after the lock is released.
- [x] Confirmed `process_unregister()` currently holds the process-local IRQ critical section across validation and teardown operations including handle-table checks, thread-reap checks, paging switch, security-monitor cleanup, guest-table frees, and object-owner release. Blindly replacing that section with a spinlock would create long lock hold times and potential lock-order/re-entrancy deadlocks.
- [x] Confirmed IPC slot allocation currently holds local interrupts disabled while it initializes the channel, installs an object finalizer, grants a process handle, and releases object references. Replacing this with a spinlock around the entire path would nest the IPC-slot lock with object/handle and channel synchronization without a defined global order.
- [ ] Required design before code changes: introduce process lifetime pin/get-put semantics (or equivalent stable registry references), make lookup acquire a reference while under a registry lock, and make unregister transition to a teardown state before unlink/reclamation. Revalidate teardown eligibility after dropping registry lock; do not free process storage while references remain.
- [ ] Define and document a global lock order across process registry, IPC-owned-slot registry, object/handle lock, per-channel lock, scheduler/thread registry, paging, and heap. Keep finalizer/provider callbacks and potentially blocking work outside registry/slot locks.
- [ ] Convert IPC slot allocation/finalization to short IRQ-save spinlock critical sections around only slot reservation/publication/release; do not hold the slot lock across channel initialization, object APIs, or process handle operations. Use an explicit RESERVED/ACTIVE/RELEASING state if rollback needs to preserve ownership.
- [ ] Add SMP stress tests for concurrent process lookup/register/unregister and IPC channel create/close/finalizer races, plus forced teardown/retry cases, before claiming registry SMP safety.

**Implementation decision:** no lock conversion was made in this pass. The existing spinlock primitive is not enough to make raw process pointers lifetime-safe, and the current unregister/factory critical sections perform nested subsystem work. A piecemeal lock substitution would risk deadlock or use-after-free; complete the lifetime and lock-order contract first.


### 2026-12-24 — exact-head process-reference and call-site audit

- [x] Re-read `kernel/process.c`, `kernel/include/process.h`, `kernel/object.c`, `kernel/syscall.c`, and `kernel/kernel.c` at the current PR head.
- [x] Confirmed `struct pros_process` embeds `struct pros_object`, and the object subsystem already has a global atomic lock plus `object_retain()`/`object_release()`. The current object implementation accepts generic-subtype process objects, so a strong process lifetime pin may be built on this reference count rather than inventing an unrelated counter.
- [x] Important constraint: `process_unregister()` currently requires the process object refcount to equal exactly one before owner release. Any new lookup pin must be dropped before unregister can complete; the unregister path must prevent new pins before it checks for the final owner reference.
- [x] Exact-head non-test lookup use includes the `PROSENJIT_SYS_HANDLE_TRANSFER` syscall in `kernel/syscall.c`, where a target process is looked up and then used for handle transfer. A lookup pin must cover the entire transfer operation and be released on every return path.
- [x] Exact-head kernel self-test call sites also retain raw lookup pointers for CPL3 spawn/reap checks, child termination checks, PID-reuse tests, native spawn rollback tests, and process-manager invariants. These are single-CPU boot tests today, but must be converted or explicitly remain under a test-only UP contract if they run after AP bring-up.
- [ ] Add a registry-level synchronization primitive and `process_lookup_retain(pid)` that acquires the registry lock, validates the published/live state, acquires an object reference before releasing the registry lock, and returns a pinned process pointer. Add a matching `process_put()` with strict ownership documentation.
- [ ] Keep a legacy raw lookup only for provably boot-serialized/test-only callers, or convert all callers; do not silently change the lifetime contract of the existing `process_lookup()` API.
- [ ] Convert HANDLE_TRANSFER to a single cleanup path that releases the target pin after copy/move success or failure. Audit parent-child pointers and current-process/thread references separately; a lookup pin does not automatically make those other references safe.
- [ ] Make unregister atomically transition the process to a non-pinnable teardown state under registry synchronization, then release the registry lock before potentially blocking/destructive subsystem work. Revalidate owner-only refcount and all teardown invariants at the commit boundary; restore a retryable published/zombie state on pre-commit failure.
- [ ] Add tests for lookup-vs-unregister races, refcount overflow/rejection, transfer-vs-target-reap, parent-child reference retention, and failure/retry at every teardown stage. Only after these pass may process registry resource snapshots be called SMP-safe.

**Design note:** existing `object_retain()` is a promising lifetime-reference primitive, but it is not by itself a process registry lock or a complete process lifetime contract. The process object is also referenced through `parent`, `current_process`, thread records, and kernel-owned slot storage; each relationship needs an explicit ownership rule before AP concurrency is enabled.


### 2026-12-24 — process critical-section expansion audit

A deeper source pass found a second SMP blocker beyond raw lookup lifetime:

- `process_spawn_internal()` takes `process_irq_save()` before process admission and keeps local interrupts disabled through process initialization, root-mount retain, security admission, guest namespace inheritance, IPC handle acquisition, ELF image mapping, thread initialization/frame construction, scheduler enqueue, registry publication, and rollback. These operations can enter paging/PMM/heap, VFS or security code and other subsystem locks. Replacing the IRQ guard with a process spinlock around this entire body would create long lock holds and lock-order/deadlock risk; it is not a safe mechanical conversion.
- `process_spawn()` currently relies on that broad UP exclusion to make READY preparation, enqueue, and process registry publication appear atomic. SMP conversion must instead use an explicit unpublished/preparing state, stable ownership of the parent and child descriptors, narrowly scoped registry publication, and a scheduler admission protocol that prevents a thread from running before its process publication is committed. Rollback must reverse the scheduler admission and resource transaction without holding the process registry lock.
- `process_unregister()` also holds local IRQ exclusion while calling `thread_reap_process()`, switching address spaces, clearing security telemetry, freeing guest namespace tables, releasing the process object, and returning an owned slot. These actions require separate prepare/commit phases. The process must first become non-pinnable / teardown-owned under a short registry lock; expensive cleanup runs outside that lock; final unlink/free is committed only after revalidation.
- `process_spawn_abort()` similarly holds local IRQ exclusion while terminating/reaping threads and releasing address-space, mount, handle, and object resources. Its retryable quarantine semantics must be preserved when the teardown is split.
- `process_unregister()` checks `refcount == 1` before destructive teardown, which is the right safety intent, but with future process pins the check must be synchronized with the transition that prevents new pins. A plain load or an object reference acquired after an unlocked list traversal is insufficient.

**Required implementation sequence (do not collapse into one lock conversion):**
1. Define process descriptor ownership for creator, registry, parent-child, current process, each attached thread, and temporary operation references. Specify which reference owns the storage for stack/static descriptors versus heap descriptors.
2. Add a process registry spinlock used only for list membership, PID allocation/publication, and pin acquisition/rejection. Never call object finalizers, VFS, paging, heap, security providers, scheduler blocking/reap, or callbacks while holding it.
3. Introduce a lifecycle state/flag transition under the registry lock: PREPARING -> PUBLISHED -> TEARDOWN_PENDING -> UNPUBLISHED/DEAD. A lookup pin is accepted only in PUBLISHED (and only for explicitly allowed zombie operations); teardown atomically closes pin admission before it waits for or rejects outstanding operation references.
4. Split spawn into preparation outside registry lock, scheduler queue reservation/publication with a documented scheduler lock order, and a short registry commit. A queued thread must not become runnable until the process publication commit is guaranteed; if scheduler and registry cannot commit atomically, use a scheduler-visible dormant/prepared state.
5. Split abort/unregister into preflight, teardown ownership claim, unlocked cleanup, and final commit/retry. Do not free a descriptor or return its owned slot while any operation, parent, current, or thread reference remains.
6. Add multi-vCPU QEMU stress tests for concurrent lookup/register/unregister, spawn-vs-parent-exit, transfer-vs-target-reap, scheduler publication-vs-abort, and retry after injected failures. Until then the process manager remains UP-only.

No code-level lock conversion was attempted in this pass: the broad critical sections are architectural and need a transactional lifecycle redesign, not a blind replacement of `cli` with a spinlock.


### 2026-12-24 — parent/child and wait/reap ownership audit

- [x] Confirmed `process_has_children(parent)` scans the published process list and blocks parent exit/unregister while any registered child still stores `child->parent == parent`, including DEAD children awaiting final reap. This is an implicit registry-backed lifetime rule, not an explicit parent reference count.
- [x] Confirmed `process_wait_internal()` claims a zombie with `teardown_busy` under UP IRQ exclusion, releases interrupts for fallible Windows/Linux provider closes, then reacquires exclusion and revalidates parent identity, child registry identity, parent pointer, zombie state, and teardown ownership before final reap. This is a useful transactional pattern to preserve.
- [ ] For SMP, the wait claim, lookup pin, and parent-child relation must be coordinated under the same registry/lifecycle synchronization. Otherwise a concurrent parent teardown, child PID reuse, or second reaper can invalidate a pointer during the provider-close window. A boolean `teardown_busy` is only safe if all claim/read/write operations are serialized and the descriptor itself remains pinned.
- [ ] Decide whether parent-child ownership becomes an explicit strong process reference (acquired before child publication and released only after child unlink) or remains a registry relationship protected by a parent teardown state plus registry lock. Do not mix the two models or double-count ownership.
- [ ] `process_current()` currently returns one global `current_process` pointer. This must become per-CPU scheduler-owned state before SMP; each CPU's active thread/process relationship must remain pinned across context switches and interrupt/syscall entry/exit. A registry lookup pin does not cover this implicit scheduler reference.
- [ ] Process exit/terminate paths use UP IRQ exclusion and teardown reservations. Convert their state transitions together with wait/reap and scheduler ownership; do not independently change one path and leave the others with incompatible lifetime semantics.

**Ownership conclusion:** current code has several safety rules that must be preserved (parent blocked by registered children; zombie reaper claim; thread/process association; current-process scheduler ownership). The SMP design must formalize these rules as references/state transitions and tests, rather than replacing them with one generic refcount.


### 2026-12-24 — IPC owned-channel slot publication and finalizer audit

- [x] Re-read `kernel/ipc.c`, `kernel/object.c`, `kernel/include/spinlock.h`, `kernel/include/ipc.h`, and `kernel/include/process.h` at the exact current head.
- [x] Confirmed the object/handle subsystem uses a global atomic `object_handle_lock` (local IRQs disabled plus inter-CPU atomic exclusion), and deliberately dispatches object finalizers only after releasing that lock. The IPC finalizer therefore must not be invoked while an IPC slot lock is held if it needs to reacquire that lock.
- [x] Confirmed the 16 static IPC channel slots have only a single `used` byte. Allocation and finalization protect it with local `cli`, which does not exclude another CPU. The allocation path currently keeps interrupts disabled across `ipc_channel_init()`, `object_set_finalizer()`, `process_grant_handle()`, `object_release()`, and sometimes `process_close_handle()`.
- [x] Found a publication-order requirement: `process_grant_handle()` inserts the handle into the owner's handle table before returning. If another thread in the same process can run concurrently, the handle can become observable before the slot's lifecycle is committed. A slot lock alone cannot fix this; the handle table needs a reservation/commit mechanism or a caller-visible serialization guarantee that is itself SMP-safe.
- [ ] Replace `used` with explicit slot states: FREE, RESERVED, INITIALIZING, PUBLISHING, ACTIVE, RELEASING. State changes occur only under a dedicated IRQ-save `pros_spinlock`; no object, process, scheduler, channel, or callback API is called while holding it.
- [ ] Allocation protocol: reserve FREE -> RESERVED under the slot lock; unlock; initialize channel and attach finalizer; perform fallible object/handle setup outside the slot lock; make the handle atomically visible only after the slot is ACTIVE (requires handle-table reservation/commit or process-level publication barrier); then return the handle. On each failure, release object refs outside the slot lock and return the slot to FREE only after finalizer completion or confirmed no finalizer was installed.
- [ ] Finalizer protocol: validate object identity/type outside or before a short locked state transition; under slot lock require RELEASING/last-reference ownership and mark the slot RELEASING; unlock; clear channel payload/waiter metadata only after proving no waiter/operation can still reference it; reacquire slot lock and set FREE. Never call `object_release()`, `process_close_handle()`, or a callback under the slot lock.
- [ ] Add an ABA/lifetime test: concurrent create/close on all 16 slots, finalizer delayed between detach and slot-free, create racing with finalizer, forced object-init/finalizer-registration/grant failures, and handle publication racing a second process thread. Assert no slot double allocation, no early reuse, no leaked object refs, and no stale handle to a reused slot.
- [ ] Audit whether channel waiters hold object refs until they leave the wait queue. The current finalizer comment assumes waiter references are included in the final object refcount; this must be proved at every waiter enqueue/dequeue/cancel/timeout path, not accepted from the comment alone.

**Lock-order boundary:** object code already has a global atomic lock and releases it before finalizer dispatch. The IPC slot lock must be leaf metadata protection only; never nest it around object/handle operations. A complete global lock-order table is still required for process registry, scheduler/thread registry, IPC slot metadata, object/handle table, per-channel lock, paging, and heap. Current allocator order `heap -> paging -> PMM` remains unchanged.


### 2026-12-24 — IPC waiter-reference and finalizer-dispatch proof

A follow-up traced waiter ownership beyond comments and found both a positive invariant and a remaining callback-context hazard:

- [x] Waiter registration in `ipc_channel_wait_timeout()` calls `object_retain(&channel->object)` before blocking/queue insertion. If blocking fails, it drops that reference; normal wake, timeout completion, and revoked-channel drain remove the waiter link and drop its reference. The duplicate-link validator exists specifically to prevent releasing the same wait pin twice. This supports the claim that every registered IPC waiter owns one channel object reference, subject to keeping all removal paths paired.
- [x] Channel destruction uses a deferred finalizer event and dispatches it after releasing the channel lock. The dedicated finalizer probe checks that a callback can re-enter the channel lock, which is the intended callback rule.
- [ ] However, several waiter-removal paths call ordinary `object_release(&channel->object)` while still holding the channel lock (wake-one, revoked drain, timeout removal). `object_release()` dispatches a detached finalizer immediately after releasing the object lock, not after the caller's channel lock is released. If the released waiter reference becomes the final reference (for example, racing a last owner/handle close), a callback that re-enters the channel lock can deadlock. The current owned-slot finalizer does not take the channel lock, but the generic IPC finalizer contract and the existing re-entrant probe make this a real API-level concern.
- [ ] Introduce a generic deferred-release event API (or an IPC-specific release-under-channel-lock helper) so waiter reference decrement happens under object lock but finalizer dispatch occurs only after channel unlock. Preserve all failure semantics and ensure detached events are dispatched exactly once. Audit every `object_release()` call made while channel lock is held, including wake, timeout, revoke, and test helpers.
- [ ] Add a deterministic regression where the channel's final object reference is the waiter pin, the waiter is removed while channel lock is held, and its finalizer attempts to reacquire the channel lock. The test must complete without deadlock and assert one finalizer invocation, zero waiters, and no leaked references.

This does not invalidate the existing waiter pin itself; it identifies that reference-release *callback dispatch context* is not consistently deferred across the channel lock boundary.


### 2026-12-24 — Deferred IPC waiter release implementation (code added; CI pending)

This section supersedes the earlier unchecked deferred-release implementation item and the earlier statement that owned-slot metadata was protected only by local interrupt masking.

- [x] Added `object_release_deferred(object, event)`: it decrements the reference and detaches a last-reference finalizer under `object_handle_lock`, but leaves callback dispatch to the caller. Existing `object_release()` now delegates to it and immediately dispatches for callers that hold no enclosing subsystem lock.
- [x] Changed IPC wake-one (send, receive commit/cancel, explicit wake), waiter cancellation, timeout removal, wait-registration rollback, and revoked waiter draining to detach finalizer events while holding the channel lock and dispatch only after `ipc_unlock()`.
- [x] Revoked draining accumulates up to the bounded IPC waiter capacity of events and dispatches them after unlocking. Destroy dispatches already-detached waiter events on both success and retryable owner-release failure paths.
- [x] Added a deterministic boot self-test: a final reference is released while the channel lock is held; the finalizer deliberately re-enters the channel lock. The test asserts no callback before unlock and exactly one successful callback after unlock.
- [x] Added an SMP atomic slot-metadata lock for the 16 owned-channel slots. Slot reservation and release now use the lock; initialization, object finalizer registration, handle grant/close and object release run outside it. The finalizer leaves the slot marked used while clearing channel state, then publishes FREE under the slot lock, preventing premature reuse during reset.
- [x] Added explicit tracking for whether finalizer registration succeeded so factory rollback releases a slot directly only when no finalizer owns that responsibility.
- [ ] Exact-head Build/Boot and Security Architecture CI must pass; inspect boot output for the new IPC finalizer regression. A previous-head CI result is not sufficient.
- [ ] Run/extend SMP stress for concurrent slot creation/close, finalizer-vs-allocation, handle publication-vs-close, and waiter wake/cancel/timeout/revoke races. The new slot lock protects slot metadata only; it does not solve the still-open process handle-table publication/lifetime contract.
- [ ] Audit all remaining object release call sites in IPC and prove that any call made while an enclosing subsystem lock is held uses deferred dispatch. Current host/self-test cleanup releases outside channel lock; factory reference drops also run outside the channel lock.

**Current limitation:** the waiter-finalizer callback-context issue is now addressed in the changed IPC paths, but the full SMP IPC/process lifetime protocol is not complete. The object lock and channel lock are individually SMP-atomic; global lock ordering, per-process handle-table synchronization, process pinning, and cross-CPU waiter/thread lifetime still need independent tests and integration.


### 2026-12-24 — Process registry, native handle-table and syscall transfer boundary audit

- [x] Re-read `kernel/process.c`, `kernel/include/process.h`, `kernel/object.c`, `kernel/include/object.h`, and `kernel/syscall.c` at exact head `d53712d0f64bb4cc1361ef24f2b683f023fa8c83`.
- [x] Corrected subsystem distinction: native handle-table/refcount operations are serialized by `object_handle_lock` (atomic inter-CPU exclusion); process registry operations are not. `process_irq_save()` only disables local interrupts and increments a global UP-only depth counter; it is not an SMP lock.
- [x] Confirmed `process_lookup(pid)` traverses the global `process_list` and returns an unretained raw pointer. `process_register()` and `process_unregister()` mutate the same list under local IRQ disable only. Process descriptor owned-slot allocation/release and exec-stage slots are also documented/implemented as UP-only.
- [x] Confirmed `process_unregister()` checks `process->object.refcount == 1` and then unlinks and owner-releases the descriptor while still inside the broad local-IRQ critical section. This is not a valid cross-CPU pin-admission protocol: another CPU can race lookup/retain against the check/unlink unless both are serialized by a shared registry lifecycle lock.
- [x] Confirmed `process_grant_handle()`, close/acquire and transfer helpers wrap operations in `process_irq_save()`, but handle-table serialization itself comes from the object lock. These helpers still dereference the process pointer before/around handle-table locking and do not independently pin the process descriptor.
- [x] Confirmed `PROSENJIT_SYS_HANDLE_TRANSFER` obtains `target = process_lookup(target_pid)`, then checks source handle/security and later uses the raw target in `process_transfer_handle_copy/move()`. There is no retained target-process reference spanning lookup through transfer.
- [x] Confirmed `current_process` is one global pointer; `process_set_current()` and `process_current()` are not per-CPU. Do not attempt to solve only target lookup while this scheduler/current-process ownership contract remains UP-only.
- [ ] Introduce one process-registry/lifecycle IRQ-save spinlock for list membership, PID reservation/publication, pin-admission state, and descriptor unlink. Do not hold it while invoking scheduler, paging, heap, VFS, security callbacks, thread reap, or finalizers.
- [ ] Add `process_lookup_retain(pid)` / `process_put()` with atomic retain under the registry lock, accepting only PUBLISHED processes (and explicitly specified zombie operations). Convert target HANDLE_TRANSFER to acquire the pin before policy/authorization work and release it on every exit path.
- [ ] Keep existing raw `process_lookup()` temporarily UP-only or convert all call sites to explicit pins/borrow scopes before enabling AP execution. A partial conversion must not be represented as SMP-safe.
- [ ] Make unregister two-phase: under registry lock transition PUBLISHED -> TEARDOWN_PENDING and close new-pin admission; outside the lock perform preflight and resource teardown; under lock verify owner-only reference, unlink and transition to DEAD; dispatch/release after unlocking. Failure must restore a documented retryable state without reopening pins after irreversible cleanup.
- [ ] Convert parent-child ownership and wait/terminate reservations to the same lifecycle lock; otherwise parent pointer lifetime remains unsafe even after PID lookup is pinned.
- [ ] Move `current_process` to per-CPU scheduler-owned state and pin the active process for the current thread through context switch, syscall, interrupt, exception and NMI transitions. This requires scheduler integration; do not add a global process ref around only syscalls.
- [ ] Add deterministic race tests: retained lookup vs unregister; lookup rejected after teardown claim; HANDLE_TRANSFER vs target reap; concurrent PID reuse; parent exit vs child publication; AP current-process isolation; reference overflow and failed pin rollback. Run under multi-vCPU QEMU.

**Lock order proposal to review before implementation:** process registry lock -> object reference lock only for short pin/unpin metadata operations. Never acquire process registry lock while holding object lock. Never hold either lock while calling scheduler, paging, heap, VFS or security callbacks. Handle transfer may need a separate two-process operation protocol; global object lock currently serializes handle-table entries but is not a substitute for process lifetime pins.


### 2026-12-24 — CI failure diagnosis and regression-policy correction

- [x] Inspected failed Build/Boot run [51519875061](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51519875061) at head `d53712d0f64bb4cc1361ef24f2b683f023fa8c83`. Checkout, documentation validation, CI path mapping, QEMU timeout policy, desktop/DML tests, and Security Control Center service tests passed. The job failed in the combined timer/IRQ/wait invariant step before kernel build and QEMU stages; these later stages were skipped, not passed.
- [x] Isolated the stale assertion in `scripts/test_timer_wait_worker.sh`: it required `object_release(&channel->object)` inside `ipc_timeout_waiter()`, although the implementation correctly changed this to `object_release_deferred()` and dispatches after `ipc_unlock()`.
- [x] Updated the test to require deferred release and verify source order: detach reference -> unlock channel -> dispatch finalizer. This preserves the lock-boundary safety property rather than weakening/removing the assertion.
- [ ] Re-run the timer/wait scripts and exact-head full Build/Boot CI; do not mark fixed until the new run passes.
- [ ] Exact head `d53712d` Security Architecture passed; this does not compensate for the failed Build/Boot workflow.

**Failure classification:** stale test expectation, not a compiler/runtime failure. Kernel build, filesystem diagnostics and QEMU boots were skipped because the invariant gate failed first. No claim of boot validation is made for this head.

### Dependency and process-lifetime re-audit — 2026-12-24

- Rechecked PR #796 at exact head `5e92e9425b9da8edce18cab1fabd158fd4f71662`: Build/Boot run [51531536988](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51531536988) and Security Architecture run [51531536968](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51531536968) both completed successfully. Build/Boot includes kernel build, ProsenjitFS diagnostics, exFAT formatter, ISO QEMU, and native BIOS QEMU.
- Rechecked review threads and dependency PRs. PR #796 has no unresolved review threads, but #781 (IPC channel object lifetime), #783 (CPL3 receive copyout transaction), #782 (older DML trust-gate implementation), and #796 are all still Draft/Open and unmerged. Do not merge #796 independently of its base/dependency chain. PR #782 must be explicitly superseded/reconciled with #796 before either trust-gate path is merged.
- Reconfirmed the current process-lifetime blockers in the Phase 3 branch: `process_lookup()` traverses the registry and returns an unpinned raw pointer; `process_unregister()` checks `object.refcount` and performs thread reaping/unlink under local IRQ exclusion; `process_wait_internal()` holds `teardown_busy` across an unlocked provider-close interval without SMP registry synchronization; `process_current()` and `thread_current()` return global singleton pointers. The thread registry, run queue, and stack-slot allocator are also explicitly single-CPU today.
- `SYS_HANDLE_TRANSFER` obtains a target through raw `process_lookup()` and then passes that pointer to the transfer operation. This is not a safe target lifetime pin across SMP teardown.
- Do not add a superficial lookup-then-`object_retain()` sequence: it leaves a lookup-to-retain race. A correct protocol must atomically gate lookup admission against teardown, coordinate process-object HANDLE retention/revocation, preserve existing references until released, protect parent-child ownership, and migrate all raw-pointer consumers. Teardown must remain retryable if references or provider cleanup are outstanding.
- No process registry/lifetime code was changed in this audit because a partial lock/pin implementation would create a false SMP-safety guarantee. Next implementation boundary is a reviewed lifecycle state machine and registry admission protocol, followed by conversion of target-process transfer and all other raw lookup consumers, then race-focused host/QEMU tests. Per-CPU current process/thread state and scheduler/run-queue synchronization remain separate mandatory SMP prerequisites.
- PR #796 remains Draft/Open and unmerged. Exact-head CI success proves the current build/boot and security checks, not production trust provisioning, complete resource-baseline assertions, negative real-CPL3 fault injection, multi-session isolation, service-crash supervision, or SMP process/thread lifetime safety.


### DML resource-baseline mismatch root-cause correction — 2026-12-24

- Exact-head QEMU for diagnostic commit `22d75a68177c9c4fbe29c8c96892d44c0fbf6026` reported: registered processes 1/1, owned PID slots 0/0, native handles 1/0, IPC channels 0/0.
- Traced the single expected native-handle delta to the bootstrap ABI smoke fixture: `user_test_handle` is intentionally supplied to `user_test_entry` in RDI. The assembly test duplicates it, closes the duplicate, then closes the original at stage 5 before starting its DML spawn/STOP/ACK test. The reap worker's earlier snapshot is deliberately captured before that bootstrap capability is closed.
- The previous global equality assertion therefore compared two different fixture phases and falsely classified this expected close as a DML handle leak. It did not demonstrate a leaked or prematurely closed DML endpoint.
- Corrected the post-session check at exact head `cf09f587eeba8a9741ab6f846bb8be56adbce831`: require the exact bootstrap IPC capability to be stale, require the baseline to contain at least one native handle, and require the final global handle count to equal baseline minus exactly one. Registered-process, owned-PID-slot, and owned-IPC-channel counts must still match exactly.
- This is a test-accounting correction with an explicit capability-state assertion; it does not disable the resource check or excuse any DML-owned resource delta. Exact-head Build/Boot and Security Architecture CI are required before marking the correction validated.

### 2026-12-24 — production executable-trust provisioning audit

- Re-read the exact-head trust path across `kernel/process.c`, `kernel/vfs.c`, `kernel/security_admission.c`, `kernel/security_signature.c`, `kernel/security_provider.c`, `kernel/prosenjitfs.c`, `kernel/vfs_provider.c`, and the DML native adapter.
- The enforcement chain is structurally sound at the spawn boundary: VFS opens with read+execute authorization, takes a provider snapshot, reads and validates the exact bytes, obtains provider-local policy metadata, computes a SHA-256-bound admission record, closes/releases the snapshot, and `process_spawn_internal()` recomputes the image digest before applying ALLOW/BLOCK/QUARANTINE. The child is not published before admission and ELF setup complete.
- The trust table in `security_admission.c` is a bounded volatile kernel table (64 digest entries) with transient reference counts and permanent grants. Its API is kernel-internal and not a syscall. It is not persistent authenticated package state and has no package identity, signer identity, version, revocation epoch, or boot/install provenance attached to a grant.
- Actual grant call-site audit found only the immutable kernel-embedded CPL3 regression fixture in `kernel/kernel.c` and the driver-bundle selftest helper in `kernel/driver_bundle.c`; both derive a digest from test bytes, grant it for the test, then revoke it. These are test-only grants, not package provisioning.
- `kernel/prosenjitfs.c` explicitly states that ProsenjitFS has no authenticated executable-trust database. Its file metadata currently does not provide production local-trust grants. The generic VFS path correctly rejects a bare provider `local_trusted` bit unless a registered kernel provider carries `PROS_VFS_PROVIDER_EXEC_TRUST_AUTHORITY`; userspace providers cannot hold that authority.
- The Ed25519 verifier exists, but `pros_file_admission_evaluate_signed()` deliberately discards signature-valid/present flags because a trusted-key provenance service is not implemented. A mathematically valid signature under a caller-supplied key is therefore not a trust anchor. No embedded signer-key allowlist or authenticated package manifest verifier was found in this trust path.
- Consequently, the DML userspace verifier callback cannot be promoted to production authority, and no new permanent digest grants were added. Doing so from a manifest field, path, mutable filesystem metadata, or caller-supplied public key would turn an unauthenticated assertion into executable authorization.

**Required production design before implementation:** introduce a kernel-owned trust-anchor source established by a verified boot/install policy; authenticate a bounded package manifest that binds signer/key identity, package ID/version, executable digest, and policy/revocation epoch; verify the manifest/signature in kernel code; then issue a scoped digest grant only for the exact snapshot admitted by VFS. Define atomic revoke/update behavior and persistence/recovery semantics. Until that source and contract exist, unknown packages must remain QUARANTINE and DML launch must fail closed. This is an architecture prerequisite, not a completed implementation.

**Audit status:** exact-snapshot enforcement path exists; production authenticated trust provisioning is confirmed absent. Phase 3 remains IN PROGRESS / NOT COMPLETE.



## 2026-12-24 — exact-head CI refresh and boot trust-anchor boundary

- Exact PR #796 head: `fcc9035fd21e1402abf68820c5eee5a1c2ccd38d`.
- Build/Boot run [51541294914](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51541294914) and Security Architecture run [51541294966](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51541294966) both completed successfully on this exact head.
- The Build/Boot job executed the kernel build, ISO QEMU boot and native BIOS QEMU boot steps. Its logs contain three successful occurrences each of `DML nested process/handle/IPC resource baseline restored` and `DML CPL3 session runtime completed with exit status zero`; the CPL3 child wait/reap path returned zero and the resource-baseline assertion passed. The configured QEMU timeout occurs after the expected completion markers and the workflow boot steps completed successfully.
- The previous resource-baseline gate is therefore closed for this exact head; it is no longer an outstanding Phase 3 gate. This does not close the separate negative-CPL3 fault-injection matrix.

### Production trust-anchor audit conclusion

- The current native boot path is BIOS stage-1/stage-2. The boot documentation explicitly identifies Secure Boot, signed-kernel verification, measured boot and rollback protection as future milestones. The UEFI loader is also planned, not implemented.
- The versioned boot handoff and current BIOS/Multiboot2 boot adapters validate structure and memory ownership; they do not authenticate the loader, kernel, initramfs or package signer. A boot module descriptor is not a signature or provenance statement.
- The security model likewise places secure/verified boot in a later milestone. No kernel-owned immutable root-key provisioning or authenticated trust database was found in the current boot path.
- Consequently, production executable-trust grants cannot safely be enabled yet. A caller-supplied public key, mutable package metadata, a module type, or the DML userspace preflight callback must never be promoted to a trust anchor. Keep production grants unavailable and unknown executable digests fail-closed until a verified boot/install root and authenticated package-manifest pipeline exist.
- Required prerequisite chain: (1) define a platform-root trust source and its threat model (firmware Secure Boot/UEFI key enrollment or an explicitly provisioned immutable OS root); (2) authenticate the loader/kernel and establish a kernel-visible verified-boot state; (3) define a signed package manifest binding signer identity, package ID/version, exact executable digest and policy/revocation epoch; (4) verify that manifest in kernel-owned code against the established root; (5) bind a scoped grant to the exact VFS snapshot/object and make revoke/update/recovery atomic; (6) add negative tests for unknown key, invalid signature, stale epoch, digest/object substitution, revoked signer and malformed manifest.
- No fake key, development private key, caller-controlled root, or implicit “Secure Boot enabled” assumption is introduced by this audit.

**Updated status at `fcc9035fd21e1402abf68820c5eee5a1c2ccd38d`: combined exact-head Build/Boot + Security Architecture PASS; real CPL3 DML parent/child STOP/ACK/wait/reap and global resource-baseline restoration PASS in the QEMU boot job. Production authenticated package trust and the remaining negative-CPL3, multi-session/SMP, supervision and dependency-stack gates remain IN PROGRESS. PR #796 remains Draft/Open and unmerged.**


### 2026-12-24 — DML exact-head QEMU failure: verifier preflight feature ordering

- Exact-head Build/Boot run `51591586087` failed at ISO QEMU; Security Architecture run `51591586131` passed.
- Host DML unit tests, static CPL3 ELF validation, kernel build, filesystem diagnostics and exFAT formatter passed. QEMU reached the embedded DML smoke process through VFS `PROCESS_SPAWN V2`.
- The DML reap worker observed the outer smoke process as ZOMBIE with exit status `7`; it correctly rejected the session because the required bootstrap-thread-retirement milestone was never reached.
- Root cause: the CPL3 smoke's first negative native-backend case expected the rejecting executable verifier to return `PROS_DML_EUNTRUSTED`, but the test manifest still had `required_features == 0`. The native backend correctly checks the mandatory session-control feature before invoking the verifier, so it returned `PROS_DML_EFEATURE` and the smoke program exited at case 7. This was a test-fixture ordering bug, not a failed kernel wait/reap operation.
- [x] Set `PROS_DML_FEATURE_SESSION_CONTROL_V1` before the rejecting-verifier case so execution reaches the verifier.
- [x] Added an explicit verifier-call counter assertion requiring exactly one verifier invocation and zero CPL3 syscalls for the rejected package.
- [ ] Exact-head Build/Boot and Security Architecture must be rerun on the fix commits. No pass is claimed for the new head until those runs and the QEMU completion/resource-baseline markers are observed.
- [ ] Preserve the full native backend transaction acceptance: real CPL3 `IPC_CREATE -> PROCESS_SPAWN V2 -> STOP/ACK -> PROCESS_WAIT -> HANDLE_CLOSE`, child exit, nested resource baseline restoration, parent cleanup and bootstrap thread retirement. Do not relax the missing milestone or merely extend the timeout.


### 2026-12-24 — Exact-head DML verifier-preflight correction validated

- Exact source head before this evidence entry: `10956807f378f6c143cb4b2bdf437b4cdd546a1a`.
- Build/Boot run [51594032531](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51594032531): **PASS**. The workflow completed the desktop/DML host suite, static CPL3 ELF validation, kernel and boot-artifact build, ProsenjitFS diagnostics, exFAT formatter, ISO QEMU and Native BIOS QEMU steps.
- Security Architecture run [51594032525](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51594032525): **PASS**.
- QEMU logs contain three successful `DML CPL3 session runtime completed with exit status zero` markers and three `DML nested process/handle/IPC resource baseline restored` markers. The reap worker reports `wait rc=0`, child state ZOMBIE before final reap, and exit status zero. The bootstrap-thread-retirement marker is present for the DML lifecycle path.
- No `ERROR DML` marker was emitted. Both ISO and native BIOS boot steps completed successfully; the configured timeout is accepted only after the required serial milestones are observed.
- This closes the verifier-preflight test-fixture failure and validates the current real CPL3 native-backend STOP/ACK/WAIT/reap path on both boot paths. It does **not** close production authenticated package trust, negative real-CPL3 child-crash/timeout/malformed-ACK coverage, multi-session isolation, suspend/resume, bounded crash supervision/restart, or Phase 2 dependency integration.


### 2026-12-24 — DML unexpected child-exit reporting

- [x] Audited the native backend's initial nonblocking PROCESS_WAIT in `native_stop()`. It previously treated a child that had already exited before STOP/ACK as a successful graceful stop, which could hide a service crash or independent process exit.
- [x] Added `PROS_DML_ECHILD_EXITED`: an unacknowledged child exit is reaped and its control handles are closed, but the native backend retains a retryable owner slot and reports failure rather than emitting a successful stop.
- [x] Added host regressions for both direct backend cleanup retry and runtime lifecycle behavior: the first stop reports `ECHILD_EXITED` and transitions the session to FAILED; the second stop releases the empty backend slot and reaches STOPPED.
- [ ] This detects an early exit when stop is attempted; it is not continuous monitoring or automatic restart. Bounded active-session crash polling/restart remains a separate supervision feature and must not be claimed as implemented.


### 2026-12-24 — Isolated concurrent DML session group validated

- [x] Added `dml_session_group.h/.c`: a bounded four-slot group clones the immutable desktop catalog into an independent manager/runtime per session. Session handles are monotonic, stale handles are rejected after slot reuse, and each session retains its own lifecycle/event queue.
- [x] Multiple roots can run the same desktop ID at the same time. The group shares one native backend, whose runtime handles keep each child process and its IPC endpoints distinct. Start/stop operations are serialized by a nonblocking group gate; active processes coexist concurrently.
- [x] Host regression starts two sessions for the same desktop, verifies distinct handles and separate manager state, stops one while the other remains RUNNING, then stops the second and verifies resource counts return to zero. A subsequent slot reuse invalidates the old session token.
- [x] CPL3 smoke now starts two real child processes concurrently through PROCESS_SPAWN V2, checks backend/group active counts reach two, stops one and verifies the other remains RUNNING, then independently STOP/ACK/WAIT/reaps the second. It drains each session's independent lifecycle events.
- [x] Build workflow now requires the serial marker `DML concurrent session isolation and independent STOP/ACK passed` in both ISO and native BIOS QEMU logs; a missing marker fails the boot test.
- [x] Exact source head `a92aa7d0d2f536876f6d59a76a1826929bea55ac` passed Build/Boot run [51597772355](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51597772355) and Security Architecture run [51597772353](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51597772353). The marker-enforced head `e7b81ae5bf4038ec38fcc3ef8163f17020a44895` also passed Build/Boot [51598473241](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51598473241) and Security Architecture [51598473239](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51598473239). QEMU logs show three CPL3 DML completions, three nested resource-baseline restorations, three concurrent-session acceptance markers, and no `ERROR DML`.
- **Boundary:** this establishes DML-layer isolation through separate runtime/manager state and per-process kernel address spaces/handle tables. It does not add a kernel session-ID ACL or allow arbitrary cross-process handle transfer; kernel process/handle isolation remains the enforcement boundary and must be audited with Process Management.
- [ ] Still open: trusted release-key provisioning for package signatures; cooperative/OS-backed suspend-resume; continuous active-session crash monitoring and bounded restart policy (early child exit is now surfaced as `PROS_DML_ECHILD_EXITED` and cleanup retry is tested, but there is no active poll/restart loop); negative real-CPL3 child-crash-before-ACK and bounded STOP-timeout/cleanup-retry cases; full dependency-chain integration.


### 2026-12-24 — Real CPL3 malformed-ACK retry and duplicate-fixture isolation validated

- [x] Added a real CPL3 child path that receives STOP through blocking `IPC_RECEIVE`, sends a malformed ACK first, then sends a valid ACK with the same nonce. The native backend must reject the malformed response, retain the child PID and both endpoint handles, return a failed stop state, then accept the queued valid ACK on retry and finish PROCESS_WAIT + HANDLE_CLOSE.
- [x] Corrected the child fixture to block atomically on `IPC_RECEIVE` rather than exhausting a nonblocking poll budget before its parent could send STOP. Added the shared DML ABI alias for the existing kernel `PROSENJIT_SYS_IPC_RECEIVE` syscall number; no syscall number or kernel ABI changed.
- [x] Removed a duplicate bootstrap-assembly session group. The dedicated embedded DML native-backend CPL3 smoke remains the authoritative real V2 control-channel path; it already covers concurrent sessions and the malformed-ACK retry. The ordinary CPL3 IPC/EVENT bootstrap tests remain enabled.
- [x] Exact source head `059e5dde1d965317aabb56c119265386fce940f4`: Build/Boot run [51612493666](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51612493666) **PASS**; Security Architecture run [51612490285](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51612490285) **PASS**. Both ISO QEMU and Native BIOS QEMU steps completed successfully.
- [x] Both QEMU serial logs contain `CPL3 user-mode IPC/EVENT syscall test passed`, `DML CPL3 session runtime completed with exit status zero`, `DML concurrent session isolation and independent STOP/ACK passed`, and `DML nested process/handle/IPC resource baseline restored`. The QEMU guest is intentionally left running after acceptance; exit status 124 is the configured timeout after the required milestones, not a guest-clean-shutdown claim.
- **Remaining negative runtime cases:** child crash before ACK and bounded STOP timeout/cleanup retry still need real CPL3/QEMU coverage. Malformed ACK retry is now closed for this exact head.
- **Boundary:** this does not provision a production trust anchor, add suspend/resume, continuous crash monitoring/restart, kernel session-ID ACLs, SMP-safe process/IPC lifetime, or complete the #781 → #783 → #796 dependency integration. PR #796 remains Draft/Open/unmerged.

**Current exact-head status at `059e5dde1d965317aabb56c119265386fce940f4`: DML host tests, Security Architecture, kernel/boot build, filesystem/exFAT checks, ISO QEMU and Native BIOS QEMU PASS. The malformed-ACK retry gate and concurrent-session/resource-baseline gates are closed. Remaining gates are listed above; Phase 3 is not complete.**


### 2026-12-24 — bounded STOP polling now detects child exit; exact-head integration revalidated

- [x] Hardened `native_stop()`: when `IPC_TRY_RECEIVE` returns EAGAIN during the bounded STOP/ACK window, the backend now also performs a nonblocking `PROCESS_WAIT`. An independently exited child is reaped and reported as `PROS_DML_ECHILD_EXITED`; the owner slot remains retryable until the final cleanup call.
- [x] Added a host regression for a child that exits during the ACK receive-poll window. It verifies the first call reports `ECHILD_EXITED`, retains the backend slot with PID cleared and both control handles closed, and the cleanup retry releases the slot.
- [x] The real CPL3 fixture remains the previously validated malformed-ACK-then-valid-ACK retry path. Experimental silent-crash and long-delay fixtures did not meet the QEMU acceptance marker and were removed; no real CPL3 child-crash-before-ACK or STOP-timeout pass is claimed.
- [x] Exact source head `3f05f6252aff85687452f8b8bdf975341819da7f`: Build/Boot run [51623395150](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51623395150) **PASS**; Security Architecture run [51623395173](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51623395173) **PASS**.
- [x] The Build/Boot job completed the DML host tests, static CPL3 ELF validation, kernel/boot-artifact build, ProsenjitFS diagnostics, exFAT formatter, ISO QEMU and Native BIOS QEMU. Both QEMU logs contain `CPL3 user-mode IPC/EVENT syscall test passed`, `DML CPL3 session runtime completed with exit status zero`, `DML concurrent session isolation and independent STOP/ACK passed`, and `DML nested process/handle/IPC resource baseline restored`.
- **Remaining negative runtime gates:** real CPL3 silent child-crash-before-ACK and bounded STOP-timeout/cleanup-retry tests remain open. Host coverage for child exit during the receive-poll window does not replace those real CPL3 tests.
- **Remaining production gates:** authenticated package trust provisioning, active-session crash monitoring/restart, suspend/resume, kernel-enforced cross-session capability policy, SMP process/thread/IPC lifetime safety, and the #781 → #783 → #796 dependency integration remain open. PR #796 remains Draft/Open/unmerged.

**Status at exact head `3f05f6252aff85687452f8b8bdf975341819da7f`: Build/Boot + Security Architecture PASS; real CPL3 concurrent-session STOP/ACK/wait/reap and resource-baseline restoration PASS. Phase 3 remains IN PROGRESS / NOT COMPLETE.**


### 2026-12-24 — verified CPL3 fixture restored after timeout experiment

- [x] Reverted the experimental long-delay CPL3 fixture and test-only poll-budget override to the previously verified malformed-ACK-then-valid-ACK sequence. The experiment exceeded the configured QEMU acceptance window before producing the DML marker; it is not counted as a pass.
- [x] Kept the production `native_stop()` hardening and host regression: after IPC receive EAGAIN during STOP polling, `PROCESS_WAIT` is polled as well; a child exit is reported as `ECHILD_EXITED`, the backend owner slot remains retryable, and cleanup retry releases it.
- [x] Exact source head `46e69afec8d0137535613cd36c9047b85ff538a5`: Build/Boot run [51625342095](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51625342095) **PASS**; Security Architecture run [51625342010](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51625342010) **PASS**.
- [x] Exact-head Build/Boot completed DML host tests, static CPL3 ELF validation, kernel/boot artifact build, ProsenjitFS diagnostics, exFAT formatter, ISO QEMU, and Native BIOS QEMU. Both QEMU modes emitted `CPL3 user-mode IPC/EVENT syscall test passed`, `DML CPL3 session runtime completed with exit status zero`, `DML concurrent session isolation and independent STOP/ACK passed`, and `DML nested process/handle/IPC resource baseline restored`.
- **Still open:** real CPL3 silent child-crash-before-ACK and real CPL3 bounded STOP-timeout/cleanup-retry acceptance. The host child-exit regression does not replace these real CPL3 cases.
- **Still open:** authenticated package trust provisioning, active-session crash monitoring/restart, suspend/resume, kernel-enforced cross-session capability policy, SMP process/thread/IPC lifetime safety, and dependency integration #781 → #783 → #796. PR #796 remains Draft/Open/unmerged.

**Status at exact head `46e69afec8d0137535613cd36c9047b85ff538a5`: Build/Boot + Security Architecture PASS; malformed-ACK retry, concurrent CPL3 session isolation, STOP/ACK, wait/reap, and resource-baseline restoration PASS. Phase 3 remains IN PROGRESS / NOT COMPLETE.**


### 2026-12-24 — real CPL3 child-exit-before-valid-ACK regression

- [x] Added a second real CPL3 native-backend session scenario. The child blocks in kernel IPC_RECEIVE, receives STOP, sends a deliberately malformed ACK, and exits with status 38 without sending a valid ACK.
- [x] The parent verifies the first stop attempt rejects the malformed response with EBACKEND; the next stop attempt detects/reaps the already-exited child and returns ECHILD_EXITED while retaining the retryable owner slot; the final cleanup retry releases that slot.
- [x] A separate concurrent session still covers malformed ACK followed by a valid ACK, then PROCESS_WAIT and endpoint close. Both sessions are checked for independent state/events and final process/handle/IPC resource-baseline restoration.
- [x] Exact source head `c133b1a6d709339640ec1903cf6e841abd062fd7`: Build/Boot run [51627831050](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51627831050) **PASS**; Security Architecture run [51627831126](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51627831126) **PASS**.
- [x] Inspected the exact Build/Boot job steps and serial logs: kernel build, ISO QEMU and Native BIOS QEMU steps all completed successfully. Both boot modes emitted the DML completion, independent STOP/ACK, and nested resource-baseline-restored markers. The kernel emits these markers only after the CPL3 DML session-group scenario and resource-baseline assertions return successfully.
- [ ] Scope clarification: this is a real CPL3 child-exit-before-valid-ACK regression, not a CPU exception/page-fault injection. The child exits through its process-exit syscall with nonzero status 38 after sending a malformed ACK. A true fault-induced process crash and bounded STOP-timeout/cleanup-retry remain separate gates.
- **Still open:** authenticated package trust provisioning, active-session crash monitoring/restart, suspend/resume, kernel-enforced cross-session capability policy, SMP process/thread/IPC lifetime safety, and dependency integration #781 → #783 → #796. PR #796 remains Draft/Open/unmerged.

**Status at exact head `c133b1a6d709339640ec1903cf6e841abd062fd7`: Build/Boot + Security Architecture PASS; real CPL3 exit-before-valid-ACK detection/reap/cleanup-retry, concurrent-session isolation, malformed-ACK retry, and resource-baseline restoration PASS in ISO QEMU and Native BIOS QEMU. Phase 3 remains IN PROGRESS / NOT COMPLETE.**


### 2026-12-24 — bounded CPL3 STOP-timeout experiment rejected

- [x] Added a third real CPL3 child that deliberately withheld ACK and yielded while the parent exercised bounded STOP polling and supervisor termination.
- [ ] The exact-head Build/Boot workflow did **not** pass: host tests, static CPL3 ELF validation, kernel build, filesystem diagnostics, and exFAT formatter passed, but ISO QEMU reached its 30-second acceptance timeout before the DML completion marker. Native BIOS QEMU was skipped as a dependent step. The timeout test is therefore **not accepted**.
- [x] Reverted the unverified third-session fixture to the previously passing two-session CPL3 test in commit `4f9f838f985d7261826d96d0bf0426be660660b6`. The three-session timeout experiment is not part of the current source head.
- [x] Host-side bounded timeout/force-stop behavior remains covered in `tests/desktop_native_backend_test.c`, including EAGAIN polling, explicit PROCESS_TERMINATE, rejection of unexpected WAIT errors, and retained ownership after unconfirmed termination. This host coverage does not substitute for the missing real CPL3 timeout test.
- **Next:** re-run exact-head Build/Boot and Security Architecture after the revert; then investigate the CPL3 scheduling/IPC interaction in an isolated fixture before attempting timeout coverage again.

**Status at source head `4f9f838f985d7261826d96d0bf0426be660660b6`: timeout experiment reverted; exact-head workflows pending. Phase 3 remains IN PROGRESS / NOT COMPLETE.**


### 2026-12-25 — real CPL3 bounded STOP-timeout / termination / cleanup-retry PASS

- [x] Added a sequential isolated timeout scenario after the existing two-session concurrent isolation test. The third CPL3 child receives STOP but withholds ACK and blocks on a second IPC receive, remaining alive but non-runnable while the parent exhausts the bounded native STOP receive/poll budget (32 cooperative yields).
- [x] First stop returns `PROS_DML_EBACKEND`, marks the session FAILED, and retains the native owner slot. The supervisor terminates the still-owned child through the CPL3 `PROCESS_TERMINATE` syscall. The next stop detects/reaps the child and returns `PROS_DML_ECHILD_EXITED` while retaining the retryable slot; the final stop retry releases the slot and reaches STOPPED.
- [x] The test verifies the complete event sequence and active-session/backend counts. The first group runtime slot is reused, so its monotonic event sequence continues at 9–16 after the prior eight events; the test now asserts that correctly.
- [x] Exact source/test head `f84aa9a775395f2f4599c9b2be4daeb82259a4e2`: Build/Boot run [51647201940](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51647201940) **PASS**; Security Architecture run [51647201978](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51647201978) **PASS**.
- [x] Inspected exact Build/Boot job steps and serial logs. Kernel build, ProsenjitFS diagnostics, exFAT formatter, ISO QEMU and Native BIOS QEMU all passed. Both QEMU logs contain `DML CPL3 session runtime completed with exit status zero`, `DML concurrent session isolation and independent STOP/ACK passed`, and `DML nested process/handle/IPC resource baseline restored`. The completion marker is emitted only after the timeout/reap/cleanup assertions and the full session test return successfully.
- [x] The QEMU harness reports exit status 124 after its expected observation window; this is the configured timeout behavior, not a failed boot. Required milestones were present and the Build/Boot workflow completed successfully.
- **Still open:** a CPU exception/page-fault-injected CPL3 child crash before ACK. Current exception dispatch halts on unhandled user CPU exceptions; process-local fault termination must be implemented and tested before claiming this gate.
- **Still open:** authenticated production package trust provisioning, active-session crash monitoring/restart, suspend/resume fail-closed behavior, kernel-enforced cross-session capability policy, SMP process/thread/IPC lifetime safety, and dependency integration #781 → #783 → #796. PR #796 remains Draft/Open/unmerged.

**Status at exact source/test head `f84aa9a775395f2f4599c9b2be4daeb82259a4e2`: Build/Boot + Security Architecture PASS; malformed-ACK retry, child-exit-before-valid-ACK detection/reap/cleanup-retry, concurrent-session isolation, and real CPL3 STOP-timeout/forced-termination/reap/cleanup-retry all pass in ISO QEMU and Native BIOS QEMU. Phase 3 remains IN PROGRESS / NOT COMPLETE.**


### 2026-12-25 — real CPL3 CPU page-fault child exit / DML cleanup-retry PASS

- [x] Added a real CPL3 child case that receives STOP and deliberately reads an unmapped canonical user address before sending any ACK. The resulting page fault is vector 14.
- [x] Kernel exception dispatch now distinguishes user-mode exceptions from kernel-mode faults. For CPL3 exceptions it validates the current process/thread identity, calls the normal `process_exit()` teardown transaction, records a vector-specific exit status (`PROSENJIT_PROCESS_EXIT_CPU_EXCEPTION_BASE - vector`), and rewrites the IST return frame to a dedicated kernel idle trampoline. Kernel-mode faults remain fail-stop. If process identity or teardown validation fails, the kernel also fails closed rather than returning to the faulting instruction.
- [x] The DML parent verifies the child exit as `PROS_DML_ECHILD_EXITED`, checks the exact page-fault exit status for vector 14, confirms the failed session retains its owner slot, then retries stop to release ownership. Event sequence 17–22, final STOPPED state, zero active backend/group sessions, and resource-baseline restoration are checked.
- [x] Exact source/test head `6896f4b5788362663daa69e1970d1e9c78288630`: Build/Boot run [51648140683](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51648140683) **PASS**; Security Architecture run [51648140644](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51648140644) **PASS**.
- [x] Inspected exact Build/Boot serial logs for both ISO and Native BIOS QEMU. Both contain `CPL3 process terminated after CPU exception vector 0x000000000000000E`, `DML CPL3 session runtime completed with exit status zero`, `DML concurrent session isolation and independent STOP/ACK passed`, and `DML nested process/handle/IPC resource baseline restored`. The test completion marker is emitted only after the fault/reap/cleanup assertions return successfully.
- [x] QEMU harness exit status 124 is its configured observation-window timeout after all required milestones; the Build/Boot workflow passed.
- **Boundary:** process-local CPU-fault teardown succeeds when the ordinary process teardown preflight succeeds. A faulting process with live child processes or inconsistent teardown state still fails closed; recursive process-tree termination is not claimed.
- **Still open:** authenticated production package trust provisioning, active-session crash monitoring/restart, suspend/resume fail-closed behavior, kernel-enforced cross-session capability policy, SMP process/thread/IPC lifetime safety, and dependency integration #781 → #783 → #796. PR #796 remains Draft/Open/unmerged.

**Status at exact source/test head `6896f4b5788362663daa69e1970d1e9c78288630`: Build/Boot + Security Architecture PASS; malformed-ACK retry, child-exit-before-valid-ACK detection/reap/cleanup-retry, concurrent-session isolation, real CPL3 STOP-timeout cleanup, and real CPL3 page-fault-before-ACK process exit/reap/cleanup-retry all pass in ISO QEMU and Native BIOS QEMU. Phase 3 remains IN PROGRESS / NOT COMPLETE.**


### 2026-12-25 — monitor/restart recovery and exact-head full runtime verification

- [x] Added an active-session monitor path that polls the native child process and emits a SESSION_CRASHED event while preserving the failed session's cleanup ownership.
- [x] Added bounded restart policy configuration and explicit restart-after-cooldown. Restart first reaps the crashed child and closes its control endpoints, then publishes a fresh session handle; the prior handle becomes stale.
- [x] Extended the real CPL3 fixture to page-fault a child after STOP and before ACK, exercise monitor detection, verify the crash exit status, clean the failed session, restart it, and complete a clean STOP/ACK on the replacement child. The replacement fixture sends exactly one valid ACK; malformed-ACK retry remains independently covered by the earlier sessions.
- [x] Corrected the timed IPC receive ABI alias and removed an unused output pointer in the timeout-monitor fixture after exact CI compile diagnostics.
- [x] Corrected restart fixture behavior: the replacement child must send a clean ACK, not reuse the malformed-ACK retry path. This is required because the restart acceptance path expects a graceful stop after the separate malformed-ACK tests have already covered retry semantics.
- [x] Exact current source/test head `a20d3a026057bdde8118e77593787f226a20bf9d`: Build/Boot run [51730985060](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51730985060) **PASS**; Security Architecture run [51730985049](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51730985049) **PASS**.
- [x] Inspected exact Build/Boot logs for both ISO and native BIOS QEMU. Both contain two CPL3 page-fault process-termination markers (vector 14), DML runtime completion, concurrent-session STOP/ACK completion, and nested process/handle/IPC resource-baseline restoration. Both QEMU runs ended with expected observation-window exit status 124 after required milestones; workflow steps passed.
- [x] Exact-head host/DML unit tests, desktop scripts, kernel build, ProsenjitFS block-init diagnosis, exFAT formatter, ISO QEMU, Native BIOS QEMU, architecture/docs contract, timer/IRQ invariants, and Security Architecture all passed.

**Remaining Phase 3 / production gates:** authenticated production package trust provisioning and fail-closed unknown-digest policy; production supervisor-service integration to invoke monitor/restart on a bounded cadence; suspend/resume fail-closed integration; kernel-enforced cross-session capability policy beyond per-process handle-table isolation; SMP process/thread/IPC lifetime safety and AP-on-line validation; dependency chain review/integration #781 → #783 → #796. The DML runtime test is not a substitute for these system-level gates. PR #796 remains Draft/Open/unmerged.

**Status at exact source/test head `a20d3a026057bdde8118e77593787f226a20bf9d`: Build/Boot + Security Architecture PASS. Real CPL3 malformed-ACK retry, child-exit-before-ACK cleanup retry, concurrent session isolation, bounded STOP timeout/forced termination/reap/cleanup retry, CPU page-fault-before-ACK process-local teardown, active-session crash monitoring, cooldown-gated restart, replacement-session graceful STOP/ACK, and resource-baseline restoration pass in both ISO and Native BIOS QEMU. Phase 3 remains IN PROGRESS / NOT COMPLETE until the production/system-level gates above are closed.**


### 2026-12-25 — restart-budget host regression and final exact-head runtime rerun

- [x] Added a host regression for monitor/restart policy with a three-entry dependency graph: healthy monitor polling, crash detection, retained failed-session ownership, cooldown rejection, successful restart with stale old-handle invalidation, second crash, restart-budget exhaustion with `ENOSPC`, and final cleanup.
- [x] Cross-checked expected mock counts against the dependency graph and runtime polling semantics: a healthy poll checks all three active entries; each simulated crash exits on the first failed entry; initial start/restart and cleanup each traverse all three entries.
- [x] Exact current source/test head `d1bfcf5c47969762ed2e33ab79304ad79f7dda49`: Build/Boot run [51731862339](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51731862339) **PASS**; Security Architecture run [51731862312](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51731862312) **PASS**.
- [x] Inspected exact-head Build/Boot logs: `desktop runtime tests passed`; ISO QEMU and Native BIOS QEMU both show vector-14 CPL3 process termination, DML runtime completion with exit status zero, independent STOP/ACK completion, and nested process/handle/IPC resource-baseline restoration. The configured QEMU observation windows end with expected exit status 124 after all required markers; both workflow steps passed.

**Status at source/test head `d1bfcf5c47969762ed2e33ab79304ad79f7dda49`: host monitor/restart budget regression + Build/Boot + Security Architecture PASS. Phase 3 remains IN PROGRESS / NOT COMPLETE pending authenticated production package trust provisioning, automatic production supervisor-service integration, suspend/resume fail-closed integration, kernel-enforced cross-session capability policy, SMP process/thread/IPC lifetime safety, and dependency-chain reconciliation.**


### 2026-12-25 — DML fail-closed suspend/resume lifecycle

- [x] Added a versioned session-group power lifecycle: ACTIVE → SUSPENDING → SUSPENDED. `prepare_suspend` stops active sessions in reverse group order and returns success only when every session is stopped; any backend stop error restores ACTIVE and vetoes platform suspend.
- [x] While SUSPENDED, new starts, monitoring, restart-policy changes, and failed-session restarts are rejected. The invariant requires zero active sessions while suspended. A duplicate suspend is rejected.
- [x] `resume` re-opens the ACTIVE gate but deliberately does not auto-restart previously stopped sessions; the caller/service must explicitly start them again.
- [x] Host regressions cover successful suspend of multiple sessions, start/monitor rejection while suspended, duplicate suspend rejection, resume and new start, and a stop failure that vetoes suspend followed by cleanup retry.
- [x] Exact source/test head `ec2daa0c38b5a681a223c397f3e4de6c647b9140`: Build/Boot run [51733654976](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51733654976) **PASS**; Security Architecture run [51733654907](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51733654907) **PASS**. Exact Build/Boot logs show host DML tests passed and both ISO and Native BIOS QEMU reached the full CPL3 DML completion, CPU page-fault termination, concurrent-session STOP/ACK, and resource-baseline restoration markers.
- **Platform integration remains open:** the OS currently has no system suspend/resume power-management hook. The DML API now provides a fail-closed contract, but the future platform power manager must call `prepare_suspend` and only enter suspend on success, then call `resume` after wake.

**Status at source/test head `ec2daa0c38b5a681a223c397f3e4de6c647b9140`: fail-closed DML suspend/resume host regression + Build/Boot + Security Architecture PASS. Platform PM hook integration remains a production gate.**


### 2026-12-25 — full DML/VFS stacked dependency audit

- Root PR is **#749**, based on `main`. The verified stacked dependency path is:
  `#749 → #750 → #751 → #752 → #753 → #756 → #757 → #758 → #759 → #760 → #761 → #763 → #764 → #766 → #781 → #783 → #796`.
- Exact-head Build/Boot and Security Architecture workflows were found green for the reviewed heads of #749, #750–#758, #759, #760, #761, #763, #764, #766, and #783. #781 current head `610a7f8e56ed60ab31b1c6471de26de0467c0d86` also passes both workflows after waiter-finalizer hardening. #796 current documentation head `8430b838b11e3f1324162cc32d4c5babf24b5b65` passes both workflows.
- Workflow green is not merge readiness. GitHub mergeability is false for #759, #760, and #783. Branch comparisons show #759 is 36 commits ahead / 15 behind its base, #760 is 27 ahead / 16 behind, and #783 is 17 ahead / 3 behind. These stacked branches require reconciliation before merging.
- #781's timeout/cancellation waiter-finalizer review comments were fixed and resolved after exact-head QEMU validation. #783 still has an open review finding: receive reservations need owner-lifetime cancellation and user-page pinning across copyout before SMP-safe claims.
- #796 remains Draft/Open and depends on the full chain above. Do not merge #796 or skip parent dependencies while branch conflicts and trust/service integration gates remain.

**Dependency conclusion:** #749 is the root PR for this DML/VFS stack, not a single umbrella PR that already contains every descendant. The complete stack is still not merge-ready.


### 2026-12-25 — exact-head DML runtime cross-check and native BIOS storage revalidation

- [x] Exact source/test head `ce6a8aa18c09e9a37ccc1bab20d4778b8865a5ab`: Build/Boot run [51737413095](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51737413095) **PASS**; Security Architecture run [51737413074](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51737413074) **PASS**.
- [x] Host output confirms `desktop runtime tests passed` and `DML session control protocol tests passed`. The CPL3 runtime fixture includes concurrent-session isolation, malformed ACK and child-exit cleanup retry, a bounded STOP-timeout/forced-termination/reap/cleanup retry, and the page-fault child path. Both ISO QEMU and Native BIOS QEMU emitted vector-14 CPL3 process termination, DML exit-status-zero completion, independent STOP/ACK completion, and nested process/handle/IPC resource-baseline-restored markers.
- [x] Native BIOS QEMU also emitted `ATA PIO -> MBR -> ProsenjitFS persistent mount test passed`; the same exact-head run completed its required native BIOS milestones. The diagnostic-only failure path records ProsenjitFS transaction stage/count and the final ATA trace entry if a later native persistence write fails.
- [!] A preceding exact-head run at `d9f3cdcc310b3effb7522842518eab36bc0c6313` failed the Native BIOS persistence write with VFS `EIO` and timed out in the fail-stop diagnostic path. The diagnostic instrumentation was added in `ce6a8aa18c09e9a37ccc1bab20d4778b8865a5ab`; that run passed and did not emit the failure diagnostic, so the earlier failure was not reproduced. Keep this as a nondeterministic storage regression watch item and require another exact-head rerun after documentation changes; do not claim its root cause is proven fixed.
- [ ] Production completion gates remain: authoritative package trust provisioning bound to the exact executable bytes; integration of the session-group monitor/restart/suspend APIs into an actual long-running desktop supervisor service and platform power manager; kernel-enforced cross-session capability policy; SMP-safe process/thread/IPC lifetime and user-page pinning; and dependency-chain reconciliation (#781 → #783 → #796).

**Status at source/test head `ce6a8aa18c09e9a37ccc1bab20d4778b8865a5ab`: host DML tests, Build/Boot, Security Architecture, ISO QEMU, Native BIOS QEMU, CPL3 page-fault termination, timeout/cleanup fixture, and resource-baseline checks PASS. Phase 3 remains IN PROGRESS / NOT COMPLETE because production trust, supervisor/power integration, SMP safety, and stacked dependencies remain open.**


### 2026-12-25 — automatic session-group supervisor tick

- [x] Added `pros_dml_session_group_supervise()`: one serialized tick polls all running sessions, marks child exits as FAILED, and performs cooldown-gated restarts within the configured retry budget. Each slot is visited once per tick, preventing tight restart loops.
- [x] The supervisor report returns crash/restart/cooldown/budget counts and explicit previous→replacement session-handle mappings (including failed restart attempts that allocated a replacement handle), so callers do not lose control when old handles become stale.
- [x] The report output is rejected if it overlaps the session-group object; a regression confirms the rejected call leaves the group unmodified.
- [x] Host tests cover crash detection, cooldown deferral, automatic restart, old-handle invalidation, replacement-handle reporting, restart-budget exhaustion, and final cleanup.
- [x] Exact source/test head `43e8ee0e1a11accd9a218437c93d8d66914fb8ae`: Build/Boot [51739036722](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51739036722) **PASS**; Security Architecture [51739036739](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51739036739) **PASS**. Host DML tests pass. ISO and Native BIOS QEMU both emit vector-14 CPL3 process termination, DML runtime completion, concurrent STOP/ACK, and nested resource-baseline restoration; Native BIOS also passes ATA/MBR/ProsenjitFS persistent mount.
- [!] The earlier `d9f3cdcc310b3effb7522842518eab36bc0c6313` native persistence `EIO` has not reproduced in three subsequent exact-head Build/Boot runs (`ce6a8aa`, `f2c5bb4`, and this head). Keep failure-only ATA/transaction diagnostics and continue watching; no root cause for that one-off failure has been proven.

**Status at source/test head `43e8ee0e1a11accd9a218437c93d8d66914fb8ae`: automatic bounded supervisor tick + host DML tests + Build/Boot + Security Architecture + ISO QEMU + Native BIOS QEMU PASS. Phase 3 remains IN PROGRESS / NOT COMPLETE pending production trust-key provisioning, actual long-running supervisor/power-manager wiring, kernel-enforced session capability policy, SMP process/thread/IPC lifetime and user-page pinning, and dependency-chain reconciliation.**


### Cross-branch integration audit — #790 / #794 / #783

- [x] Rechecked #790 at `106eaaadb6dd3fe0d0fed56e9c5dd641286a64f7`: Build/Boot [51627733914](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51627733914) **PASS**; Security Architecture [51627733856](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51627733856) **PASS**. It adds ticket-lock process/thread lifetime domains and a registry-serialized process reaping claim. It overlaps #796 in 17 paths, including process/thread/IPC/address-space/VFS and boot/CI files. Its attach-vs-final-unregister review thread remains unresolved/outdated: the current code pins the exact registered process with `process_thread_attach_retain()` before taking the thread registry lock, and final unregister requires the sole object reference plus no live thread; a barrier-controlled attach/unregister interleaving test is still a requested acceptance item.
- [x] Rechecked #794 at `a0c964004191df1a9ebe77d9d310d0d7cc17ee35`: Build/Boot [51505236976](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51505236976) **PASS**; Security Architecture [51505237057](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51505237057) **PASS**. It overlaps #796 in 19 paths, including ELF loading, process/thread/IPC/address-space/VFS and boot. Its init trust store explicitly has zero provisioned keys and the native-init trust contract keeps `/init` quarantined until an audited kernel-owned trust anchor is provisioned. DML package trust must use an explicit DML-package key purpose and bind signatures to exact executable bytes; do not treat the empty init keyring or a caller-supplied key as production trust.
- [!] #783 remains Open/Draft and GitHub reports `mergeable_state=dirty`: base head `610a7f8e56ed60ab31b1c6471de26de0467c0d86`, PR head `86836dc0c10d776863ae5a84ff02e088506f0b24`, 17 commits ahead / 4 behind. The four missing base commits include deferred IPC waiter-reference release and its cancellation regressions. #783's receive-reservation transaction and #796's deferred-finalizer/owned-slot changes overlap in `kernel/ipc.c`, `kernel/syscall.c`, and `kernel/include/ipc.h`; reconcile these functions on one integrated branch before merging.
- [!] #796 overlaps #790/#794 in core lifecycle and boot files. Do not copy whole files or enable AP-side DML/process access by a blind rebase. The canonical integration must preserve #790's process/thread lifetime pins and ticket-lock ordering, #783's IPC reservation/copyout cancellation, #796's deferred finalizer/slot lifetime, and #794's exact-byte initramfs admission contract, then rerun QEMU and SMP tests on the combined head.

**Dependency status:** #781 → #783 → #796 remains the IPC/DML chain; #790 is the SMP lifetime prerequisite and #794 is the native boot/trust prerequisite. These are integration dependencies, not a flat set of independently mergeable PRs. Phase 3 remains IN PROGRESS.


### 2026-12-25 — thread-owned IPC receive lifetime and bounded DML service pump

- [x] Added address-space usercopy pin tokens for owned user pages. Unmap and address-space destroy now reject active pins; range pin/unpin validates the exact mapped physical pages and rejects token reuse.
- [x] Converted CPL3 blocking and nonblocking IPC receive paths to thread-owned receive reservations. The reservation holds the already-acquired channel operation reference, records the exact owner thread and reservation token, pins both user output ranges before copyout, and commits only after both copyouts succeed.
- [x] On copyout failure or process termination, the owner transaction cancels without consuming the queued message, unpins the user mappings, and releases the channel reference through deferred finalization after channel unlock. Thread termination performs this cancellation before process/address-space reap.
- [x] Added address-space range-pin regressions and a process-termination regression proving pinned unmap/destroy are rejected, termination releases both pin tokens and the IPC reservation, the queued message remains available, and final thread/address-space/channel cleanup succeeds.
- [x] Exact kernel-integrated head `e5977c482fe1115e29eb00c85cdf32db4ef00b44`: Build/Boot [51743485816](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51743485816) **PASS**; Security Architecture [51743485786](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51743485786) **PASS**. Both ISO and Native BIOS QEMU logs contain CPL3 vector-14 process termination, DML exit-status-zero completion, independent concurrent-session STOP/ACK, nested process/handle/IPC resource-baseline restoration, and deferred IPC finalizer unlock/re-entry regression markers. QEMU exit status 124 is the configured observation-window limit after required markers, not a clean guest shutdown.
- [x] Added `pros_dml_service_pump()`: one bounded session-supervision tick plus at most one event per session slot. It releases the service operation gate before invoking callbacks, permitting re-entrant service queries. Host regression coverage checks crash-event delivery, cooldown-gated restart, suspended-state rejection, output alias rejection, and callback re-entry.
- [x] Exact latest head `5f18869f545566f1711b63fe8a1248115e723d54`: Build/Boot [51743903054](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51743903054) **PASS**; Security Architecture [51743903148](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51743903148) **PASS**. The DML desktop/runtime host suite passed; ISO and Native BIOS QEMU both emitted the CPL3 page-fault teardown, DML completion, independent STOP/ACK, resource-baseline-restored, and bootstrap-thread-retirement markers. Native BIOS also passed ATA/MBR/ProsenjitFS persistent mount. The workflow accepted QEMU observation-window exit status 124 only after the required milestones.
- [!] The service pump is an event-loop API, not an always-running userspace daemon. The desktop event loop / userspace init launch path is still not wired to call it periodically. Likewise the suspend/resume API is not connected to a platform power-management hook.
- [!] The current user-page pin metadata and receive reservation implementation on this branch uses UP IRQ exclusion. It is not a substitute for #790's ticket-lock / per-CPU lifetime and mapping-pin protocol; do not enable AP-side DML or claim SMP-safe usercopy until the function-level integration and concurrent multi-CPU tests pass.
- [ ] Production completion remains blocked on authenticated package trust-key provisioning bound to exact executable bytes; an actual userspace supervisor/event-loop and platform PM integration; kernel-enforced cross-session capability policy; SMP-safe process/thread/IPC/address-space integration and AP scheduling/TLB acceptance; and the stale/overlapping #781 → #783 → #796 plus #790/#794 dependency reconciliation. PR #796 remains Draft/Open/unmerged.

**Status at exact source/test head `5f18869f545566f1711b63fe8a1248115e723d54`: transactional CPL3 IPC receive ownership and copyout pinning, bounded service event-pump API, host DML tests, kernel/boot build, Security Architecture, ISO QEMU and Native BIOS QEMU all PASS. Phase 3 remains IN PROGRESS / NOT COMPLETE because production trust, actual daemon/power integration, cross-session kernel policy, SMP safety, and dependency-stack review/integration remain open.**


### 2026-12-25 — address-space-bound, non-copyable usercopy pin tokens

- [x] Follow-up audit found that a pin token could previously be passed to unpin with a different address-space object that happened to map the same user virtual range. The token now records its exact owning address space, and unpin rejects a mismatched owner before touching any page metadata.
- [x] The token is registered by its exact storage address in an active-token list. A bytewise copy is not a second pin: unpin rejects copied tokens that are not the registered token node, preventing a copied token from decrementing the original token's overlapping page pins.
- [x] Added kernel address-space regressions for copied-token rejection, mismatched-address-space rejection, and two overlapping pins whose unpin operations must remain independent. Thread/IPC validation now checks the pin token's owner against the thread process address space and requires fully cleared token metadata after transaction cleanup.
- [x] Exact integrated head `4f3e48c1b6a602e233ac282e1d935b4eb5860b1e`: Build/Boot [51746840324](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51746840324) **PASS**; Security Architecture [51746840135](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51746840135) **PASS**. Host DML manager/runtime/native-backend tests, kernel build, address-space deep isolation self-test, ISO QEMU, and Native BIOS QEMU all passed. ISO and native logs include the DML CPL3 completion marker, independent concurrent-session STOP/ACK, nested process/handle/IPC resource-baseline restoration, deferred IPC finalizer unlock/re-entry, and native ATA/MBR/ProsenjitFS persistent-mount acceptance.
- [x] Follow-up concurrency hardening replaced IRQ exclusion alone with the repository's IRQ-save atomic spinlock for owned-page map, map-owned, unmap, pin, unpin, can-destroy and destroy critical sections. The owned-map path now calls the internal non-locking mapper, and destroy calls the internal non-locking destroy preflight, avoiding recursive acquisition of the coarse global lock.
- [x] The same lock now also protects public user-page translation, user-range/entry/stack validation, and the local CR3 switch. Callers already holding the metadata lock use non-locking internal walkers, avoiding recursive acquisition.
- [!] This is a coarse global address-space metadata lock, not complete SMP address-space support. It does not track which CPUs currently have an address space loaded, invalidate stale translations on remote CPUs, arbitrate CPU migration/teardown, or provide AP scheduler and cross-CPU IPC wake/block integration. Those remain hard gates before enabling AP-side process execution.
- [!] The QEMU jobs accepted exit status 124 after all required markers were observed in the configured observation window. This is milestone acceptance, not evidence that either guest performed a clean shutdown.

**Status at exact source/test head `e700f61a0bd2ab67084e25fecf9f17756de4a00d`: address-space pin-token ownership/copy regressions, coarse-grained metadata lock over owned mapping mutation, pin/unpin, public user page walks and local CR3 switch, host DML tests, kernel build, Security Architecture, ISO QEMU and Native BIOS QEMU PASS. Phase 3 remains IN PROGRESS / NOT COMPLETE because authenticated trust provisioning, a persistent userspace supervisor/event loop, platform suspend/resume integration, kernel-enforced cross-session policy, complete SMP process/thread/IPC/address-space safety, and dependency-stack review/reconciliation remain open.**


### 2026-12-25 — exact current-head DML evidence and diagnostic disposition

- [x] Revalidated the current PR #796 source head `1241a761f1daa9bc016552761966b3c4babe9b45` (branch `phase3/dml-kernel-integration-synced-20261220`). Exact-head Build/Boot run [51749249829](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51749249829) and Security Architecture run [51749249894](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51749249894) both completed successfully. The Build/Boot job's selected steps include desktop DML unit tests, session-control protocol tests, kernel/boot artifact build, ISO QEMU, and Native BIOS QEMU.
- [x] Inspected the exact Build/Boot job logs, not just workflow conclusions. Host output includes `desktop runtime tests passed` and `DML session control protocol tests passed`. Both ISO and Native BIOS serial logs contain the CPL3 vector-14 process-termination marker, `DML nested process/handle/IPC resource baseline restored`, `DML CPL3 session runtime completed with exit status zero`, and `DML concurrent session isolation and independent STOP/ACK passed`. The assertions precede the completion marker.
- [!] Both QEMU invocations returned harness status **124** after their required markers, because the workflow runs QEMU under its configured 30-second observation timeout. The workflow accepts 0 or 124. This is validated milestone completion within the observation window, not evidence of clean guest shutdown. No `-smp` option is present in these QEMU commands; these runs validate the current UP path only.
- [x] Traced the recurring `CLOSE failed: invalid/stale handle=0x0000000000000101` serial message to the intentional negative test in `boot/entry.asm` (`user_test_entry`): it closes the original bootstrap IPC capability, then deliberately attempts to duplicate and close the now-stale token, checking for EPERM and EBADF. The log message is emitted by the generic syscall rejection diagnostic before the DML runtime fixture; it is not a failed DML child-endpoint cleanup. Do not remove or weaken this stale-handle test.
- [!] The previously reported QEMU/DML code `0x12` is not reproduced on this exact head, and no matching `0x12` return path is present in the current `tests/dml_cpl3_runtime_smoke.c` or current exact-head QEMU status lines. The current workflow reports 124 for both observation windows. The historic `0x12` report's originating command/source remains unlocated; it is **not** marked fixed based on this run.
- [!] The aggregate `process_test_resource_snapshot()` remains explicitly UP-only. Current code does not establish SMP process-registry/reap admission, CPU-local address-space residency, remote TLB invalidation, cross-CPU scheduler wake/block, or AP process execution. Multi-vCPU/SMP lifecycle acceptance remains pending.
- [!] `dml_service_pump()` is a bounded library/event-loop API; `dml_service.h` explicitly says the module is not itself an OS daemon. No persistent userspace desktop supervisor currently calls it. DML suspend/resume remains an API contract and is not connected to a platform power-management hook.
- [!] Production executable trust provisioning remains absent: the BIOS boot chain is not authenticated, the digest grant table is volatile/test-only, and there is no authenticated package-signer provenance path. Unknown production images must remain quarantined/fail-closed.
- [!] Dependency state at audit time: #781, #783, and #796 are all Open/Draft/unmerged. #781 head is `610a7f8e56ed60ab31b1c6471de26de0467c0d86`; #783 is based on the older `1464778ecab7627255bafbfecdb2e24844a7dbaf` rather than #781's current head, has two unresolved receive-reservation review threads, and GitHub reports it not mergeable. #796 head is `1241a761f1daa9bc016552761966b3c4babe9b45`, based on #783 head `86836dc0c10d776863ae5a84ff02e088506f0b24`. Preserve the order #781 → #783 → #796 and reconcile #783's four-commit base drift plus IPC lifetime changes before merge; do not merge a dependent PR first.

**Status at exact current PR #796 head `1241a761f1daa9bc016552761966b3c4babe9b45`:** exact-head Build/Boot + Security Architecture, host DML tests, ISO QEMU and Native BIOS QEMU acceptance markers PASS for the current UP implementation. DML Phase 3 remains **IN PROGRESS / NOT COMPLETE** pending authenticated production trust, an actual supervisor daemon/event loop and PM wiring, kernel-enforced session capability policy, SMP process/thread/IPC/address-space integration and multi-vCPU runtime evidence, the historical `0x12` root-cause trace, and dependency-stack reconciliation/review.


### 2026-12-25 — IPC_RECEIVE_TIMEOUT zero-poll ABI correction and exact-head verification

- [x] Root cause: `ipc_channel_wait_timeout(..., 0)` previously translated zero milliseconds into `timer_ticks()`. `ipc_channel_wait_until()` uses deadline tick zero as its sentinel for an unbounded wait, so at system tick zero the nominal nonblocking poll could register an indefinite IPC waiter. The syscall dispatcher also applied its no-runnable-successor guard before recognizing a zero-timeout poll.
- [x] Fix at tested source head `7543be12a2519024de78107835e7d97624a639e8`:
  - `kernel/ipc.c`: zero timeout now checks the channel under the IPC lock and returns `ETIMEOUT` for an empty queue, `EBUSY` for an outstanding reservation, or `EALREADY` if a sender won the empty-check race. It never registers a waiter. Positive and infinite timeout semantics remain unchanged.
  - `kernel/ipc.c::ipc_timeout_worker_selftest`: added an empty-channel regression asserting no waiter publication, no extra channel reference, the current thread remains RUNNING, and no wait channel/deadline is left behind.
  - `kernel/syscall.c`: syscall 27's R8=0 branch runs before the runnable-successor guard, rechecks the queue through the kernel poll helper, retries on `EALREADY`, and returns the ABI `ETIMEDOUT` without altering the user output-length word.
  - `boot/entry.asm`: the real CPL3 syscall smoke test invokes syscall 27 with R8=0 on an empty kernel-backed IPC endpoint, validates `ETIMEDOUT`, and verifies an unchanged length canary. The receive buffer `[r14+64,r14+80)` and output length `[r14+80,r14+84)` are disjoint. The existing `CPL3 user-mode IPC/EVENT syscall test passed` marker is emitted only after this assertion and the other bootstrap syscalls complete.
- [x] Exact-head Build/Boot run [51752683829](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51752683829) completed successfully on `7543be12a2519024de78107835e7d97624a639e8`. All named steps passed: architecture/docs contract; desktop DML/backend/session-control unit tests; kernel build; ProsenjitFS diagnostic; exFAT validation; ISO QEMU; Native BIOS QEMU. Security Architecture run [51752683844](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51752683844) also completed successfully on the same head.
- [x] Inspected Build/Boot job serial logs. Both ISO and Native BIOS outputs contain the CPL3 syscall-smoke marker, CPL3 page-fault child termination marker (`vector 0x000000000000000E`), DML nested process/handle/IPC resource-baseline-restored marker, DML session runtime exit-status-zero marker, and concurrent-session independent STOP/ACK marker. The workflow's `require_log` / `require_native_log` checks for these markers passed.
- [!] ISO QEMU and Native BIOS QEMU both returned `124` after the required markers because each guest ran under the configured 30-second observation timeout; the workflow step succeeded under its documented timeout policy. This is not a clean guest shutdown or power-off result.
- [!] The QEMU invocations still use the single-vCPU default; no `-smp` runtime evidence was produced. The process/handle resource snapshot remains an UP-only assertion. This fix does not establish SMP safety.
- [!] This head is a direct source verification of the zero-timeout CPL3 ABI edge, not a resolution of the #783 review threads: #783 still contains the old implementation and two unresolved threads. The reservation/page-pin fix exists in #796, but the dependent PR chain must be reconciled before integration.

**Verified source head:** `7543be12a2519024de78107835e7d97624a639e8`. **Build/Boot:** PASS (run 51752683829). **Security Architecture:** PASS (run 51752683844). **ISO + Native BIOS runtime markers:** PASS; both stopped by policy timeout 124 after acceptance markers. **DML Phase 3:** remains **IN PROGRESS / NOT COMPLETE**.


### 2026-12-25 — monotonic clock ABI and supervised DML event loop

- [x] Added shared syscall ABI operation PROSENJIT_SYS_CLOCK_MONOTONIC (number 28). A live CPL3 process/thread receives the monotonic PIT tick count in RAX and the active timer frequency in RDX. Kernel rejects CPL0/synthetic callers, missing process/thread ownership, non-running threads, and an uninitialized clock. The operation is included in the default per-process syscall policy.
- [x] Added a CPL3 smoke assertion that reads the clock twice, requires a nonzero frequency, requires the frequency to remain stable, and rejects a decreasing tick count. The assertion is executed before the DML completion stage; a failure exits the smoke program with stage 40/41 rather than reaching the success marker.
- [x] Added pros_dml_service_run() as a testable persistent event-loop runner. Each iteration checks the caller's continuation predicate, reads a monotonic tick/frequency pair, runs one bounded supervisor/event pump, and yields before the next iteration. It fails closed on clock read errors, zero or changing frequency, pump failures, and yield failures. The native loop adapter uses the new monotonic-clock and scheduler-yield syscalls.
- [x] Added host regressions for a three-tick crash/cooldown/restart sequence (100/109/110 at 100 Hz), bounded yielding, changing-frequency rejection, and invalid loop configuration. Host output contains desktop runtime tests passed and DML session control protocol tests passed.
- [x] Exact source/test head 716aba43d3a35f47d8da1c4d1048b4ef6676977b: Build/Boot workflow https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51792073165 PASS; Security Architecture https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51792073173 PASS. Build/Boot completed architecture/docs contracts, desktop DML host tests, kernel/boot build, ProsenjitFS diagnostics, exFAT, ISO QEMU and Native BIOS QEMU.
- [x] Inspected exact Build/Boot job serial logs for both boot modes. Both contain CPL3 user-mode IPC/EVENT syscall test passed, DML nested process/handle/IPC resource baseline restored, DML CPL3 session runtime completed with exit status zero, and DML concurrent session isolation and independent STOP/ACK passed. Because the clock assertion returns failure stages 40/41 before the success marker, the completed marker confirms the CPL3 clock contract passed in both modes.
- [!] ISO and Native BIOS QEMU returned status 124 after the required acceptance markers under the workflow's configured observation timeout. The workflow explicitly accepts 0 or 124 after validating the milestones. This is not evidence of a clean guest shutdown or power-off.
- [!] The event-loop runner is now implemented and host-tested, and its native clock/yield adapters exist, but no userspace init/service manager launches and owns it automatically. It remains a callable service-loop foundation, not a boot-integrated production daemon. Platform power-manager suspend/resume callbacks are still not wired.
- [!] Production package trust is still fail-closed pending an owner-controlled authenticated boot/install trust root and signer-key provisioning. This change does not add keys or grant trust to unknown digests.
- [!] Kernel SMP/process/thread/IPC/address-space lifetime integration and kernel-enforced session capability policy remain separate acceptance gates. The latest QEMU runs use the UP path; no multi-vCPU runtime acceptance is claimed.
- [!] Dependency stack #781 → #783 → #796 remains Open/Draft/unmerged. #783 still has unresolved receive-reservation owner-lifetime and user-page pinning review findings on its own head; #796 carries the thread-owned reservation and page-pin implementation, but the stack has not been reconciled and independently reviewed. Do not merge #796 ahead of its dependencies.

**Verified exact head:** 716aba43d3a35f47d8da1c4d1048b4ef6676977b. **Build/Boot:** PASS. **Security Architecture:** PASS. **ISO + Native BIOS acceptance markers:** PASS (both QEMU observation windows ended with accepted status 124). **Phase 3:** remains **IN PROGRESS / NOT COMPLETE**.


### 2026-12-25 — supervisor-loop shutdown ownership and exact-head verification

- [x] pros_dml_service_run() now quiesces owned sessions before returning on every exit path: requested stop, invalid continuation result, clock/frequency failure, supervisor pump failure, or scheduler-yield failure. It uses the existing fail-closed suspend preparation to stop all sessions. Successful quiesce leaves zero active sessions and the group SUSPENDED; a stop failure is returned and the group remains ACTIVE with the failed session/child ownership retained for retry.
- [x] Host regressions cover both shutdown outcomes. The normal stop test asserts the service has no active sessions and is SUSPENDED, then resumes and verifies another start/stop cycle. The failed-stop test injects a dependency stop failure during loop shutdown, checks the error is propagated without losing the session handle or active ownership, and confirms a later explicit stop retry succeeds.
- [x] The native loop adapter now requires an explicit caller-supplied should_continue predicate. It fills only the native monotonic-clock and scheduler-yield callbacks while preserving the caller's stop predicate; null predicates fail validation. This avoids an adapter that could not express orderly shutdown.
- [x] Latest source/test head 535efd01f5248e3153551b49dfd6d2f401a9c19a: Build/Boot workflow https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51792899801 PASS; Security Architecture https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51792899782 PASS. Host output includes desktop runtime tests passed and DML session control protocol tests passed; kernel/boot build, ProsenjitFS diagnostic, exFAT, ISO QEMU, and Native BIOS QEMU completed successfully.
- [x] Inspected the completed Build/Boot serial output. Both ISO and Native BIOS logs contain CPL3 user-mode IPC/EVENT syscall test passed, DML nested process/handle/IPC resource baseline restored, DML CPL3 session runtime completed with exit status zero, and DML concurrent session isolation and independent STOP/ACK passed. The CPL3 clock assertion returns failure stages 40/41 before the completion marker, so the completion marker confirms the clock monotonicity/frequency check passed on both boot paths.
- [!] ISO QEMU returned status 124 after its required acceptance markers, and Native BIOS QEMU returned status 124 after its required acceptance markers. The workflow accepts either 0 or 124 after validating the required logs. These are observation-window timeouts, not evidence of clean guest shutdown or power-off.
- [!] The DML loop is a callable userspace service-loop library with native clock/yield adapters; it is not yet launched/owned by a userspace init/service manager on normal boot. The native loop helper requires the caller to supply its own stop predicate. This milestone does not claim a boot-integrated production desktop supervisor daemon.
- [!] Platform PM suspend/resume callbacks remain unwired. Authenticated production package trust provisioning remains absent; unknown image digests remain quarantined/fail-closed. Kernel-enforced cross-session capability policy and SMP process/thread/IPC/address-space lifecycle integration remain separate gates; these runs use the current UP boot path only.
- [!] Dependency stack #781 -> #783 -> #796 remains Open/Draft/unmerged. #783's own head still has unresolved receive-reservation owner-lifetime and user-page pinning review findings. The owner-thread reservation and page-pin/teardown cleanup code is present in #796, but the dependency base/patch chain has not been reconciled and reviewed. Do not merge a dependent PR ahead of its prerequisites.

**Verified exact head:** 535efd01f5248e3153551b49dfd6d2f401a9c19a. **Build/Boot:** PASS. **Security Architecture:** PASS. **ISO + Native BIOS milestones:** PASS (both observation windows ended with accepted timeout status 124). **Phase 3:** remains **IN PROGRESS / NOT COMPLETE**.


### 2026-12-25 — cooperative power-control teardown hardening

- [x] Added a host regression for explicit STOP of a cooperatively suspended session when one dependency stop fails. The group must leave `POWER_SUSPENDED` and enter retryable `POWER_RESUMING`; the failed session remains owned and visible as FAILED, and active-count remains nonzero.
- [x] The test retries STOP using the retained session handle, confirms all processes are reaped, then re-enters SUSPENDED and resumes to ACTIVE. This prevents a live failed child from being reported as safely suspended.
- [x] Exact source/test head `cc2707260d524f415aa280e6d67217e9baa73e15`: Build/Boot run [51809751780](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51809751780) PASS; Security Architecture run [51809751715](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51809751715) PASS.
- [x] Inspected the completed Build/Boot job. All required workflow steps passed, including desktop/DML unit tests, kernel and boot build, ISO QEMU and Native BIOS QEMU. Both boot logs include the CPL3 cooperative SUSPEND/RESUME nonce round-trip marker, DML session-runtime exit-status-zero marker, concurrent-session independent STOP/ACK marker, and nested process/handle/IPC resource-baseline-restored marker.
- [!] The QEMU boot tests validate the CPL3 protocol smoke and session lifecycle on the current UP runtime. They do not establish AP-online scheduling, multi-vCPU thread/process teardown, remote TLB reclamation under live CPL3 address spaces, or platform ACPI/UEFI suspend/resume.
- [!] Production authenticated package signer/boot trust provisioning and a boot-launched userspace DML supervisor remain absent. The native backend verifier is only preflight; kernel VFS exact-snapshot/hash admission is authoritative. Unknown production images remain fail-closed, and catalog desktop profiles still marked PLANNED are not production-ready.

**Verified source/test head:** `cc2707260d524f415aa280e6d67217e9baa73e15`. **Build/Boot:** PASS. **Security Architecture:** PASS. **ISO + Native BIOS QEMU acceptance markers:** PASS. **Phase 3:** remains **IN PROGRESS / NOT COMPLETE**.


### 2026-12-25 — receive pin-token preflight dependency synchronization

- Phase 2 IPC receive dependency #783 advanced to exact head `40dd7cbf968913abda1a453c492e0f9e4432c999`. The branch now validates exact registered usercopy pin tokens and rejects stale/copied/corrupted pin metadata during process-termination preflight before any receive transaction is cancelled.
- Exact #783 head Build/Boot run [51814883612](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51814883612) **PASS** (kernel build and ISO QEMU); Security Architecture run [51814883668](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/51814883668) **PASS**. Native BIOS QEMU was skipped by changed-path policy and is not claimed for this dependency head.
- This DML PR now targets a validated dependency snapshot branch at that exact #783 head. The new base is a snapshot of #783, not a merge of #783 or #781. Keep this PR Draft until the integrated merge-checkout Build/Boot + Security workflows pass, SMP lifetime validation and mainline dependency reconciliation are complete, and independent review is obtained.
