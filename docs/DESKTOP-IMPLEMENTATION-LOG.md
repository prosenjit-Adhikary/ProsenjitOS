# Desktop Implementation Work Log

## 2026-10-16 — DML source audit and selection-guard fix

### Scope
- Repository: `prosenjit-Adhikary/ProsenjitOS`
- Area: userspace Desktop Management Layer (DML)
- Source inspected: `user/desktop/desktop_manager.c`, `user/desktop/desktop_manager.h`, `tests/desktop_manager_test.c`, `scripts/test_desktop_manager.sh`, and `docs/DESKTOP-IMPLEMENTATION-PLAN.md`

### Checks and findings
- [x] Confirmed the DML is a userspace registry/preflight component, not a desktop-session launcher.
- [x] Audited manifest ID/path validation, dependency lookup/cycle handling, feature compatibility, and bounded registry count.
- [x] Found that `pros_dml_select()` had an invalid-manager guard without a `return PROS_DML_EINVAL`; execution could continue into preflight for an uninitialized or corrupt manager.
- [x] Added the missing error return.
- [x] Added regression cases for selection with an uninitialized manager and with a manager count above `PROS_DML_MAX_DESKTOPS`.
- [x] Updated the implementation plan to record the fix and the verification status.

### Changes committed
- `195f2b70c57f770fd3958ea3b0cdb8e46710aa33` — `fix: reject invalid desktop manager before selection`
- `d4d0c47cb235efd48bbdf3d106812cb575d2021f` — `test: cover invalid desktop manager selection state`
- `ebc98ad441aca035c59fe4115afdf1883d057e48` — `docs: record desktop manager fix and pending verification`
- `309e8b51a6843ebf971623eca50b609f7e948720` — add this desktop work log
- `5b83cf57d2d8bfa51b0147c235a99a2fbff61746` — record userspace/process/display/input blockers
- `09bb7183a4d0a64a2b9837f64800139b35913be5` — make the desktop gate accept expected QEMU timeout only when required serial milestones exist, run the DML unit-test target, and label the gate as prerequisite-only
- `cee18511ba6496e3a38be282bfd8b7e69b75094b` — report successful DML unit-test execution in the gate report
- `cd413b6ccdb7c82cf452d6896e08adb10a12bc09` — validate desktop shell scripts and run `make desktop-unit-test` in CI before the OS build; verify `cc`, `make`, and `timeout` prerequisites

### Additional architecture audit
- [x] Read `user/README.md`: it explicitly says a working userspace ELF loader, init/service manager, Xorg/Wayland runtime, and XFCE runtime are not present.
- [x] Read `include/abi/display.h` and `include/abi/input.h`: these currently define version constants and event/info structures, but the headers alone do not provide a usable userspace service or prove an end-to-end event path.
- [x] Read `kernel/display.c`: it implements a kernel-side driver/backend binding and present path with a self-test; this is not by itself a userspace display server or a GUI session.
- [x] Read `include/abi/syscall.h` and the dispatcher in `kernel/syscall.c`: the current public syscall set covers version, test completion, handle operations, and IPC; it has no process spawn/exec, display, or input syscall in the inspected code.
- [x] Read `kernel/include/driver_class.h`: an input-driver read callback contract exists, but that contract alone does not demonstrate a concrete keyboard/pointer driver or userspace event delivery.
- [x] Confirmed that guessed `user/init.c`, `user/service_manager.c`, and `kernel/input.c` paths are absent from the default branch. This is a path check, not proof that no related code exists anywhere else.
- [ ] Find and verify the actual syscall/process startup and concrete keyboard/input implementation paths before designing any service integration.

### Verification status
- Source-level DML fix: implemented.
- Regression tests: added, **not yet executed**.
- Host build/test: pending. CI has now been updated to run `make desktop-unit-test` and shell syntax checks before the OS build, but the new workflow commit has no reported check status yet. The available execution container could not resolve `github.com`, so it could not clone the repository to run the test target.
- Debian/self-hosted runner, full OS build, QEMU boot, and GUI runtime: not verified in this work session.
- Latest CI inspection (2026-10-16 12:21 UTC): build run `38899902507` and security run `38899902468` for commit `f8095673af2eb4ea2d0de2a08c853df3d3b36abc` are still `queued`; the preceding workflow runs for commits `2cd953f2d490a3226efed87e4947c01d42dc3477` and `58671d539e20a688e64a854d6a96873c2768d319` are also queued. The user confirms the Debian system and runner are active. Local service/process activity and GitHub job assignment are distinct states: the queued jobs have not yet produced test output, so this is not evidence of a source/build failure. Re-check the latest job assignment before attributing the queue to the runner.
- The current blocking dependency is a verified userspace execution + init/service path and concrete display/input delivery, not additional desktop manifest metadata.
- No claim is made that the desktop environment is complete.

### Next steps
1. Run `make desktop-unit-test` on the Debian system or a functioning runner.
2. Fix any compile/test failures before proceeding.
3. Trace the real process creation/ELF entry path and locate the actual keyboard/input driver and syscall interfaces from the current source tree.
4. Define and test a minimal userspace service lifecycle only after its real process and IPC contracts are identified.
5. Run the relevant project build and QEMU smoke test; retain exact output and tested commit.
6. Do not mark XFCE or boot-to-desktop complete until a real session with rendering, keyboard/pointer input, application launch, and logout has been demonstrated.

### 2026-10-16 — CI QEMU crash triage
- [x] Confirmed the self-hosted runner did claim and execute the workflow; toolchain verification, desktop-manager unit tests, and ISO build all completed successfully.
- [x] Captured the actual blocking runtime failure from build run [38901707980](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/38901707980): QEMU faults while entering the ProsenjitFS self-test, with page-fault instruction-fetch error code `0x11`, `RIP=0`, and the CPL3 success milestone absent.
- [x] Made ProsenjitFS self-test diagnostics volatile and fenced early checkpoints; moved the mock block device and filesystem state out of the large self-test stack frame.
- [x] Re-ran CI after each diagnostic change. The latest observed checkpoint is `0xF004` (immediately before `block_device_init()`); the fault is still present, so the root cause is **not fixed yet**. The checkpoint narrows the failure to the early self-test setup/call-return path; do not infer a confirmed stack-overflow cause.
- [x] Removed the duplicate CPL3 marker check and stopped uploading the reproducible ISO/raw image to reduce Actions storage use.
- [ ] Resolve the early ProsenjitFS self-test null instruction-fetch fault, then rerun QEMU and native BIOS tests.
- [ ] GitHub Actions artifact storage quota is still exhausted, so even the reduced diagnostics artifact upload is rejected; this is separate from the QEMU failure and does not itself fail the job because upload uses `continue-on-error`.
- [ ] Desktop runtime remains incomplete: no verified userspace init/service launch path, display/input service, Xorg/Wayland runtime, or XFCE session.

### 2026-10-16 — Follow-up QEMU result (run 38901862775)
- [x] Polled the completed build job [38901862775](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/38901862775) on commit `1210267e73b0c48e8dc9c9692761844bac265b3b`.
- [x] Confirmed desktop script syntax checks, DML unit tests, and ISO build passed on the self-hosted runner.
- [x] Confirmed the boot test still fails before the required IPC/CPL3 milestones. The serial exception report again records diagnostic stage `0xF004`, `RIP=0`, page-fault error code `0x11`, and `CR2=0`.
- [x] Confirmed native BIOS testing was skipped because the ISO QEMU step failed. This run does not establish a successful kernel boot or a working desktop.
- [ ] Next debugging step: isolate the `block_device_init()` call path with instrumentation that does not assume the root cause. The stage is set immediately before the call, so current evidence narrows the failure to that call/return boundary but does not prove which instruction or mechanism caused it.
- [ ] Actions artifact upload still fails because the repository's Actions storage quota is exhausted. This is a separate diagnostic-artifact issue and does not explain the QEMU exception.

### 2026-10-16 — Instrument the block-device initialization boundary
- [x] Added temporary, narrowly scoped checkpoints inside `block_device_init()` only when the ProsenjitFS self-test is at stage `0xF004`: entry (`0xF041`), argument validation (`0xF042`), field initialization (`0xF043`), and immediately before return (`0xF044`).
- [x] Exposed the existing volatile diagnostic stage to the block layer for this temporary trace. Normal block-device calls do not change the diagnostic value.
- [ ] CI must run against these commits before interpreting the new stage. The next QEMU serial diagnostic should distinguish failure before function entry, during field setup, or at the return boundary.
- [ ] This is diagnostic instrumentation, not a claimed fix. Remove the cross-layer trace once the failing instruction/call boundary is established, then rerun both ISO and native BIOS tests.

### 2026-10-16 — QEMU reaches block-init return boundary
- [x] Inspected build run [38902318553](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/38902318553): toolchain, DML tests, and ISO build passed; QEMU boot failed and native BIOS was skipped.
- [x] The diagnostic stage reached `0xF044`, immediately before `block_device_init()` returns. The exception still reports page-fault instruction-fetch error `0x11`, `RIP=0`, and `CR2=0`.
- [x] Added temporary snapshots of the return address and RSP from inside `block_device_init()`, and exception output to report them when the fault occurs in this diagnostic window. Relevant commits: `d1d490df82adfac1d4601172673509bfc6ec0e6f`, `929cb202118dc290a3568220649284c9ecfc7596`, and `b4f3848f6ff1089ec993c511ce218001a2ba0a9a`.
- [ ] The run for commit `d1d490df` also failed at QEMU; it predates the exception-output change, so it cannot reveal the saved return/RSP values. A newer run for commit `b4f3848f` is queued and must be inspected before changing the call/return path.
- [ ] Temporary cross-layer diagnostics must be removed after the failure mechanism is established. Do not call the QEMU issue fixed until all required ISO milestones and native BIOS milestones pass.
- [ ] Desktop runtime remains incomplete; passing DML tests and ISO build do not establish userspace service launch, display/input delivery, or an XFCE session.

### 2026-10-16 — Return-address snapshot follow-up
- [x] Inspected build run [38903052073](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/38903052073): DML tests and ISO build passed; QEMU boot failed; native BIOS was skipped.
- [x] The failure report showed `block_device_init()` reached stage `0xF044`, but the recorded return address was `0x0`; the stack pointer snapshot was `0xD5988`. This is suspicious but not conclusive because the optimized function's frame/return-address capture itself needed validation.
- [x] Added a targeted follow-up: mark `block_device_init()` noinline and compile that function at `O0` for diagnostic reliability, capture entry and pre-return return addresses plus RSP/frame snapshots separately, and print both sets on exception.
- [ ] CI must validate this diagnostic build before deciding whether the return slot is already zero at entry or changes during the function. This is not yet a functional fix.
- [ ] Keep the temporary instrumentation short-lived; once the fault is isolated, remove it and verify ISO and native BIOS boots. Desktop runtime remains incomplete.

### 2026-10-16 — Confirmed caller-return capture is not reliable yet
- [x] Inspected run [38903071895](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/38903071895), commit `b4f3848f`: DML tests and ISO build passed; QEMU boot failed; native BIOS was skipped.
- [x] The exception report still shows `RIP=0`, diagnostic stage `0xF044`, and the previous return-address capture as zero. This run contains the earlier implementation, not the new noinline/O0 entry-versus-exit comparison.
- [x] The refined diagnostic commits `f457fc64`, `dd07dda6`, and `fcce255f` are queued behind the active self-hosted runner job. Avoid adding further commits until those queued runs yield the entry/exit snapshots, to reduce redundant CI queueing.
- [ ] Next decision depends on entry/exit return and frame values from the refined run. No root-cause fix is confirmed; QEMU boot remains failing and desktop runtime remains incomplete.


### 2026-10-16 — Isolate page-fault entry and stop recursive exception reporting
- [x] Latest run `38903470923` confirms the QEMU log repeatedly emits the exception-vector prefix before reporting `RIP=0`; earlier diagnostic snapshots are still all zero, so they do not identify the original call/return fault.
- [x] Assigned page fault (#PF) its own TSS IST3 stack, separate from the double-fault and syscall stacks, to avoid relying on a possibly damaged current stack for first-fault reporting.
- [x] Added a re-entry guard to `exception_dispatch()`: if reporting triggers another exception that reaches the dispatcher, the kernel halts instead of recursively logging and corrupting the same context. The guard is cleared only on the existing recoverable-return paths.
- [ ] CI must verify that these changes assemble, link, and produce a stable first-exception report. This is diagnostic hardening, not a confirmed root-cause fix. QEMU and native BIOS boot remain unverified/failed; desktop runtime is still incomplete.

### 2026-12-20 — Phase 3 DML native-process integration gate audit

- [x] Rechecked PR #796 exact head `d9e318168eb03e2b07c0de361230b4337b24f875`; PR remains Draft/Open and unmerged.
- [x] Exact-head Build/Boot workflow run `50656043533`: architecture/documentation validation, DML desktop tests, and kernel build passed.
- [x] Exact-head Security Architecture workflow run `50656043581`: security architecture contract validation passed.
- [x] Confirmed the ISO QEMU and native BIOS QEMU steps were skipped by changed-path selection. These runs do not prove a kernel boot or DML process execution.
- [x] Traced `tests/dml_cpl3_runtime_smoke.c`: it exercises the DML runtime with mock start/stop callbacks. `scripts/test_dml_user_elf.sh` builds and statically validates a CPL3 ELF, but does not launch it.
- [x] Traced the existing kernel CPL3 bootstrap test: it uses a separate kernel-owned bootstrap entry and is not wired to the DML smoke ELF or native DML backend.
- [x] Rechecked native backend and syscall contracts: `IPC_SEND` returns zero on success; STOP/ACK handling correctly requires that status and keeps cleanup ownership on retryable failures.
- [ ] Add a secure boot fixture/registration path for the DML smoke ELF without bypassing kernel exact-snapshot executable admission or inventing a production trust grant.
- [ ] Prove real `PROCESS_SPAWN V2` execution, child-side control-handle use, STOP/ACK, WAIT/reap, and resource-baseline restoration in QEMU.
- [ ] Establish authenticated package trust-grant provisioning, multi-session isolation, safe suspend/resume, and bounded service supervision.
- [ ] Obtain independent review of the Phase 2 dependency and Phase 3 integration before merge.

**Status:** Phase 3 remains incomplete. Static ELF validation and mock-backed lifecycle tests are not substitutes for a kernel-launched DML process. No QEMU boot or DML runtime pass is claimed from the skipped steps above.


### 2026-12-20 — Wire the DML CPL3 smoke ELF into the kernel VFS spawn harness

- [x] Extended `scripts/test_dml_user_elf.sh` with an optional output path so the exact statically validated ET_EXEC can be retained for the kernel build.
- [x] Updated `scripts/build.sh` to build that DML ELF, convert its immutable bytes into a read-only kernel object, and link it into the kernel image.
- [x] Replaced the scheduler fixture's synthetic kernel-code child image with the embedded DML smoke ELF. The kernel copies the exact ELF bytes without rewriting its entry point.
- [x] The existing VFS scheduler fixture serves those bytes through its test-only trusted provider and exact-snapshot admission path; the public CPL3 spawn request uses the fixture's `/spawn-test.elf` entry.
- [x] Updated the scheduler reap assertion to require the DML smoke program's successful process-exit status (zero), then verify child registry, address-space, thread, and kernel-stack cleanup before releasing the VFS fixture.
- [ ] Exact-head CI must confirm the new embedded-object symbols resolve, kernel links, and both ISO/native boot tests reach the DML CPL3 execution and reap markers.
- [ ] The smoke program still uses mock runtime start/stop callbacks. Native backend child-control IPC, STOP/ACK, authenticated production package trust, multi-session isolation, suspend/resume, and service supervision remain separate gates.

**Status:** This is a real kernel/VFS/CPL3 launch integration step, but it is not yet verified by an exact-head QEMU run. Phase 3 remains incomplete.


### 2026-12-21 — Exact-head DML CPL3 boot verification

- [x] Rechecked PR #796 head `f700b9290a69f16060dd163cb5a5ca93c0a70096`; the PR remains Draft/Open and unmerged.
- [x] Exact-head Build/Boot run [50737743351](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50737743351) completed successfully. DML desktop tests, kernel build, and QEMU ISO boot test passed.
- [x] Exact-head Security Architecture run [50737743379](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/50737743379) completed successfully.
- [x] Inspected the QEMU serial output, not only the workflow conclusion: the DML smoke ELF was admitted and staged through the VFS `PROCESS_SPAWN V2` fixture; its child reached `process_wait`, exited with status zero, and was reaped with process lookup, address-space, thread, and kernel-stack cleanup checks satisfied.
- [x] The same QEMU session also reported the existing CPL3 session-control STOP/ACK, child-exit, and endpoint-close test as passed. This is useful kernel/ABI evidence, but it must not be represented as proof that `dml_native_backend.c` itself drove the complete start/stop transaction.
- [ ] The DML smoke runtime's start/stop callbacks are still mocks. The native backend's full real-kernel `IPC_CREATE -> PROCESS_SPAWN V2 -> STOP/ACK -> PROCESS_WAIT -> HANDLE_CLOSE` path still needs a dedicated CPL3 integration test using the backend API itself.
- [ ] Native BIOS QEMU boot was skipped by the exact-head workflow selection; it remains unverified.
- [ ] Authenticated package trust provisioning, multi-session isolation, safe suspend/resume, bounded service supervision, and independent review remain open.

**Status:** The DML ELF's VFS-backed CPL3 launch and successful reap are now QEMU-verified at this exact head. This does not complete Phase 3 or close the native-backend integration and production trust gates.

### 2026-12-21 — Native DML backend QEMU failure and scheduler correction

- [x] Inspected exact-head Build/Boot run 50863706111 at predecessor 65b3545b9f9ee8bb2c3f5271288940bf116f47c5. Host DML tests and kernel build passed; QEMU ISO did not.
- [x] QEMU serial log confirmed the embedded DML smoke ELF was admitted and staged through VFS PROCESS_SPAWN V2, then reported that the scheduler child had not exited before reaper handoff. QEMU ended with timeout status 124 and the required milestone was missing.
- [x] Added a bounded explicit scheduler handoff before the child-exit assertion in commit 13e5ae67016f2a99e32e44a3847d6710a86bac97. This addresses the observed READY child not being scheduled while CPL3 timer preemption is disabled.
- [x] Recorded the failure and unverified correction in DML-SESSION-RUNTIME-STATUS.md.
- [ ] Exact-head CI/QEMU must verify this correction. No workflow run was returned for commit 13e5ae6 when checked; no native-backend runtime pass is claimed.
- [ ] After QEMU passes, inspect serial markers for native backend IPC_CREATE, V2 spawn, STOP/ACK, wait/reap, endpoint close, and resource-baseline restoration.
- [ ] Native BIOS boot, authenticated production package trust provisioning, multi-session isolation, safe suspend/resume, bounded service supervision, and independent review remain open.

**Status:** Phase 3 remains incomplete. Keep PR #796 Draft/Open and unmerged.


### 2026-12-21 — Exact-head QEMU scheduler-handoff failure (b6fbe50)

- [x] Rechecked exact-head Build/Boot run 50865219523: failed at QEMU ISO boot; Security Architecture run 50865219805 passed.
- [x] Confirmed host DML tests, architecture/documentation checks, timer IRQ checks, exFAT formatter verification, and kernel build passed.
- [x] Inspected QEMU serial output: VFS PROCESS_SPAWN V2 admitted/staged the embedded DML smoke ELF; existing CPL3 IPC/EVENT, PROCESS_SPAWN validation, and PROCESS_TERMINATE/PROCESS_WAIT/REAP tests passed.
- [x] Recorded that the required `bootstrap process threads retired; clean scheduler handoff ready` milestone was missing and QEMU timed out (124). Native BIOS QEMU was skipped.
- [ ] Diagnose why the bounded scheduler handoff in `user_mode_test_complete()` does not reach the required bootstrap continuation; trace the DML child IPC_CREATE/syscall/yield path and the bootstrap/reaper continuation ordering.
- [ ] Do not claim DML native-backend STOP/ACK, child exit, or cleanup success until explicit serial milestones confirm them.
- [ ] Native BIOS boot, authenticated production trust provisioning, multi-session isolation, safe suspend/resume, bounded service supervision, and independent review remain open.

**Status:** Phase 3 remains incomplete. PR #796 remains Draft/Open and unmerged.
