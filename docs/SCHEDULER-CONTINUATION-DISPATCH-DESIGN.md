# Scheduler Continuation Dispatch — Design Gate

Status: Stage 1 continuation-state bookkeeping and Stage 2 mode-safe shared-runqueue candidate filtering are implemented; a single unified CR3/TSS/restore transaction is NOT implemented.

## Exact source baseline

- Repository: `prosenjit-Adhikary/ProsenjitOS`
- PR: #767, `phase2/windows-waitability-contract-20261205`
- Initial audit head: `1f7e3fc29db45b82442d2fd8244743cccc6557d0`
- Follow-up source audit head: `5ee20b2599314aeb58615c14a858a80c9eff0b4d`
- PR remains Draft/Open/Unmerged.
- The first-run stack-alias repair is present at this head: the seven-qword cooperative image occupies `[stack_top - 56, stack_top)`; the 160-byte IRET image occupies `[stack_top - 216, stack_top - 56)`; the synthesized kernel IRET frame keeps `user_rsp = stack_top`. The dedicated source/host regression is wired into Build/Boot.

## Source facts and dispatch hazard

1. `struct pros_thread` now has a separate `continuation_kind` discriminator after the assembly-sensitive context prefix. Stage 1 tracks first-run cooperative ownership, first-run IRET construction, saved IRET ownership, and retired state. The assembly cooperative save/restore boundary publishes COOPERATIVE for the outgoing and incoming thread; it also clears the consumed IRET frame pointer and privilege tag. The trampoline asserts that first entry arrived through either a cooperative restore or a validated IRET restore.
2. `thread_schedule()` selects only FIRST_RUN_COOPERATIVE or COOPERATIVE continuations. `thread_schedule_interrupt()` selects only INTERRUPT_FRAME continuations or FIRST_RUN_COOPERATIVE candidates it converts to IRET. Both use a shared bounded queue scanner that rotates valid-but-incompatible candidates to the tail and quarantines READY entries with invalid continuation/payload combinations. `thread_schedule_preempt()` calls the cooperative scheduler and then invokes `thread_context_switch(prev, current_thread)` when the selected thread changes.
3. `thread_schedule_interrupt()` uses the shared scanner in INTERRUPT mode and returns either a saved `interrupt_frame` or a synthesized first-run IRET frame. Its caller in `kernel/idt.asm` restores GPRs and executes `iretq`.
4. `thread_capture_and_retry_wait_frame()` now publishes the IRET frame pointer, privilege tag, and `INTERRUPT_FRAME` continuation kind together. The frame kind still describes KERNEL/USER selector class; it is not the restore-mechanism discriminator.
5. A newly initialized thread has a cooperative startup image in `context.rsp`. The interrupt scheduler may instead synthesize an IRET startup image for that same thread. The non-overlapping stack layout prevents memory corruption, but it does not by itself decide which image is authoritative.
6. The run queue is shared by both scheduler paths. Therefore, merely checking whether `interrupt_frame` is non-NULL is not a complete dispatch contract: a stale/non-authoritative frame can coexist with a valid cooperative context, and a NULL frame can mean first-run cooperative state or a malformed/missing IRET state depending on the dispatch path.

## Required authoritative state

Introduce a separate continuation discriminator, distinct from `interrupt_frame_kind`:

- `NONE`: no resumable continuation; allowed only for explicitly NEW/DEAD or fully detached transitional states.
- `FIRST_RUN_COOPERATIVE`: initial seven-qword `context.rsp` image is authoritative.
- `FIRST_RUN_IRET`: no saved IRET frame exists yet; the interrupt scheduler owns construction of the first kernel IRET image in the reserved lower range.
- `COOPERATIVE`: `context.rsp` is the authoritative suspended continuation.
- `INTERRUPT_FRAME`: `interrupt_frame` plus `interrupt_frame_kind` is the authoritative continuation.

The discriminator and the associated continuation payload must be published/consumed as one IRQ-excluded scheduler transaction on this UP kernel. Do not overload `interrupt_frame_kind`: KERNEL/USER describes privilege/selector validation, not restore mechanism.

## State transitions

- Successful initialization: `NONE -> FIRST_RUN_COOPERATIVE` (implemented).
- Cooperative first entry: `FIRST_RUN_COOPERATIVE -> COOPERATIVE` at the actual assembly restore boundary (implemented; the trampoline validates it).
- Cooperative suspension: save `context.rsp`, clear any consumed IRET payload/tag, and publish `COOPERATIVE` at the assembly boundary (implemented).
- Interrupt scheduler's first-run conversion: `FIRST_RUN_COOPERATIVE -> FIRST_RUN_IRET -> INTERRUPT_FRAME` while it constructs the synthesized IRET image. Candidate selection is mode-filtered and incompatible continuations remain queued (implemented). The cooperative startup image remains untouched.
- User-frame construction: publish `INTERRUPT_FRAME` with USER frame and its payload atomically before making the thread runnable (implemented).
- Timer/syscall capture: publish the captured frame and `INTERRUPT_FRAME` together (implemented).
- IRET resume: the interrupt scheduler consumes only `INTERRUPT_FRAME` or converts an unstarted `FIRST_RUN_COOPERATIVE`; it never treats a saved `COOPERATIVE` stack as an IRET frame (implemented).
- Reap/reset: require no queued/running continuation and transition to `NONE` only after all scheduler references are retired (retirement checks/clears implemented for process/kernel reap and self-test reset).

A transition must never leave both restore paths independently eligible. Failed enqueue, CR3 switch, TSS RSP0 activation, invalid frame, or rollback must restore the prior authoritative continuation and queue/state tuple exactly.

## Unified dispatch contract

The scheduler must select a candidate once, validate its authoritative continuation, perform the address-space/TSS transaction, and return an explicit restore decision to the low-level switch boundary:

- Cooperative restore: load the saved cooperative stack/context and return through the cooperative ABI.
- IRET restore: load the complete saved/synthesized interrupt frame, restore all GPRs, and finish with `iretq`.

No caller may infer the restore mechanism from a nullable pointer, current interrupt source, or frame selector class. The selected continuation kind must travel explicitly to the assembly boundary. Keep the existing low-level restore routines separate if that is the safest implementation; unify selection and ownership, not necessarily the machine instructions.

The current mode-specific entry points now fail closed on incompatible continuations by rotating them to the queue tail; they do not reinterpret an IRET frame as a cooperative stack or vice versa. The remaining gap is a single shared activation/rollback transaction and an explicit restore-decision object crossing the low-level boundary.

## Required regression matrix

- First-run cooperative kernel thread through the cooperative path.
- First-run cooperative-origin thread converted to first-run IRET and resumed by IRET.
- First-run user thread with a validated USER IRET frame.
- Cooperative -> timer/syscall capture -> IRET restore -> subsequent continuation capture.
- IRET -> preemption -> IRET restore with all GPRs, RFLAGS, CPL0/CPL3 tail, and TSS RSP0 intact.
- Repeated mixed-thread scheduling through one shared run queue; assert every thread resumes only through its tagged path.
- Enqueue failure and retry preserve the original continuation discriminator and payload.
- CR3 switch and TSS RSP0 activation failure roll back queue membership, current thread, process, and continuation ownership.
- Invalid/mistagged frame, no-successor/idle, process exit, and reap/reset reject stale or ambiguous continuation state.
- Stack canaries, lower guard, cooperative startup image, and IRET target RSP remain intact.

## Validation and scope

Stage 2 adds mode-safe candidate filtering and cooperative assembly state publication. It prevents either legacy scheduler entry point from consuming a continuation owned by the other restore path, but it still does not unify CR3/TSS activation/rollback or provide one explicit restore-decision object to assembly. Exact-head validation on `577aa2f26fa74b3498a59d7893000fc7bf87174c` passed Security Architecture (run 13395) and Build/Boot (run 13908), including warnings-as-errors kernel build, timer/IRQ source invariants, ProsenjitFS diagnostics, exFAT formatter, ISO QEMU boot, and Native BIOS QEMU boot. SMP and physical-hardware validation remain separate gates.


## Follow-up lifecycle and boot-test audit (2026-12-09)

The follow-up audit re-fetched the exact PR head `5ee20b2599314aeb58615c14a858a80c9eff0b4d` and inspected the complete relevant lifecycle paths in `kernel/thread.c`, the thread structure, the assembly restore boundary, and scheduler self-test call sites in `kernel/kernel.c`.

Additional confirmed constraints:

1. `thread_initialize()` constructs the seven-qword cooperative startup image for every new thread and initializes the interrupt-frame pointer/tag to NONE. This is the actual first-run source state.
2. `thread_build_initial_user_frame()` publishes a USER IRET frame into per-thread storage while the thread is NEW, or during a narrowly validated current-thread boot handoff. It currently does not publish any separate restore-mechanism state. The current-boot-handoff case matters: the CPL3 bootstrap thread first enters through its cooperative kernel trampoline, then transitions to user mode.
3. `thread_bootstrap()` is the common cooperative trampoline and marks the thread DEAD only after its entry function returns. A real cooperative first entry therefore has a distinct transition point from a scheduler-only candidate selection.
4. Boot self-tests call `thread_schedule()` repeatedly to validate queue, CR3 and TSS behavior without necessarily executing `thread_context_switch()` between every selection. The CPL3 bootstrap path also calls `thread_schedule()` to select the bootstrap thread, then separately invokes `thread_context_switch(0, ...)`. Therefore a continuation discriminator must not be advanced merely because `thread_schedule()` selected a candidate; the actual restore boundary or trampoline must own that transition.
5. `thread_schedule_interrupt()` currently has three distinct candidate cases that must be represented explicitly: a saved kernel/user interrupt frame; a first-run kernel thread for which it synthesizes an IRET frame below the cooperative startup image; and a user thread whose first USER frame was prebuilt in `user_interrupt_frame_storage`.
6. The interrupt path captures a live predecessor frame before candidate selection, including copying CPL3 frames into stable per-thread storage. That capture can supersede a previously cooperative continuation only after the current interrupt frame is validated and ownership is established. A failed successor enqueue or CR3/TSS transaction must preserve the captured predecessor frame as the continuation to return through.
7. Process termination, invalid-frame quarantine, process/kernel reap, and `thread_manager_selftest_reset()` all clear or retire interrupt-frame payloads. Any new discriminator must be cleared in the same IRQ-excluded transaction and reap/reset preflight must reject impossible combinations (for example, a dead thread still tagged as runnable through an IRET continuation).
8. Existing kernel self-tests directly construct synthetic USER frames and manually clear/set `interrupt_frame` fields. Those fixtures must be updated to set the new discriminator explicitly; otherwise they will stop testing the intended path or accidentally pass with an invalid default state.

### Revised implementation sequencing

Do not implement a discriminator as an isolated field-only patch. The safe order is:

- Add the enum and append the field after the existing assembly-sensitive prefix (the asserted `context.rsp=88` and `context.rflags=104` offsets must remain unchanged).
- Add pure invariant helpers that validate state/payload combinations without mutating queue or thread state.
- Wire initialization, initial USER-frame construction, live frame capture, invalid-frame quarantine, termination, process/kernel reap, and self-test reset as atomic state/payload updates under the existing IRQ exclusion discipline.
- Make cooperative and interrupt selection reject candidates whose continuation is owned by the other restore path. Do not mark a candidate as actually resumed at selection time.
- Introduce an explicit restore decision at the low-level boundary and only then advance first-run/continuation state. Preserve the special cooperative-to-CPL3 bootstrap handoff.
- Update boot self-test fixtures and add mixed-runqueue, rollback, repeated-resume, and first-run-conversion tests before enabling both paths against the same queue.

The original follow-up audit was documentation-only. Subsequent Stage 1 implementation is recorded below; it is not a unified dispatcher or a production mixed-scheduler fix.


## 2026-12-09 — Stage 1 continuation discriminator and lifecycle bookkeeping

Implemented on PR #767 branch `phase2/windows-waitability-contract-20261205`:

- Added `enum pros_thread_continuation_kind` with `NONE`, `FIRST_RUN_COOPERATIVE`, `FIRST_RUN_IRET`, `COOPERATIVE`, and `INTERRUPT_FRAME`.
- Added `pros_thread.continuation_kind` immediately after `context`; compile-time assertions retain `context.rsp=88`, `context.rflags=104`, and assert the new discriminator offset is 112.
- Successful thread initialization publishes `FIRST_RUN_COOPERATIVE`; NEW-thread initial USER-frame construction requires that initial state and publishes `INTERRUPT_FRAME`.
- Timer/syscall frame capture publishes `INTERRUPT_FRAME` with the captured pointer and KERNEL/USER tag. First-run kernel IRET synthesis records the transient `FIRST_RUN_IRET` state before publishing the completed frame as `INTERRUPT_FRAME`.
- Invalid-frame quarantine, capture failure, thread return, process termination, process/kernel reap, and self-test reset clear frame payload/tag and set `NONE`.
- Process termination and reap preflights reject dead threads with a non-NONE continuation and reject live frame/tag/discriminator mismatches. Synthetic boot fixtures were updated to tag their intended frame ownership explicitly.

Source commits: header `9e6812b1f3f935613466f560fbd1cd9c6db53fdc`; lifecycle `3512ee804cc4c0dbce7863a7c014fa901225b5d3`; kernel fixtures `abe0cd593c32c7f1295c5d23fa651008fe5ef2c9`; lifecycle hardening `ac1a47aa1fa38c709e1ecca5daef9fae91db273f`; test fixture cleanup `88389d69e184d19dd30921e6f7740eba131a609c`; scheduler fixture `3fc03f66d1d5bcbd9f7e3ff4bf6c7006d9a92679`; first-run validation `8833398dbff8a8f31cb9a4738ef70d22130fba55`; kernel reap guard `8c7c3c78c402ee8042d665c683df7c2ed7ccc9e6`.

Not implemented in Stage 1: cooperative save/restore publication of `COOPERATIVE`, candidate filtering across the shared run queue, a unified selection/CR3/TSS transaction, explicit assembly restore decisions, and mixed-path rollback regressions. No scheduler C/assembly restore behavior has been changed to claim those guarantees. Exact-head CI for the final implementation head remains a required gate.


## 2026-12-09 — Stage 2 mode-safe shared-runqueue dispatch

- Added a bounded shared-runqueue scanner parameterized by COOPERATIVE or INTERRUPT restore path. It snapshots the queue length, rotates valid-but-incompatible candidates to the tail without consuming the public enqueue-failure hook, and quarantines READY candidates whose continuation discriminator/payload pair is invalid.
- Cooperative selection accepts FIRST_RUN_COOPERATIVE and COOPERATIVE only. Interrupt selection accepts INTERRUPT_FRAME and FIRST_RUN_COOPERATIVE (the latter is converted to a synthesized IRET frame). A saved COOPERATIVE continuation is never synthesized as an IRET frame; a saved INTERRUPT_FRAME is never passed to the cooperative stack restore.
- The cooperative assembly switch now disables interrupts after preserving the outgoing RFLAGS image, saves the outgoing stack, clears the consumed IRET pointer/tag, publishes COOPERATIVE for the outgoing thread, and publishes COOPERATIVE for the incoming thread before restoring its stack. Compile-time ABI assertions pin context.rsp=88, context.rflags=104, continuation_kind=112, interrupt_frame=120, interrupt_frame_kind=288.
- `thread_bootstrap()` rejects entry unless the assembly/IRET path has published COOPERATIVE or INTERRUPT_FRAME. The CPL3 bootstrap self-test asserts the cooperative first-dispatch transition. Kernel self-tests cover continuation-mode compatibility and a mixed queue where the cooperative path skips an IRET head candidate and the interrupt path then selects it. The timer/IRQ source regression script now checks the continuation/assembly contract.
- Exact-head validation on `577aa2f26fa74b3498a59d7893000fc7bf87174c`: Security Architecture run 13395 SUCCESS; Build/Boot run 13908 SUCCESS. Build/Boot included warnings-as-errors kernel build, timer/IRQ assembly invariants, ProsenjitFS block-init diagnostics, exFAT formatter, ISO QEMU boot and Native BIOS QEMU boot.
- Remaining: factor the duplicated address-space/TSS activation and rollback into one transaction; return an explicit restore decision to the low-level boundary rather than relying solely on mode-specific entrypoints; harden saved-frame pointer ownership at candidate dispatch; add repeated mixed-path and rollback regressions; then rerun exact-head CI. PR #767 remains Draft/Open/Unmerged.


## 2026-12-09 — Saved IRET backing-store ownership validation

- Code commit: `00b4b09fed57763d4b1b97bb248b39e9c6b230b0`.
- Added a saved-frame ownership predicate distinct from live interrupt-entry validation. A persisted CPL3 frame must point exactly to the thread's embedded `user_interrupt_frame_storage`; a persisted CPL0 frame must fit wholly within that thread's guarded kernel stack.
- Applied the ownership predicate to the continuation payload gate used by shared-runqueue dispatch and to process-termination preflight. Selector validation remains a separate required check.
- Updated synthetic continuation, mixed-dispatch, wait-wakeup and termination fixtures to use their thread-owned backing storage. The CPL0 termination fixture now uses a frame inside the initialized probe kernel stack; CPL3 fixtures use the embedded user frame.
- Source cross-check at the code commit confirms no stale `wake_frame` fixture symbol remains and the mixed-dispatch fixture still distinguishes USER IRET from cooperative continuations.
- No workflow run was returned for this code commit at the time of this log. Build/Boot and Security Architecture validation are therefore **pending/unverified** for this change; no CI PASS is claimed.
- Next: unify CR3/TSS activation and rollback without changing the distinct cooperative/IRET restore mechanisms; add failure-injection and repeated mixed-path regressions. PR #767 remains Draft/Open/Unmerged.


## 2026-12-09 — Synthetic USER IRET fixture correction

- Runtime `thread_kernel_selftest` reported `-95` after parent/child lifetime-ordering passed.
- The two new USER-frame fixtures lacked valid RFLAGS; `thread_interrupt_frame_valid()` correctly rejects frames with RFLAGS bit 1 clear.
- Set both synthetic frames to `0x202` without relaxing production checks (commit `692aef1666be27efcd35d539a0fe5217bde57595`).
- CI for the fix commit is pending; the preceding `78d08c4` Build/Boot run failed and Security Architecture passed.
