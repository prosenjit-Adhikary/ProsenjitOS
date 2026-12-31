# Native Process User ABI Gate

Status: partial implementation. Native spawn ID 17, owner-bound cleanup retry ID 18, and direct-child force-terminate ID 19 are implemented on stacked user-ABI branches; exact-head Build/Boot and Security validation are pending. ID 16 remains nonblocking. No blocking wait or graceful process-tree termination is implemented.

## Source audit (2026-12-09)

The current native launch chain is deliberately kernel-internal:

- `process_spawn_path_owned()` resolves a path from the active caller's retained root mount, checks execute access, stages a bounded stable snapshot, performs exact-byte admission, and delegates to the owned spawn transaction.
- `process_spawn_owned()` publishes the child only after its kernel-side construction and scheduler admission succeed.
- `process_exit()` commits a process to ZOMBIE only after thread termination succeeds.
- `process_wait()` is a synchronous kernel API. It returns `-2` while the child is not yet ZOMBIE; it does not block or register a waiter. On a ZOMBIE child it performs preflight and destructive reap under the current UP IRQ-exclusion transaction.
- The public ABI exposes process exit (ID 8), nonblocking direct-child wait/reap (ID 16), bounded path spawn (ID 17), owner-bound spawn-cleanup retry (ID 18), and parent-authorized direct-child force-terminate (ID 19). ID 16 still returns `EAGAIN` for a live child; no blocking wait queue or graceful process-tree termination exists.
- `copy_from_user()` and `copy_to_user()` validate ranges and recover from faults, but they do not pin user pages across a later asynchronous operation.
- `thread_terminate_process()` is a kernel lifecycle operation, not a parent-authorized userspace terminate contract.

These boundaries were checked in PR #758's current source: `kernel/process.c`, `kernel/syscall.c`, `include/abi/syscall.h`, `kernel/usercopy.c`, and `kernel/include/thread.h`.

## Non-negotiable ABI requirements

1. **Versioning and number allocation:** reserve new syscall IDs only after checking the complete shared ABI and policy-bit layout. Never reuse IDs 1–8 or add a number without updating the per-process syscall policy mask and ABI tests.
2. **Path and vector usercopy:** copy the path and every argv/envp string into bounded kernel-owned storage before VFS lookup or process creation. Bound path length, vector count, each string, aggregate bytes, arithmetic, canonical user range, and NUL termination. Never pass user pointers or user-owned vector arrays into the kernel spawn implementation.
3. **Caller authority:** derive the parent from `process_current()`; do not accept a parent pointer or PID supplied by the caller. The path launcher must continue to use the caller's retained root mount and execute authorization.
4. **Executable trust:** preserve exact-byte digest admission. A path, filename, caller-provided digest, mutable metadata flag, or UNKNOWN filesystem provider must never grant trust. No production DML adapter may use this ABI until an authenticated trust source admits the executable.
5. **PID publication:** define whether successful spawn returns a PID directly or through a user buffer. If a user output buffer is used, its fault/unmap race must not leave a published child whose PID was never delivered. Prefer a return convention that avoids fallible post-publication copy-out, subject to the syscall register ABI audit.
6. **Blocking wait:** do not implement userspace wait by spinning on the current `process_wait() == -2` result. Add a parent-child wait registration and scheduler block/wake protocol. Child exit must publish ZOMBIE and wake the correct parent waiter exactly once. Registration must close the check-then-sleep lost-wakeup window.
7. **Wait/reap transaction:** validate parent-child ownership before sleeping and again before reap. Define how exit status reaches userspace without losing it on a copy-out fault. A failed copy-out must not reap the child or discard its status. Do not hold IRQ exclusion or owner locks while copying arbitrary user memory or sleeping.
8. **Authorized termination:** define a separate parent-authorized graceful-stop/termination policy, including self-termination restrictions, child ownership, capability checks, and race behavior with exit/wait. Do not expose `thread_terminate_process()` directly as a syscall.
9. **Failure and concurrency:** specify duplicate wait, duplicate exit, PID exhaustion/reuse, child already exited, parent exit with live children, cancellation, timeout, and cleanup retry. Current process/scheduler lifecycle is UP-oriented; no SMP or concurrent lifecycle guarantee may be claimed.
10. **CPL3 verification:** add end-to-end tests for invalid/unmapped pointers, unterminated/oversized path and vectors, denied execute permission, UNKNOWN trust, successful spawn/argv/envp, child exit, blocking wait, exactly-once reap, unauthorized termination, and resource baselines.

## Required implementation sequence

1. Finish and validate the current internal VFS path-spawn transaction (PR #758).
2. Design and implement the parent-child wait queue plus lost-wakeup-safe scheduler integration; test wake-before-block, wake-after-block, duplicate waiter, parent teardown, and exactly-once reap.
3. Specify the stable syscall register convention and error namespace; update the ABI header and policy mask. **Implemented in the user-ABI branch; exact-head validation pending.**
4. Implement bounded usercopy staging and a transactional public spawn entry point. **Implemented in the user-ABI branch; exact-head validation pending.**
5. Implement blocking wait and safe status delivery/reap semantics.
6. Implement authorized termination only after its process/object ownership and race contract is reviewed.
7. Add CPL3 regressions and run exact-head warnings-as-errors, Security Architecture, ISO QEMU, and native BIOS QEMU.

## DML integration gate

PR #772 may continue developing its backend-neutral orchestration and tests. Public spawn ID 17 and synchronous direct-child force-stop ID 19 now exist on stacked branches; ID 16 can reap the resulting ZOMBIE without polling a live child. A production native adapter remains blocked by the lack of a production executable trust root for UNKNOWN filesystem providers, no graceful/process-tree shutdown semantics, and the absence of a successful real CPL3 spawn through the DML adapter. Do not wire a mock backend into boot and do not claim Xfce/KDE launch support before real adapter and display/input integration are validated.


## Syscall register and usercopy audit — 2026-12-09

The entry/dispatch path was checked directly in `kernel/idt.asm`,
`kernel/syscall.c`, `kernel/usercopy.c`, and `kernel/usercopy.asm`.

### Existing register contract

- `RAX` carries the syscall number on entry and the result on return.
- The saved GPR frame passed by `isr128` is ordered
  `RAX,RBX,RCX,RDX,RSI,RDI,RBP,R8,R9,R10,R11,R12,R13,R14,R15`.
- Therefore the dispatcher's current indices are `registers[5] = RDI`,
  `registers[4] = RSI`, `registers[3] = RDX`, `registers[2] = RCX`,
  `registers[7] = R8`, and `registers[8] = R9`.
- PR #773's ID 16 mapping (RDI=direct-child PID, RSI=status pointer) matches
  the actual entry frame. Future ABI work must use this mapping and must not
  assume the System V function-call argument order is already represented by
  the C array indices.

### Usercopy boundary and wait/reap issue

- `copy_from_user()` and `copy_to_user()` first validate the complete range,
  then call fault-recovering assembly. They do not pin pages or retain a
  mapping against later unmap/remap.
- `kernel/usercopy.asm` disables local interrupts for the byte-copy loop and
  uses global fault-recovery state. This is a single-CPU mechanism, not a
  per-CPU/SMP-safe usercopy implementation.
- The current PR #773 `process_wait_internal()` enters `process_irq_save()`
  before child lookup/preflight and keeps IRQ exclusion active across
  `copy_to_user()`, thread reap, resource release and unregister. That
  preserves its current UP transaction, but it means arbitrary usercopy is
  performed inside the lifecycle critical section. This must not be copied
  into a future blocking wait path or described as a general lock-safe pattern.
- Before blocking wait or SMP support, introduce a reviewed output-memory
  lifetime strategy (for example, explicit page pinning plus a two-phase
  child wait/reap claim). A mere range validation before sleeping is not
  sufficient. A mere copy-out outside the lifecycle guard is also insufficient
  unless the child object and single-consumer wait claim remain stable across
  the copy and final reap revalidation.
- Preserve the existing retry guarantee: an invalid status destination must
  never consume the zombie or lose its exit status.

### Safe ABI design direction (not an ABI allocation)

- Keep syscall number in RAX and use the verified RDI/RSI/RDX/RCX/R8/R9
  argument slots.
- A future spawn syscall should return the PID directly in RAX after the
  complete child publication transaction. Do not publish a child and then
  perform a fallible PID copy-out to userspace.
- Path and argv/envp inputs must be copied into bounded kernel-owned storage
  before any VFS operation. Derive parent and inherited authority only from
  `process_current()`; never accept a parent PID, process pointer, security
  level, or caller-supplied digest as authority.
- No syscall number is reserved by this section. Allocate an ID only after
  checking all shared ABI consumers, policy masks, syscall tests and current
  open branches.
- Do not expose raw process/thread kill primitives. A future terminate
  operation needs its own parent/child or capability authority, graceful-stop
  semantics, and race handling with exit and wait.

This section is an audit/design clarification only. It adds no syscall,
does not change ID 16's nonblocking behavior, and does not claim page pinning,
blocking wait, or userspace termination exists.


## Public native spawn ABI v1 implementation checkpoint — 2026-12-09

- Added `PROSENJIT_SYS_PROCESS_SPAWN` (ID 17). RDI points to a versioned, pointer-free `prosenjit_process_spawn_request_v1`; PID is returned directly in RAX only after the owned VFS path-spawn transaction succeeds. RDX returns an opaque cleanup token when provider close/mount-release cleanup remains pending.
- The request uses bounded offsets into one copied blob, not nested user pointers. The kernel copies the complete request into kernel-owned memory before parsing the path, argv and envp; counts, offsets, NUL termination, path form, aggregate argument bytes, reserved fields and request size are checked before VFS lookup.
- Added `PROSENJIT_SYS_PROCESS_SPAWN_CLEANUP_RETRY` (ID 18). Retry tokens are bound to the parent PID that created them; another process cannot release the owner's staging resources. A process with pending staging cleanup cannot commit exit until it retries cleanup.
- Added request-contract tests for valid input, wrong ABI version, header overlap, excessive argument count, invalid user pointer, and owner-mismatch cleanup. Added syscall policy-mask and CPL0-denial tests for IDs 10 and 11.
- Exact-head Build/Boot and Security runs for PR #776 passed at commit `9a70c3537238192196c35120d0b936fdd2aefbed`; the kernel request-contract tests pass. CPL3 negative validation for ID 17 now passes (wrong ABI version -> EINVAL; invalid nonzero user pointer -> EFAULT). A successful CPL3 spawn and cleanup-token retry remain unverified.
- ID 16 remains polling-only. ID 19 is now the parent-authorized synchronous direct-child force-stop operation; it is not a graceful shutdown or process-tree kill. No blocking wait, generic wait queue, page pinning, persistent executable trust root, or SMP lifecycle guarantee is added. FatFs/ProsenjitFS UNKNOWN trust remains fail-closed.


## Parent-authorized direct-child termination ABI checkpoint — 2026-12-09

- Added syscall ID 19: RDI is a direct-child PID and RSI is the signed exit status. The caller must be the active parent process; self-termination and non-child PIDs are rejected.
- The operation is synchronous and forceful: it reuses `process_exit()` so the existing IPC waiter, thread termination, stack/CR3 preflight and ZOMBIE publication rules remain authoritative. Repeating the request for an already-ZOMBIE direct child is idempotent.
- A child that still owns child processes is rejected with `EBUSY`; this syscall does not recursively kill a process tree and does not provide graceful application shutdown. After successful termination, the parent uses ID 16 to copy the exit status and reap the ZOMBIE.
- Added kernel lifecycle regressions for self-termination rejection, missing child, unrelated parent rejection, successful direct-child termination, idempotent repeat, and final wait/reap. Added syscall policy-mask and CPL0-denial checks.
- Kernel helper-level lifecycle, policy-mask and CPL0-denial regressions passed. The follow-up CPL3 test also passed exact-head Build/Boot run `48369482563` and Security Architecture run `48369482711` at commit `2bd8ccf303bf447c380fe1925dadb0ec68c38e86`: the bootstrap parent queues a READY child, calls ID 19, then ID 16 and validates copied exit status 73. Both ISO QEMU and Native BIOS QEMU emitted the required CPL3 syscall milestone before the harness timeout. This remains UP-only and does not claim concurrent/SMP lifecycle safety.


## CPL3 direct-child termination + wait syscall regression — 2026-12-09

- The boot fixture queues a finite READY child while the bootstrap parent is still the running thread, with local timer interrupts disabled so the child cannot race ahead and exit naturally.
- The child PID is copied into the parent's private user test page. The CPL3 assembly test calls syscall ID 19 with exit status 73, then syscall ID 16 with a writable status-output pointer; it verifies success and the copied status value.
- The kernel completion path additionally verifies that the child process and owned-thread lookup are both gone after the user-mode wait/reap sequence.
- Exact-head Build/Boot run `48369482563` and Security Architecture run `48369482711` passed at `2bd8ccf303bf447c380fe1925dadb0ec68c38e86`. The ISO and Native BIOS QEMU logs both contain the explicit CPL3 terminate/wait/reap success marker. This validates the public terminate/wait syscall path, not CPL3 spawn ID 17.


## CPL3 process-spawn syscall validation — 2026-12-09

- The bootstrap fixture now copies a complete bounded request blob with a deliberately unsupported ABI version into the parent user page. The CPL3 assembly calls PROCESS_SPAWN ID 17 and requires EINVAL.
- It then calls ID 17 with a nonzero pointer outside the user address space and requires EFAULT, proving the syscall's bounded usercopy failure path.
- Exact-head Build/Boot run `48376849531` and Security Architecture run `48376849783` passed at `557311383dd9ecbaf462a5b676b6c644a175e187`. ISO QEMU and Native BIOS QEMU both emitted the CPL3 spawn-validation marker and the terminate/wait/reap marker before their configured timeout.
- This is negative ABI/usercopy validation only. It does not prove successful VFS-backed CPL3 spawn, provider cleanup retry ID 18, executable trust provisioning, or DML desktop launch.


## CPL3 execution of the public VFS PROCESS_SPAWN child — 2026-12-31

- Extended the existing #777 descendant test rather than adding another spawn implementation. The public CPL3 PROCESS_SPAWN ID 17 child is no longer immediately terminated before it runs.
- The parent stores the returned PID, completes the CPL3 ABI checks, and returns through USER_TEST_COMPLETE. The kernel completion path verifies the child is still a published READY process with its own READY user-frame thread.
- The queued child is then selected by the scheduler and executes the actual ELF entry at CPL3. Its entry validates the initial register/stack contract, argc, both argv strings, argv terminator, envp string and envp terminator before exiting with status 37. Any mismatch exits with status 99 and fails the worker assertion.
- The kernel reaper waits for and reaps both the existing kernel-internal VFS-path child and the distinct public-ABI-spawned child. It verifies status 37, PID/thread registry removal, and then releases the VFS fixture mount/provider.
- The Build/Boot workflow now requires the explicit successful public-spawn child execution + argv/envp + exit/wait/reap marker in both ISO QEMU and Native BIOS QEMU.
- This is still a synthetic kernel-owned trusted VFS provider regression. It does not provision a production application publisher key or authorize FatFs/ProsenjitFS UNKNOWN metadata. Process lifecycle remains UP-only; CPL3 timer preemption and SMP launch safety are not claimed.
- Exact-head Build/Boot and Security Architecture results must be checked after this source change; no pass is claimed by this commit alone.


## CPL3 PROCESS_SPAWN cleanup-token retry — 2026-12-31

- The synthetic kernel-owned trusted VFS provider now injects exactly one close failure immediately before CPL3 enters its spawn test.
- The first valid public PROCESS_SPAWN ID 17 request must return EIO, no PID, and a nonzero opaque cleanup token in RDX. The parent first flips one token bit and invokes PROCESS_SPAWN_CLEANUP_RETRY ID 18; this unknown/stale token must return EINVAL (the VFS ESTALE mapping) without consuming the real token. The parent then invokes ID 18 with the original owner-bound token and requires success. The kernel lifecycle self-test separately verifies that a token owned by another PID returns EPERM.
- The exact same request is retried only after ID 18 releases the retained provider snapshot and mount reference. The second ID 17 call must return a valid PID and a zero cleanup token; that child then executes at CPL3, validates argv/envp, exits 37, and is waited/reaped.
- ISO and Native BIOS QEMU now require a dedicated ID 18 cleanup-token retry marker as well as the end-to-end child execution marker.
- This test does not authorize a production provider or create an application trust root. The fixture remains synthetic; production publisher trust and SMP lifecycle safety remain separate gates. Exact-head CI is required before claiming runtime acceptance.


## Static ELF unsupported-segment regression coverage — 2026-12-31

The ELF validation self-test now checks explicit fail-closed rejection of PT_DYNAMIC, PT_INTERP, and PT_TLS with PROS_ELF_ENOTSUP. This protects the documented static ELF64 ET_EXEC-only loader boundary; it does not imply dynamic linking, an interpreter, or TLS support.


## CPL3 cleanup retry syscall policy correction — 2026-12-31

The ISO QEMU trace exposed that the test-only CPL3 parent was granted PROCESS_SPAWN (ID 17) but not PROCESS_SPAWN_CLEANUP_RETRY (ID 18). That caused the retry syscall to be rejected by the generic syscall policy gate before owner-token validation. The test fixture now grants exactly IDs 17 and 18 and verifies both bits are present; this is a kernel-owned boot-test policy grant, not a general userspace privilege expansion.


## Cleanup-token replay regression — 2026-12-31

The CPL3 fixture now retries a successfully consumed ID 18 token a second time and requires EINVAL (stale token). The same request is then retried through ID 17 and must publish the runnable child. ISO and Native BIOS QEMU both require a dedicated token-replay rejection marker. Kernel self-tests separately cover owner-mismatch EPERM.
