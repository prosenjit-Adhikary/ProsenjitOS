# Windows HANDLE Waitability — Scheduler/Locking Design Audit

Date: 2026-12-06  
Scope: PR #767, branch `phase2/windows-waitability-contract-20261205`

## Current implementation status

The generic typed scheduler wait-registration API and the first production EVENT waiter backend are now present on this branch. This is an incremental kernel implementation, **not** completion of Windows HANDLE waitability. The guest syscall/Win32 wait ABI, timeout scheduling, wait-any/all, and CPL3 end-to-end behavior remain absent.

## Implemented on the branch

- `thread_block_with_ops()` and `thread_register_wait()` accept trusted typed wait-owner operations; existing IPC entry points remain compatibility wrappers.
- `object_event_wait_block()` checks signal state, retains the event object, installs an EVENT wait registration, and publishes the waiter while holding the same global object lock.
- Event objects have a bounded waiter array. Event state, waiter membership, object references, and revocation are serialized by the existing object lock; no second per-event lock is introduced.
- `object_event_set()` wakes all eligible manual-reset waiters or at most one auto-reset waiter. Auto-reset signals are assigned to a waiter, not accumulated.
- A per-waiter `wake_pending` bit preserves an already-committed wake if run-queue enqueue fails or a manual-reset event is reset before retry.
- Cancellation, termination, and revocation detach waiter registrations and release the registration-held object reference. A pending auto-reset signal is handed to the next waiter if its selected waiter is cancelled before wake completion.
- Event callbacks use the trusted owner-locked wake primitive while the object lock is held. Finalizer dispatch remains outside the object lock.
- Deterministic source-level self-tests were added for auto-reset cancellation handoff, enqueue-failure retry after reset, and revocation wake/detach.

## Locking and lifetime contract

1. The global object lock protects event state, event waiter membership, object reference counts, and revocation. The event backend must not acquire a second event queue lock.
2. The blocking registration path retains the event object and publishes the typed waiter before releasing that lock. This closes the condition-check/register lost-wakeup window.
3. The trusted owner-locked wake path is used only after the event queue proves exact membership. Ordinary `thread_wake()` continues to validate through the registered owner callback.
4. Cancellation removes exactly one waiter and releases exactly one registration reference. Wake completion removes the queue entry only after successful scheduler enqueue; a failed enqueue leaves the waiter and pending completion state intact.
5. Finalizers are dispatched only after releasing the object lock.
6. This implementation remains **UP-only**. Local interrupt exclusion plus the existing global object spinlock does not establish complete SMP safety for scheduler/run-queue or process/thread registries.

## Remaining implementation gates

1. Production EVENT queue and scheduler wake path validated by exact-head ISO QEMU and Security Architecture CI on `ecbaf8c9a9ea33b1877f33c234099d90ecdf456d`; see the exact-head evidence below. Native BIOS QEMU was skipped by changed-path policy.
2. Add monotonic timeout queue integration and prove exactly-once races between timeout, signal, cancellation, termination, and revocation.
3. Implement atomic wait-any and wait-all; wait-all must not partially consume auto-reset events.
4. Add guest syscall ABI, bounded usercopy, handle rights enforcement, Win32 wait result and LastError mapping.
5. Add CPL3 end-to-end tests and repeated stress for wake/enqueue failures, waiter cancellation, object close/revocation, and multiple waiters.
6. Redesign or explicitly gate scheduler/run-queue and registries for SMP.
7. Run the single final CI pass requested for PR #767 only after the implementation/hardening gates above are complete. Native BIOS QEMU and physical hardware validation remain separate checks.

## Event semantics enforced by implementation intent

- Manual-reset: one set marks all current waiters wake-pending and remains signaled until reset. A reset does not revoke wakeups already assigned to existing waiters.
- Auto-reset: one set assigns at most one signal to one waiter; if no waiter exists, one Boolean signal remains pending for a future wait. Repeated sets do not accumulate permits.
- Revocation: all registered waiters are made eligible for wake so their retry can observe the revoked object; registrations retain object lifetime until detached.
- Enqueue failure: waiter membership and pending completion remain recoverable; no auto-reset signal is consumed twice.



## Exact-head verification (2026-12-06)

- Candidate branch head: `ecbaf8c9a9ea33b1877f33c234099d90ecdf456d`.
- Build/boot-test [run 47649024773](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/47649024773): SUCCESS. Kernel build, timer IRQ assembly invariants, exFAT formatter, and ISO QEMU boot-test passed. The serial log contains the IPC cancellation/wake recovery and interrupt-frame/TSS RSP0 scheduler milestones, along with the production EVENT and retained process/thread HANDLE lifecycle tests.
- Security architecture [run 47649024754](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/47649024754): SUCCESS.
- Native BIOS QEMU step: SKIPPED by changed-path policy, not passed. Physical hardware and SMP stress remain untested.
- The preceding exact-head build run on `df685776cb776d3e3a2d21bf0926410dda87a43d` failed because the IPC cancellation regression fixture retained stale typed wait metadata after direct queue detach. Commit `ecbaf8c9a9ea33b1877f33c234099d90ecdf456d` corrected the fixture to clear scheduler-owned metadata before generic wake; the rerun passed without weakening validation.

Timeout queue, exactly-once signal/timeout/cancellation/revocation arbitration, wait-any/wait-all, guest wait syscall/usercopy, Win32 result/LastError mapping, and CPL3 end-to-end waits remain open implementation gates.


## Shared completion-state design gate (source audit, 2026-12-06)

A second source pass compared the current EVENT and IPC paths before introducing timeout or multi-object waits. The following distinction is important:

- The current EVENT path records a backend-local `wake_pending` bit. On successful scheduler enqueue, `event_wake_waiters_locked()` detaches the waiter and releases its event-registration reference.
- The current IPC path keeps a raw `struct pros_thread *` in its bounded waiter array until the wake/cancel path detaches it. IPC message availability is the retry condition.
- The scheduler registration tuple (`wait_kind`, `wait_channel`, `wait_ops`) identifies an owner backend, but it does not contain a shared terminal outcome, a winning wait index, a deadline link, or an independently reference-counted registration record.
- The timer currently advances monotonic ticks and requests periodic preemption. It does not scan deadlines or dispatch timeout work.

Therefore, adding a timeout callback directly to either backend would create two independent completion authorities. That is rejected. The shared completion record must become the single authority before timeout is connected.

### Required shared record and state machine

Use one kernel-owned registration record per blocked wait, with explicit state:

`IDLE -> PENDING -> SIGNALED | TIMED_OUT | CANCELLED | TERMINATED | REVOKED`

The record must carry at least:

- a stable registration identity/generation and owning thread;
- an immutable terminal outcome once a contender wins;
- the winning input index for wait-any (a sentinel for single-object waits);
- an absolute monotonic deadline plus timeout-queue linkage when finite;
- bounded wait-object references and owner-queue linkage metadata;
- explicit ownership flags/counts so every retained reference is released exactly once.

The thread and all referenced waitable objects must remain alive while any owner queue or timeout queue can still reach the registration. In particular, the current EVENT-held object reference is not by itself a registration-lifetime proof: the shared record must also pin its thread descriptor, and all links must be detached before either pin is dropped.

### Arbitration and lock contract

1. Only a `PENDING` registration may transition to a terminal state. The transition is the linearization point; later contenders observe the immutable winner and must not consume another signal or publish a second completion.
2. Signal, timeout, explicit cancellation, process/thread termination, and object revocation must call the same claim operation. Backend-specific code may decide whether its condition is satisfied, but may not invent a separate terminal state.
3. A successful claim is not the same as successful run-queue enqueue. If enqueue fails, preserve the already-claimed result and all lifetime pins; retry must publish that same result, not re-arbitrate or consume another auto-reset signal.
4. Queue detach is a separate phase. A registration is reclaimable only after every object-owner link and timeout link has been removed and the scheduler no longer needs the record.
5. The initial implementation is UP-only and must document one lock order covering registration state, object state/queues, timeout queue, and scheduler publication. IRQ exclusion alone is not an SMP proof.
6. Timer IRQ may only mark bounded due-work state. It must not walk waiter queues, acquire object locks, allocate, usercopy, invoke finalizers, or release references. A deferred worker must perform timeout claims and detachment.
7. Wait-all must inspect and reserve/consume all participating objects atomically or consume none. Sequentially calling the current single-event acquire function is invalid because a later failure would leave earlier auto-reset events consumed.

### Safe implementation order

- Introduce and unit-test the shared registration record, state transition/immutable-result helper, reference ownership accounting, and queue-link bookkeeping without changing EVENT/IPC behavior yet.
- Migrate EVENT to claim through that record; preserve manual-reset broadcast and auto-reset handoff semantics, including enqueue-failure retry.
- Migrate IPC to the same claim/cancel/detach protocol; remove backend-local completion state only after both migrations pass.
- Add the deferred timeout worker and bounded deadline queue, then deterministic signal/timeout/cancel/terminate/revoke race tests.
- Add wait-any, then transactional wait-all; only afterward expose the guest wait syscall and Win32 result/LastError mapping.

No timeout queue, shared terminal-state API, deferred worker, wait-any/all, or guest wait ABI is claimed by this audit. This section records the implementation contract discovered by source inspection; it is not a code-completion claim.

## Latest exact-head verification (2026-12-06)

- Exact PR #767 head checked: `c3bfc0694c3bf85715b39367c865b5188ead328a`.
- Build and boot-test run [47666423298](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/47666423298): SUCCESS. Warnings-as-errors kernel build, timer IRQ assembly invariants, exFAT formatter, and ISO QEMU boot-test passed.
- Security Architecture run [47666423189](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/47666423189): SUCCESS.
- Native BIOS QEMU step: SKIPPED by changed-path policy, not passed. SMP and physical hardware validation remain outstanding.


## Shared single-winner completion primitive (2026-12-06)

Added `kernel/include/wait_completion.h` and integrated deterministic self-tests into `thread_kernel_selftest()`.

- The record separates arbitration state from terminal outcome and winning wait index.
- State publication is `PENDING -> CLAIMING -> DONE`. A compare/exchange reserves exactly one winner; the winner writes outcome/index and release-publishes DONE. Readers acquire-load DONE before consuming the immutable result.
- Signal, timeout, cancellation, termination, and revocation are represented as distinct terminal outcomes. A later contender cannot overwrite the first result.
- Invalid generation and invalid terminal outcomes fail closed. A fresh generation may only be initialized after the previous registration is unreachable and all its links/references have been retired.
- The self-test verifies pending visibility, invalid outcome rejection, a signal winner with index 3, losing timeout/cancellation contenders, immutable result readback, and rejection of generation zero.

**Important boundary:** this is only the shared arbitration primitive. It does not yet allocate/own a registration per blocked thread, retain thread/object references, attach EVENT/IPC queue links, detach timeout links, or retry scheduler enqueue. The existing EVENT and IPC paths still use their current backend-local waiter metadata. No timeout or wait-any/all behavior is claimed. The initial kernel remains UP-only; the atomic primitive alone does not make scheduler/object queues SMP-safe.


## Terminal-outcome matrix regression (2026-12-06)

Expanded `thread_kernel_selftest()` to exercise each terminal outcome as the first winner in turn: SIGNALED, TIMED_OUT, CANCELLED, TERMINATED, and REVOKED. For every winner, all four competing outcomes are then attempted and must lose; readback must preserve both the original outcome and its winning index. This complements the focused signal/timeout/cancel regression and catches outcome-enum-specific validation mistakes.

### Migration blocker confirmed by current source

The current scheduler wake commit intentionally rolls the thread state and user continuation back when run-queue enqueue fails. EVENT keeps the assigned auto-reset signal in `wake_pending` and may hand it to the next waiter only after cancellation; IPC leaves the message queued and retries the first waiter. These are distinct backend condition semantics.

A shared completion claim cannot simply be inserted before `thread_enqueue()`: if enqueue fails, the registration must retain a terminal result and pins, while a later retry must republish that exact result without allowing another completion source to win. Likewise, EVENT revocation currently shares the generic force-wake path, so it needs an explicit REVOKED reason rather than being mislabeled SIGNALED. Cancellation/termination must claim their own reason before queue detachment.

For that reason, this commit strengthens the state primitive's complete terminal-outcome matrix but deliberately does not splice it into `thread_wake_commit()` yet. The next production integration slice must introduce a distinct "claim completion" and "retry publication of already-claimed completion" contract, and pass an explicit outcome from each owner path. This is a correctness gate, not a deferred optional refinement.


## Per-thread completion publication contract (2026-12-06)

The first production integration slice now embeds a completion record and monotonically increasing generation in each thread wait registration. Both `thread_block_with_ops()` and the trusted pre-blocked registration helper initialize a fresh generation before publishing owner metadata.

Wake publication is now two-stage:

1. The owner supplies a terminal reason (`SIGNALED`, `REVOKED`, etc.); after continuation validation, the thread claims that reason once.
2. Scheduler enqueue publishes the READY transition. If enqueue fails, the thread and user continuation roll back to BLOCKED/original-frame state, but the completion record remains DONE. A later retry reads and republishes the original winner even if the retrying owner now proposes a different reason.

EVENT signal/revocation and IPC message-delivery/channel-revocation paths now pass explicit terminal reasons. Owner cancellation claims CANCELLED if no earlier source has won; it never overwrites an already-published result. The kernel self-test injects enqueue failure, checks that SIGNALED remains the winner, then retries with REVOKED and verifies the original SIGNALED result is preserved.

This slice does not yet introduce deadline linkage, timeout queue ownership, reference-counted wait registrations, wait-any/all, or SMP-safe queue locking. The existing EVENT/IPC owner locks and lifetime rules remain authoritative; the completion record is embedded in the thread and does not replace their queue/resource ownership.


## Waiter thread-lifetime audit (2026-12-06)

A focused source audit of the exact branch head found a lifetime asymmetry that must be closed before adding a deadline queue or multi-object registrations:

- object_event_wait_block() increments the EVENT object's reference count before publishing the waiter. The EVENT queue therefore pins the event object while it contains the waiter.
- The EVENT queue stores a raw struct pros_thread *; it does not acquire an independent reference to thread->waitable_object or another explicit thread-registration pin.
- The IPC waiter array also stores raw struct pros_thread * entries. The IPC registration path does not retain the thread waitable object.
- thread_reap() / thread-object owner release can therefore not be treated as safe merely because an owner queue still has a raw waiter pointer. Existing cancellation and termination paths attempt to detach first, but the lifetime invariant is implicit rather than enforced by a registration-owned pin.
- The per-thread wait_completion is embedded in thread storage. It is not independently allocated/refcounted and cannot by itself keep that storage alive after scheduler ownership is released.

### Required correction before timeout integration

1. Introduce one registration-owned thread pin acquired before publishing any EVENT/IPC queue link. It must be released exactly once, and only after all owner links and timeout links are detached.
2. Make failed registration rollback release the pin and any object pins without publishing a partial queue entry.
3. Make thread reap/owner release fail closed while a registration pin remains. A raw pointer in an owner queue must never be the only lifetime guarantee.
4. Keep pin acquire/release under a documented lock order. Do not call object_retain() or object_release() recursively while already holding the global object lock; use a non-recursive internal primitive only where its lock preconditions are proven, or stage release after unlock.
5. Add deterministic tests for waiter pin acquisition, failed registration rollback, cancellation, wake enqueue failure/retry, termination, revocation, and final thread-object release.
6. Move this ownership into the shared wait-registration record rather than creating separate EVENT and IPC pin counters. The record must own the thread pin and every wait-object pin until all queue memberships are detached.

**Gate:** timeout queue, wait-any/all, and deferred timeout processing must not be added until this lifetime pin and common registration ownership are implemented and tested. This is a source-audit finding; no code-level thread pin is claimed by this section.


## Waiter thread-lifetime pin implementation (2026-12-06)

The earlier raw-pointer lifetime audit has now been addressed for the current single-owner EVENT and IPC wait paths.

- `pros_thread` now carries a bounded one-registration pin tuple: `wait_registration_pins`, `wait_pin_kind`, and `wait_pin_owner`.
- `thread_block_with_ops()` and `thread_register_wait()` acquire the pin before publishing the typed wait metadata. If completion-generation initialization fails, the pin is rolled back before returning.
- EVENT detachment releases the pin only after removing the waiter from the EVENT array. IPC cancellation, wake, send, and revoke paths release it only after removing the waiter from the channel array.
- Process termination verifies that each owner cancellation has detached and unpinned its waiter before publishing `DEAD`. Process-thread reap and kernel-thread reap fail closed while a pin or owner tuple remains.
- The pin is a lifetime guard for the current one-owner registration, not a standalone allocated registration record and not an SMP reference-counting proof. Future wait-any/all and timeout links must move to a shared registration object that retains all participating objects and the thread until every link is detached.
- The synthetic scheduler self-test explicitly unpins after simulating owner-link detach; it does not bypass the production pin checks.

### Exact-head validation

- Commit: `a7a7e4ab719822d5243a32459670464502f42013`.
- The first pin candidate `84fad739116c6e88fa4fcec7f30b23b046f59b1b` compiled but failed ISO QEMU because the synthetic scheduler self-test did not model owner detach/unpin. The test was corrected to release the synthetic pin after wake/cancel detach; no production validation was weakened.
- Build/boot-test run [47678335095](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/47678335095): SUCCESS. Warnings-as-errors kernel build, ProsenjitFS/exFAT checks, ISO QEMU, and native BIOS QEMU passed. The QEMU processes reached their configured timeout after all required boot milestones; timeout exit 124 is accepted by the workflow.
- Security Architecture run [47678335147](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/47678335147): SUCCESS.
- No physical hardware or SMP validation is claimed. PR #767 remains Draft/Open/Unmerged.

Remaining gates: shared registration record with multi-object link/reference ownership, deferred timeout worker and deadline queue, atomic wait-any/wait-all semantics, guest wait syscall/usercopy, Win32 result/LastError mapping, CPL3 end-to-end wait tests, and SMP-safe scheduler/registry locking.


## Shared wait-registration lifetime record (2026-12-06)

The per-thread single-owner pin is now backed by a common registration record intended to become the owner of all EVENT/IPC/deadline links for one blocked wait.

- `struct pros_wait_registration` stores the blocked thread, generation, base-plus-link reference count, state, and up to `PROS_WAIT_REGISTRATION_MAX_LINKS` (32) typed owner links.
- `begin` creates the base thread reference; `attach` takes one reference per published link and rejects duplicate `(kind, owner)` links; `detach` drops only the exact link reference; `retire` succeeds only after every link is detached and only the base reference remains.
- Thread registration now creates this record before publishing EVENT/IPC typed metadata. The backend's tuple validation and cancellation path verify the exact thread/generation/kind/owner link. Thread reap/reset gates require the registration record to be idle.
- IPC wait paths retain the channel object before publishing the waiter and release that reference only after the waiter has been removed from the IPC queue. Failed block registration rolls the channel reference back. EVENT continues to retain/release its event object in its existing non-recursive object-lock path.
- The registration record tracks link references, but opaque owner-object references are still acquired/released by each backend. Link-table mutations are serialized by the owner/registration lock contract; this is not yet SMP proof.
- Self-tests cover 32 links, duplicate attach, overflow, mismatched detach, exact reference accounting, retirement, IPC object-reference retention across failed enqueue/retry, cancellation and revocation.

### Exact-head validation

- Code commit before documentation: `faaeaa75953894d604a49a59bfff312570f32b63`.
- Security Architecture run [47680348632](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/47680348632): SUCCESS.
- Build/boot run [47680348656](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/47680348656): SUCCESS, including warnings-as-errors kernel build, ProsenjitFS/exFAT checks, ISO QEMU and native BIOS QEMU. Both QEMU tests reached required milestones before their configured timeout exit 124.
- An intermediate candidate failed IPC self-test at return `-11`: the synthetic test called the trusted pre-registered waiter helper without retaining its IPC channel. The test now models the production ownership precondition by taking that channel reference before publishing the waiter; production `ipc_channel_wait()` already performs this retain/rollback transaction. The final test asserts the reference is held through failed enqueue and released after detach/retry.
- PR #767 remains Draft/Open/Unmerged. No physical hardware or SMP validation is claimed.

Remaining: migrate EVENT and IPC queue entries to registration-owned link nodes for genuine multi-object waits; make detach independently callable for each of multiple links; add object reference operations to each link record or backend contract; deferred timeout worker/deadline queue; atomic WaitAny/WaitAll consumption; guest wait syscall/usercopy; Win32 result/LastError mapping; CPL3 and SMP validation.


## EVENT queue migration to registration-owned link nodes (2026-12-07)

A first production queue migration slice now changes the EVENT waiter array from raw `struct pros_thread *` entries to pointers to the corresponding `struct pros_wait_registration_link` embedded in that thread's registration record.

- Each link now records its owning registration pointer and generation in addition to owner/kind/linked state. Attach initializes this identity; detach clears it.
- Added exact link lookup and validation helpers. Validation checks the active registration, thread identity, generation, kind, owner, reference/link accounting, and that the node is physically one of the registration's bounded link slots.
- EVENT queue validation, lookup, wake, detach, initialization, and the synthetic registration fixture now use registration-owned link nodes and derive the thread through the registration record.
- The registration self-test now checks valid link identity and rejects a stale generation.
- This is an incremental migration only: EVENT still supports one active owner per thread because scheduler metadata and completion callbacks are still single-owner. IPC still stores raw thread pointers. No multi-object wait, independent multi-link detach, timeout queue, or WaitAny/WaitAll behavior is enabled by this change.
- Exact-head CI is running; no pass is claimed until both workflows complete on the final commit.
- The current scheduler remains UP-oriented. CPL3 timer preemption is still gated off, so this queue migration does not establish finite-timeout behavior for CPL3 callers.

Next gate: migrate IPC queue entries to the same registration-owned nodes, then replace the one-owner scheduler tuple with a registration-level completion/detach contract before enabling multi-object waits.


## IPC queue migration to registration-owned link nodes (2026-12-07)

The IPC waiter array has now been migrated from raw `struct pros_thread *` entries to pointers to the matching registration-owned link nodes, following the EVENT queue migration.

- IPC queue-state validation now resolves each thread through its link and checks registration identity, generation, IPC kind, owner channel, blocked state, and the complete typed wait-operations tuple.
- Send, revoke-drain, wake-one, waiter validation, cancellation, duplicate detection, and queue compaction now operate on registration-owned link nodes and resolve the associated thread through the registration record.
- The IPC wait path obtains its exact link after `thread_block()` has created the typed registration. The channel reference remains acquired before waiter publication and released only after queue detach/unpin.
- IPC self-tests now distinguish malformed/unowned link entries from valid active registrations, assert the exact generation-bound link, and exercise busy-destroy behavior with a valid waiter.
- EVENT and IPC production queues now both store registration-owned link nodes. This is still a single-owner migration: each blocked thread's scheduler metadata and callback table still identify one owner, and detach/unpin still retires the registration as a whole. The 32-link capacity is not yet enabled for actual simultaneous object waits.
- Exact-head CI for this IPC migration is pending; no pass is claimed until the build, Security Architecture, ISO QEMU, and Native BIOS QEMU workflows finish on the final code commit.
- Timeout/deadline links are not implemented. Timer IRQ still only advances ticks; no deferred timeout worker exists. CPL3 timer preemption remains disabled, and SMP/physical hardware gates remain separate.

Next: replace the one-owner thread metadata and callback contract with registration-level winner arbitration and independent per-link detach, then add the deferred timeout worker and transactional wait-any/wait-all.


### IPC link migration exact-code validation

- Code commit: `524162c38d36c1fcd2c508d31529df1a63492cd8`.
- Security Architecture run [47689685969](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/47689685969): SUCCESS.
- Build/Boot run [47689685921](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/47689685921): SUCCESS, including warnings-as-errors kernel build, ProsenjitFS diagnostics, exFAT formatter, ISO QEMU, and Native BIOS QEMU.
- The first IPC-link candidate exposed two stale synthetic assignments in `kernel/kernel.c`; the build correctly rejected the incompatible thread-pointer assignments. The fixture now stores and checks the exact registration-owned IPC link. No production validation was weakened.
- The final tested code commit includes the IPC stale-generation self-test and the process-exit IPC fixture migration. The subsequent documentation-only update does not change kernel sources.
- Hosted QEMU validation is not physical hardware validation. SMP remains unproven, and CPL3 timer preemption is still gated off.


## Scheduler wake-result index propagation (2026-12-07)

The scheduler wake publication path now has an explicit result API that can carry a wait-any winning object index into the per-thread completion record.

- Added `thread_wake_from_wait_owner_result()`; the existing outcome-only API remains source-compatible and supplies `PROS_WAIT_WINNER_NONE`.
- The scheduler claims the supplied index together with the terminal outcome. If run-queue publication fails, the claimed outcome and index remain immutable; a retry proposing another result cannot overwrite them.
- The result API rejects out-of-range indexes and rejects non-SIGNALED outcomes paired with a concrete winning index.
- Scheduler self-test injects enqueue failure with winner index 3, rejects index 32, then retries with REVOKED/no-index and verifies the original SIGNALED/index-3 result is preserved.
- This is scheduler result plumbing only. It does not enable multi-object queue registration, WaitAny, or WaitAll; the current wait backends still have a single owner.

### Exact-code validation

- Code commit: `ac73630c15f2dd1bf7800f71691510219a1f3e78`.
- Security Architecture run [47690239777](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/47690239777): SUCCESS.
- Build/Boot run [47690239796](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/47690239796): SUCCESS, including warnings-as-errors kernel build, ProsenjitFS, exFAT, ISO QEMU, and Native BIOS QEMU.
- SMP and physical hardware remain untested; CPL3 timer preemption remains gated off.
## 2026-12-07 — Independent registration-link detach and Win32 wait-set capacity

- Added thread-level attach/detach operations for additional generation-bound registration links. The link count and thread-lifetime pin count must match the registration record's link count; each detach removes only its own link, and the base registration is retired only after the final link is detached.
- Attachment is rejected after terminal completion and requires a still-blocked thread with a pending completion record. Detach preflights generation, link identity, reference accounting, and primary-owner metadata before mutation.
- Scheduler self-test covers two additional links, independent detach, primary-link detach while another link remains, final retirement, and rejection of a post-wake attachment.
- Aligned the wait-set result aggregator with Win32's 64-object WaitForMultipleObjects limit: a 64-bit signaled mask, index-63 coverage, and a 65-link registration capacity (64 object links plus one reserved deadline link). Fixed the 64th-bit WaitAll aggregation intermediate to remain 64-bit and updated the kernel timeout fixture to reject 65 objects.
- Exact code head `78bb3a41e0d87d21d6b186e550e71fc178dc671b`: Security Architecture run `47740333221` PASS; Build/Boot run `47740333111` PASS, including warnings-as-errors kernel build, ISO QEMU and Native BIOS QEMU. The scheduler result regression now exercises winner index 63 and verifies it survives failed enqueue/retry. Temporary diagnostic instrumentation is removed in the follow-up cleanup.
- This remains registration/result plumbing, not production multi-object wait behavior. EVENT/IPC owner callbacks still use the existing single-primary-owner scheduler tuple; atomic object consumption, timeout queue/deferred worker, guest wait ABI, bounded usercopy, Win32 result/LastError mapping, CPL3 wait stress, SMP and physical hardware validation remain open.


## CPL3 timer-preemption gate — exact source cross-check (2026-12-07)

The timer-preemption gate is still active and must not be removed as a one-line change.

### Source facts at PR head `088316c38732fa7cf9bf647feae775be84345548`

- `kernel/idt.asm:isr32` saves the complete GPR prefix and the long-mode IRET tail, acknowledges the PIC before scheduling, and explicitly branches to `.timer_no_switch` when the saved CS has CPL3. The CPL3 test reads the saved CS at `[rbx + 144]` because RBX points to the synthetic vector/error prefix and the `pros_interrupt_frame` begins at `rbx + 16`.
- The USER frame ABI is 160 bytes: 15 GPR qwords, RIP/CS/RFLAGS, then saved RSP/SS. `thread_capture_interrupt_frame()` copies a CPL3 frame into per-thread storage; `thread_interrupt_frame_valid()` validates user selectors, user RSP, and restricted RFLAGS.
- `thread_schedule_interrupt()` selects a runnable successor, updates its TSS RSP0 via `thread_activate_kernel_stack()`, switches the current process/address space, and returns the selected saved frame for the ISR restore path. These are necessary ingredients, but their combination has not yet been proven under timer-originated CPL3 preemption.
- `kernel/kernel.c` deliberately queues a native CPL3 child and a kernel reap worker while printing that CPL3 timer preemption remains disabled. The existing boot fixture therefore does not prove that a CPU-bound CPL3 thread can be preempted or that a kernel worker runs while CPL3 code does not yield.

### Required regression before enabling the branch

1. Add a dedicated CPL3 CPU-bound fixture that does not issue syscalls or voluntarily yield during the measured interval. Use at least two independently scheduled user threads/processes with independently observable progress counters.
2. Seed every saved GPR with distinguishable sentinels where the ABI permits, then verify register preservation, RIP/RSP continuity, CS/SS, and RFLAGS after repeated timer-originated switches. Validate both switch-to-user and switch-away-from-user paths.
3. Assert the selected thread's TSS RSP0 equals the top of its owned supervisor stack before returning to CPL3; assert the interrupted user frame is copied to stable per-thread storage and is not overwritten by the next IRQ on the former stack.
4. Prove scheduler fairness: both CPU-bound CPL3 workloads advance, a queued kernel worker makes progress, and no thread executes while BLOCKED/DEAD or under another process's address space.
5. Exercise no-successor/idle, enqueue-failure, invalid-frame, process-exit, and CR3-switch-failure rollback paths from timer IRQ context. Confirm exactly one PIC EOI per IRQ and no corrupted IRET tail.
6. Run the fixture in exact-head ISO QEMU and native BIOS QEMU; require explicit serial milestones for repeated CPL3 preemption and worker progress. Keep the gate closed if any milestone is absent.

Until these tests exist and pass, the timeout queue/deferred worker cannot be considered live: a finite wait may expire in the timer but its completion worker is not guaranteed to execute while a CPU-bound CPL3 thread owns the CPU. This gate is independent of the host-side single-winner race test, which does not exercise a real timer interrupt or scheduler wake.


### Additional interrupt-enable prerequisite (2026-12-07 source audit)

A second independent prerequisite is the user return frame's IF bit:

- `boot/entry.asm:enter_user_mode` explicitly clears RFLAGS.IF before its initial bootstrap IRET. That bootstrap CPL3 smoke test therefore cannot itself demonstrate hardware timer delivery while it is running user instructions.
- The native `process_spawn()` path constructs a saved USER frame with `CS=0x1B`, `SS=0x23`, and `RFLAGS=0x202`; this enables maskable interrupts for a spawned process. The queued native child is therefore the appropriate starting point for a timer-preemption fixture, not the bootstrap smoke-test entry.
- `thread_interrupt_frame_valid()` currently validates the reserved RFLAGS bit and rejects IOPL, NT, and VM, but does not require IF. That is a general frame validator, not proof that a specific CPL3 workload is interruptible.

The preemption regression must explicitly assert that the selected user frame has IF=1 before IRET, observe at least one IRQ0 while CPL3 is executing, and prove that a CPL3 frame with IF=0 does not get misreported as a successful preemption case. Do not globally force IF on arbitrary user frames: preserve the process ABI's requested interrupt state and use a dedicated, controlled test image for the preemption fixture. Also verify the bootstrap path's intentional IF-off behavior remains unchanged unless its separate boot contract is deliberately revised.

This makes the safe enablement sequence: (a) build and validate the CPU-bound spawned-user fixture with IF set, (b) verify the timer ISR's CPL3 frame capture/restore and worker handoff, (c) only then remove the CPL3 timer-scheduling gate, (d) run exact-head ISO and Native BIOS QEMU. The timer gate remains closed until all four stages pass.


### Existing test-suite gap: source contract is not a CPL3 runtime proof (2026-12-07)

A further exact-head audit checked `scripts/test_timer_irq_assembly.sh`, `.github/workflows/build.yml`, `boot/entry.asm`, and the native spawn fixture in `kernel/kernel.c`.

- The existing timer script is a source-shape/ABI guard: it checks the ISR push/pop layout, frame offsets, EOI ordering, the CPL3 scheduling gate, C frame validation, IPC resume metadata, and TSS IST assignments. It does not execute an IRQ from CPL3.
- The current spawned user fixture is `user_spawn_lifecycle_test_entry`. It exercises VFS/FD syscalls and exits with status 37; it is finite and syscall-heavy, not a CPU-bound no-yield workload.
- The queued `cpl3_spawn_reap_worker_entry` waits for that process to exit. Its existing success output proves exit/wait/reap, but does not prove the worker ran while the child was still executing CPL3 instructions.
- The existing boot test therefore validates syscall-originated USER frame scheduling and process lifecycle, while timer-originated CPL3 preemption remains untested. The source script must not be described as a runtime-preemption regression.

#### Required runtime fixture handshake

The future controlled fixture should use the already-existing queued child + kernel reaper worker arrangement, but make the child execute a bounded, long CPU-only loop before its exit syscall. The worker must record a positive observation only when it runs while the child is still READY with a valid saved USER frame in `user_interrupt_frame_storage`; after the child exits, the reaper must fail the test unless that observation was recorded. This distinguishes genuine timer-driven CPL3 preemption from a worker that runs only after the child's exit syscall.

The test variant must keep the ordinary boot contract unchanged and must not silently turn on CPL3 preemption in every build. Add an explicit opt-in test configuration that enables the CPL3 timer-scheduling branch only for the dedicated regression run, and require its serial PASS marker in both ISO QEMU and Native BIOS QEMU. Keep the default gate closed until that opt-in run is stable and all frame/stack/address-space checks pass. Do not use an arbitrary loop count as the sole timing guarantee; bound the run with a watchdog/boot timeout and make the handshake outcome explicit.


### Runtime CPL3 timer-preemption proof — scoped regression child (2026-12-07)

The previously documented source/runtime gap has now been partially closed by a dedicated boot-time regression. This section supersedes the earlier statements that no timer-originated CPL3 runtime proof exists; it does **not** claim general CPL3 preemption is enabled.

- `boot/entry.asm` extends the existing VFS/FD lifecycle child with a CPU-only `pause/dec/jnz` region bracketed by exported fixture symbols. The child enters through the normal `process_spawn()` USER frame, whose initial RFLAGS is `0x202` (IF=1), and retains its existing process-exit status 37.
- `kernel/idt.asm:isr32` now calls `kernel_cpl3_timer_preemption_test_allowed()` only for CPL3-origin IRQ0 frames. The helper allow-lists exactly `cpl3_spawn_child_thread` while the regression is armed; every other CPL3 thread still follows the no-switch path. The default/general user-thread preemption policy therefore remains fail-closed.
- Before allowing the child frame to reach `thread_schedule_interrupt()`, the helper verifies the active thread identity and that TSS RSP0 equals the child's owned kernel-stack top. The ordinary scheduler then captures the complete USER frame, queues the child, activates the reaper worker and updates TSS RSP0 for the worker.
- Before the CPU-only loop, the fixture loads 13 distinct 64-bit GPR sentinel values (RAX, RBX, RDX, RSI, RDI, RBP, and R8–R14). After the loop it compares every full register value. RCX and R15 are independent 64-bit loop counters; both must reach zero, so corruption of either counter causes an early exit or failed post-loop check. Together this exercises all 15 GPRs across repeated timer switches.
- The reaper observes the child's stable per-thread USER frame only while the child is READY and its saved RIP lies inside the CPU-only fixture region. It checks CS=0x1B, SS=0x23, IF=1, nonzero user RSP, and that TSS RSP0 now points at the reaper's owned kernel stack. It counts at most one observation per distinct `timer_ticks()` value and requires at least three distinct PIT ticks, so repeated polling of one stale frame cannot satisfy the test.
- The existing child then completes its original process-exit syscall with status 37; the reaper performs wait/reap and validates resource cleanup. Thus the regression covers repeated timer-originated CPL3-to-kernel-worker handoff and return to the CPU-bound child, plus the existing VFS/FD and exit/wait/reap path.

#### Exact-head validation

- Code head: `bf922c54b58a7bb9051bddb13a362c2cab42676e`.
- Build/boot workflow run [47768983099](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/47768983099): SUCCESS. Warnings-as-errors kernel build, timer ISR source/ABI checks, ISO QEMU and Native BIOS QEMU passed. Both QEMU serial logs contain `CPL3 timer preemption fairness passed across 3 distinct PIT ticks; USER frame, IF, and TSS RSP0 preserved`. The user fixture's 13 GPR sentinels and independent RCX/R15 counters passed because the child reached its expected exit status 37 and the reaper emitted the success marker.
- Security Architecture workflow run [47768983089](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/47768983089): SUCCESS on the same exact head.
- QEMU exit status 124 is the configured 30-second watchdog; the workflow accepts it only after every required serial milestone is present. No physical hardware or SMP validation is implied.

#### Remaining boundary

This is a **single-child boot regression allow-list**, not a general CPL3 scheduler policy. It now exercises all 15 GPRs (13 explicit sentinels plus independent RCX/R15 loop counters), but does not yet prove multiple independent user processes, no-successor/idle behavior under CPL3 IRQ, enqueue failure, invalid-frame handling, CR3 rollback under repeated CPL3 preemption, or SMP safety. Do not remove the general CPL3 gate or claim arbitrary CPU-bound user threads are supported until those cases are implemented and tested. The timeout queue/deferred worker, timeout-vs-signal/cancel/revoke arbitration, production WaitAny/WaitAll, and guest HANDLE wait ABI remain unimplemented.


### Bootstrap idle context and deferred-worker wake audit (2026-12-07)

A source audit of `kernel/thread.c`, `kernel/idt.asm`, and `kernel/timer.c` clarifies the existing idle behavior and the remaining worker gap.

- The current no-successor path is an interruptible bootstrap-stack idle context: the scheduler clears `current_thread`, restores the bootstrap TSS RSP0, then executes `sti; hlt`. A later IRQ can enter with `current_thread == NULL` and select a newly queued runnable thread. This is a functioning idle *context*, but it is not a separately registered/schedulable idle `pros_thread` and has no worker queue of its own.
- Kernel-owned threads are already eligible for scheduling when `owner_kind == PROS_THREAD_OWNER_KERNEL` and `process == NULL`. However, `thread_enqueue()` rejects a BLOCKED thread. The ordinary wake path is coupled to a typed wait owner and its registration/queue contract; there is no dedicated kernel-worker event/wake API that atomically transitions a sleeping deferred worker from BLOCKED to READY.
- `timer_dispatch()` currently advances only the monotonic tick and IRQ counters. It does not inspect a deadline queue, publish a deferred-work bit, or wake a worker. The IRQ0 assembly acknowledges the PIC before scheduler entry, which is useful for a bounded notification design, but does not itself provide the missing worker wake protocol.
- Therefore the bootstrap `sti; hlt` loop should not be mislabeled as “no idle executor”. The precise gap is: **no schedulable deferred-timeout worker plus no dedicated, race-safe worker sleep/wake primitive and no deadline queue**. A worker that polls forever would waste CPU; a worker that blocks without an atomic check-and-sleep/wake handshake could lose a deadline notification.
- A correct next design needs one UP-safe atomic protocol first: under the scheduler's interrupt-exclusion discipline, worker checks queue/work-pending, publishes BLOCKED, and enters scheduler/idle; the producer publishes work and enqueues the worker exactly once. The check, BLOCKED publication, and enqueue decision must be serialized so an IRQ cannot land between the check and sleep and lose the wake. Enqueue failure must leave the worker recoverably pending without dropping deadlines. The timer IRQ side must remain O(1), allocation-free, and must not walk or mutate the deadline heap.
- This design is currently UP-only. Local interrupt masking is not an SMP lock; no SMP claim is made. The worker wake API and its race tests must precede any production timeout queue integration.

No production scheduler or timer code was changed by this audit. In particular, do not claim that the timeout/deferred-worker path is implemented merely because the bootstrap idle context can receive IRQs.



## 2026-12-08 — production multi-owner integration source audit

Audit baseline: exact branch head `97a233fe5fc4efa1fa69c0deeda5bcdc9df5889f`.

### Verified existing implementation

- EVENT has a production bounded waiter queue in `kernel/object.c`; its queue entries are registration-owned link pointers. Event state, waiter membership, object references and revocation are protected by the global object lock.
- IPC has a production bounded waiter queue in `kernel/ipc.c`; its queue entries are registration-owned link pointers. Queue/message state and waiter membership are protected by the channel lock.
- `kernel/include/wait_completion.h` defines generation-bound registration links, optional typed `pros_wait_owner_ops`, coordinator publication/claim/drain accounting, and coordinated-registration primitives.
- `kernel/thread.c` contains helper APIs for attaching, publishing, detaching and releasing an additional owner link with a typed operations table.
- The exact-head CI baseline for this source head passed: Security Architecture run #13250 and Build/Boot run #13763, including warnings-as-errors kernel build, ProsenjitFS, exFAT, ISO QEMU and Native BIOS QEMU.

### Critical integration gap — do not call this multi-owner yet

Direct source cross-check at the audit head found:

1. `kernel/object.c` and `kernel/ipc.c` contain no production `pros_wait_owner_ops` table. Both backends still use the legacy `pros_thread_wait_ops` callback tuple.
2. The primary wait setup in `thread_wait_registration_pin()` calls the non-coordinated `pros_wait_registration_begin()` and attaches the legacy owner link without an operations table.
3. `pros_wait_registration_begin_coordinated()` is currently exercised by the host lifecycle test; no production wait setup calls it.
4. `thread_wait_registration_publish_link_with_ops()` and the typed per-link callbacks are not called by the production EVENT or IPC queue paths.
5. `thread_wake_commit()` validates and completes only the primary `thread->wait_kind / wait_channel / wait_ops` tuple and publishes the separate `thread->wait_completion` result. It does not dispatch completion through every registration link or use the coordinator as the production winner authority.
6. The thread structure explicitly documents that additional link slots are not yet wired to independent owner callbacks.

Therefore the current code is a single-primary-owner wait path plus multi-link/coordinator primitives and host tests. EVENT and IPC multi-owner integration is **not implemented**. A passing coordinator unit test is not evidence of production multi-owner scheduling.

### Required implementation order

1. Define the production registration entry point for a wait set: establish the generation and expected owner/deadline link count before publishing any owner queue entry; preserve the current single-owner wrappers.
2. Add complete, kind-matched, kernel-static per-link operations tables for EVENT and IPC. Each callback must have a documented owner-lock convention; retain/release must be non-finalizing under the owner lock, with finalizers deferred.
3. Route each backend's condition-check/register/publish path through the typed link publication helper. On partial publication failure, abort ARMING, detach every already-published link under its own owner lock, and release references only after the corresponding lock is dropped.
4. Introduce one production completion authority that arbitrates signal, cancellation, termination, revocation and timeout exactly once. A secondary owner must be able to claim a wait without pretending it is the primary `wait_channel`.
5. Do not enqueue/resume the waiter while other owner queues still contain live links. Define and test a lock-order-safe drain/cleanup handoff; no backend may acquire a second owner's lock while holding its own lock or the coordinator lock.
6. Only after the common registration/drain path is proven should timeout/deadline links and atomic WaitAny/WaitAll consumption be added.
7. Add real kernel tests for EVENT+EVENT, EVENT+IPC, IPC+IPC, duplicate-owner rejection, partial publication rollback, winner-index preservation, enqueue failure/retry, close/revoke/cancel/exit races, and reference/finalizer accounting. Then add CPL3 syscall and Win32 mapping tests.

### Concurrency boundary

The audited scheduler, thread registry and relevant lifetime registries remain UP-oriented. The coordinator's atomic/spin operations do not make the whole scheduler or object registries SMP-safe. Do not enable SMP wait registration or claim SMP safety as part of this work.

This audit is a source-level finding and implementation plan. It adds no production multi-owner behavior and must not be reported as a feature completion.



## 2026-12-08 — exact current PR-head revalidation

Current PR #767 head: `1db4f425582983a3b37a8027733287f39498a2b6`.
The PR remains Draft/Open/Unmerged.

### Exact-head CI

Both workflows were queried by this exact commit SHA and completed successfully:

- Security architecture checks run `48066144820`: SUCCESS. The `security-design` job passed, including the wait-registration lifecycle test, 10,000 coordinator claim-race rounds, 10,000 wait-completion race rounds, 10,000 wait-set arbitration rounds, and the 64-object wait-set capacity test.
- Build and boot-test run `48066144804`: SUCCESS. The `build` job passed. Its log includes the kernel scheduler, IPC, object/handle, VFS, ProsenjitFS, CPL3 syscall, native spawn, and retained process/thread HANDLE lifecycle regressions; the QEMU run reached the Phase 1 process exit/wait/reap milestone. The workflow completed successfully.

### Exact source cross-check

The following files were fetched at the exact PR head:

- `kernel/thread.c`: blob `b989341fe177f990bdbe0d42bae310e8d3d42a8e`
- `kernel/object.c`: blob `3fe4c1717cbec3ac831b1ab1e2bd4e47ba635890`
- `kernel/ipc.c`: blob `1681337387e92077bd8947b478752e34488cd1f2`

The implementation boundary remains unchanged:

1. EVENT and IPC each have production single-owner waiter queues whose entries are generation-bound registration-link pointers.
2. Neither production backend defines or uses a per-link `pros_wait_owner_ops` table; both still validate, retry, cancel and wake through the legacy thread-wide primary-owner callback tuple.
3. The coordinated begin/typed publication helpers are present, but production EVENT/IPC wait setup still uses the legacy single-owner `thread_block_with_ops()` path. Coordinated registration is not yet the production wait-set entry point.
4. `pros_wait_registration_arm()` and coordinator claim/drain primitives are not wired into the production scheduler wake/teardown path.
5. The coordinator's host-side race tests and WaitAny/WaitAll arbitration tests validate standalone primitives only. They do not prove production multi-object registration, atomic auto-reset acquisition, or detach-all scheduler handoff.

### Next implementation gate

Do not start the guest wait syscall or claim WaitAny/WaitAll readiness yet. First implement and test the shared production registration transaction and completion/drain handoff, then migrate EVENT and IPC to typed per-link owner operations. Preserve the current single-owner paths until both backends pass mixed-owner, partial-publication rollback, winner retry, cancellation/revocation/termination and reference/finalizer tests.

Timeout/deadline worker, atomic WaitAll reservation/rollback, guest HANDLE wait syscall, bounded usercopy, Win32 result/LastError mapping, CPL3 wait stress, SMP proof and physical hardware validation remain open. Passing exact-head CI validates the current baseline; it does not close these gates.


## 2026-12-08 — exact-head EVENT integration re-audit

Audit baseline: PR #767 exact head `5eec886daa978136bc6f042f705f4b01f6dd7bf6`.

- Re-fetched `kernel/object.c`, `kernel/include/object.h`, `kernel/include/wait_completion.h`, `kernel/thread.c`, and this design audit at the same commit.
- Confirmed the production EVENT path still enters through `object_event_wait_block()` -> `thread_block_with_ops(PROS_THREAD_WAIT_EVENT, ...)`. It installs the legacy thread-wide `pros_thread_wait_ops` tuple and a single primary owner link.
- The production EVENT queue still uses `event_waiter_validate/retry/cancel` and the owner-lock-held `thread_wake_from_wait_owner_outcome()` path. Its signal/revoke handling and auto-reset pending-signal handoff remain tied to that legacy single-owner contract.
- The coordinated registration APIs and typed `pros_wait_owner_ops` publication/drain machinery exist in `kernel/thread.c`, but the production EVENT implementation has no static `pros_wait_owner_ops` table and does not call `thread_wait_registration_publish_link_with_ops()` or `thread_wait_registration_arm_and_block_coordinated()`.
- Therefore the recent owner-link/coordinator work is still foundation and self-test coverage; it has not migrated production EVENT to independent multi-owner completion. Do not advertise EVENT+EVENT or mixed EVENT/IPC wait sets as supported.
- Safety constraint: do not call `thread_wait_registration_complete_coordinated()` while holding the object lock. Its generic drain reacquires each owner lock. A correct migration must claim/snapshot under the event lock, release it, then drain/complete; auto-reset signal ownership must survive a losing link, ARMING abort, enqueue failure and cancellation without loss or duplication.
- No kernel source changed in this audit. The next production slice remains the EVENT owner adapter plus registration/wake/drain integration and deterministic race tests; only after it passes should IPC be migrated to the same contract.

Exact-head workflow query at audit time: Security Architecture run `48090627206` completed SUCCESS; Build/Boot run `48090627175` was IN_PROGRESS. The running workflow is not recorded as PASS. The earlier exact-head run status is superseded by this query.

### Superseding correction — EVENT link validation and detach rollback (2026-12-09)

Exact source code head: `cd39e29d386eba45578bc8711e82520ab434373d` (Build/Boot and Security Architecture both passed at that code head).

- Production `object_event_wait_block()` uses `thread_block_with_ops_link()`, which validates and returns the registration link before BLOCKED publication. Missing/corrupt-link result `-2` keeps the EVENT reference as a quarantine pin while the thread remains RUNNING; the old post-block link-lookup gap is closed.
- Synthetic already-BLOCKED EVENT fixtures use `thread_register_wait_link()` so the validated link is obtained before wait metadata is published.
- Both link-returning APIs validate the new registration generation, not the previous `thread->wait_generation`; completion begin then commits the same generation to the thread.
- EVENT detach now unpins registration before removing the waiter queue entry. If unpin validation fails, the queue link and retained EVENT reference remain in place. The new regression test injects a pin-count mismatch and verifies rollback and subsequent clean cancellation.
- This is hardening of the existing legacy single-owner EVENT backend. It is not typed per-link owner-ops integration and does not enable multi-owner wait sets.

Exact code-head CI: Security Architecture run [48283493627](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/48283493627) **SUCCESS**; Build/Boot run [48283494037](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/48283494037) **SUCCESS**, including kernel build, ProsenjitFS, exFAT, ISO QEMU and native BIOS QEMU.

Remaining gates: production typed EVENT/IPC adapters and coordinated drain, timeout worker, atomic WaitAny/WaitAll, guest wait ABI/usercopy/Win32 mapping, CPL3 liveness, SMP and physical validation. PR remains Draft/Open/Unmerged.

### Finite EVENT deadline owner and worker expiry — 2026-12-12

- Added `PROS_THREAD_WAIT_DEADLINE` as a typed registration-owner kind and appended deadline metadata to `struct pros_thread`; initialization, active-registration validation, and retired-registration validation now require consistent metadata.
- Added `object_event_wait_block_until(event, absolute_pit_tick_deadline)`. Finite EVENT waits publish both the EVENT link and a deadline link in the same coordinated registration before arming. Infinite waits continue to use the existing EVENT-only path.
- The deadline link is owned by the waiting thread's existing refcounted THREAD object and shares `object_handle_lock`; no parallel refcount or second wait coordinator was introduced.
- Added a lock-protected bounded heap service in `object.c`. It reserves deferred-worker capacity and takes a thread strong reference before claiming `TIMED_OUT`. The queue entry remains published until common coordinator drain detaches the exact generation/link, so cancellation, signal, timeout and revocation still arbitrate through the same single-winner coordinator.
- The worker polls deadline expiry in worker context. The timer IRQ only advances ticks; a lock-free earliest-deadline hint lets the existing CPL3 scheduler handoff gate select the READY worker when a deadline becomes due. No heap walk, object lock, completion claim, usercopy, allocation or reference release occurs in timer IRQ context.
- Added a bootstrap kernel regression that blocks on a finite EVENT deadline and verifies worker completion, exact TIMED_OUT result, link detach, queue/refcount cleanup and cleared deadline metadata.
- Added source-contract guards for the production deadline owner, worker polling, scheduler hint and boot regression.

**Validation boundary:** Security Architecture passed at the initial implementation checkpoint before the final bootstrap timeout regression and final source-guard additions. The exact-head Build/Boot workflow for the later source checkpoint is still required. The finite-deadline path is currently EVENT-only; IPC finite deadlines, public Windows HANDLE wait syscall/usercopy/result mapping, production WaitAny/WaitAll deadline sets, mixed randomized stress and SMP synchronization remain open. The object/registration locks and deadline heap remain UP-only. PR #767 must remain Draft/Open/Unmerged until exact-head CI and the remaining gates pass.


### Deadline queue fail-closed hint refresh — 2026-12-12

- Hardened `deadline_owner_publish_locked()`: when bounded heap insertion rejects a full or inconsistent queue, the owner now refreshes the lock-free earliest-deadline hint before returning failure.
- A valid queue refresh publishes its actual earliest deadline; an inconsistent queue peek publishes the fail-closed zero hint. This prevents a stale `UINT64_MAX`/future hint from masking queue corruption and leaving the deferred worker asleep.
- The source-contract regression now extracts the deadline publish function and requires the refresh call in that function.
- This does not make the deadline heap SMP-safe and does not extend finite deadlines to IPC or production WaitAny/WaitAll.


### Finite IPC deadline registration — 2026-12-12

- Added `ipc_channel_wait_until(channel, thread, absolute_pit_tick_deadline)` while preserving the existing infinite `ipc_channel_wait()` API and its pre-worker legacy fallback.
- The coordinated IPC path now begins with one link for infinite waits or two links for finite waits. It publishes the IPC owner link under the channel lock, then attaches the shared typed deadline owner while the registration is still ARMING, before the coordinator may block the thread.
- Deadline attachment reuses the common thread registration, owner operations, bounded deadline heap, deferred worker and single-winner completion arbitration. It does not add an IPC-specific timer or duplicate timeout queue.
- Added a distinct internal `PROSENJIT_IPC_ETIMEOUT` result when the shared coordinator wins with TIMED_OUT. Finite waits fail closed if the deferred worker is unavailable; they never fall back to an unbounded legacy wait.
- Source-contract checks require the two-link finite registration, shared deadline attachment, and timeout result mapping.

**Validation boundary:** this is the kernel IPC wait API foundation, not yet a guest-visible finite receive/wait syscall. A dedicated IPC timeout boot regression, Windows HANDLE syscall/usercopy/LastError mapping, CPL3 finite-wait stress, WaitAny/WaitAll deadline sets, and SMP synchronization remain open. Exact-head CI must validate these changes before any pass is claimed.


### Guest HANDLE wait syscall and saved-frame continuation — 2026-12-12

- Added ABI syscall number `PROSENJIT_SYS_HANDLE_WAIT = 20`, `INFINITE`, and Win32-compatible `WAIT_OBJECT_0`, `WAIT_TIMEOUT`, and `WAIT_FAILED` result constants.
- The syscall accepts a guest Windows HANDLE and a Win32 DWORD timeout in milliseconds. It requires `SYNCHRONIZE` guest access, an EVENT object type, and the corresponding native `PROSENJIT_CAP_READ` authority. The acquired object reference is released on immediate, error, and blocked paths.
- Timeout zero uses the existing event try-acquire path; finite timeouts use `timer_win32_timeout_deadline()` and the shared deadline owner; `INFINITE` uses the same EVENT coordinator without a deadline link.
- Blocking waits publish a private continuation token before registering the wait. After the common coordinator drains every owner link, the scheduler rewinds the saved CPL3 syscall frame to the wait instruction with that private token in RAX. The dispatcher consumes the already-published `thread->wait_completion` result and returns the Win32 wait status. It does not re-enter the event wait, so an auto-reset event cannot be consumed twice.
- Synchronous completion during ARMING is distinguished from an immediate signaled probe by the wait generation; a deadline that wins during ARMING therefore returns `WAIT_TIMEOUT`, not `WAIT_OBJECT_0`.
- Source-contract guards cover the syscall ABI, guest/native rights checks, timer conversion, infinite and finite wait paths, private continuation token, and terminal outcome mapping.

**Validation boundary:** this syscall currently waits on one EVENT HANDLE. Process/thread waitable HANDLE types and production WaitAny/WaitAll guest ABI remain open. A dedicated CPL3 test must verify signal, auto-reset single-consumption, manual-reset persistence, finite timeout, timeout-vs-signal races, cancellation/revocation and saved-frame continuation. User-mode Win32 `GetLastError` mapping and full compatibility-layer integration remain open. The object locks and deadline heap are still UP-only; this work does not establish SMP safety.

- Extended `syscall_selftest()` so a process with a zero syscall policy must receive `EPERM` for `PROSENJIT_SYS_HANDLE_WAIT`; the source-contract script also requires this regression guard.


### Finite deadlines for production multi-EVENT WaitAny/WaitAll — 2026-12-12

- Extended the production multi-EVENT registration transaction with an optional absolute PIT-tick deadline link.
- The same coordinated registration now owns every EVENT link plus its deadline link; the deadline is published only after all EVENT links, and the worker drains all links before the syscall continuation can resume.
- Immediate WaitAny/WaitAll success remains atomic under the EVENT owner lock. Finite blocked waits use the same deadline owner and single-winner coordinator as single-EVENT waits; timeout does not consume auto-reset state.
- The original infinite-wait API remains source-compatible. Added `object_event_wait_many_until()` for finite WaitAny/WaitAll callers.
- This is a kernel API integration slice only. The guest HANDLE array syscall, bounded usercopy, Win32 WAIT_OBJECT_0 + index / WAIT_TIMEOUT / WAIT_FAILED mapping, LastError mapping, CPL3 end-to-end multiwait tests and SMP proof remain open. Exact-head CI is required before this change is considered validated.


### Guest WaitForMultipleObjects syscall integration — 2026-12-12

- Added ABI syscall 21 for a bounded array of guest Windows EVENT HANDLEs, with explicit count (1–64), WaitAll boolean and Win32 millisecond timeout.
- The complete HANDLE array is copied through `copy_from_user()` into a fixed-size kernel buffer before any HANDLE lookup or wait registration. Invalid counts, flags, pointers, object types, access rights, or native READ authority fail closed.
- Each guest HANDLE requires SYNCHRONIZE access and resolves only to an EVENT object. Duplicate underlying EVENT objects are rejected by the existing production wait-set validator.
- The syscall uses the production coordinated WaitAny/WaitAll API, including its finite-deadline variant. Every temporary lookup reference is released after the wait API has either retained owner references for all published links or completed synchronously.
- On completion, WaitAny returns `WAIT_OBJECT_0 + index`; WaitAll returns `WAIT_OBJECT_0`; timeout returns `WAIT_TIMEOUT`; validation, cancellation, revocation or coordinator failure returns `WAIT_FAILED`. The common saved-frame continuation now carries the winning index from the coordinator.
- This does not yet prove end-to-end Win32 compatibility: no user-mode `WaitForMultipleObjects()` wrapper or `GetLastError()` implementation is present in the repository tree. CPL3 guest execution tests for 1/64 handles, invalid user arrays, signal races, auto-reset reservation, cancellation/revocation and saved-frame continuation remain required. SMP remains unvalidated.

- The private continuation token returns `WAIT_OBJECT_0 + winner_index` for WaitAny, while preserving plain `WAIT_OBJECT_0` for WaitAll and single-EVENT waits (which carry no winner index).
- The zero-policy syscall self-test also denies ABI syscall 21.


## Process/thread state publication hardening — 2026-12-14

A focused source audit before adding PROCESS/THREAD wait-owner queues found that
the public `process_set_state()` and `thread_set_state()` helpers wrote the
state fields without entering the IRQ-exclusion domain used by their retained
HANDLE signaled-state queries. The main exit/termination paths already publish
terminal states with interrupts disabled, but these public helpers left a
second mutation path outside that contract.

- `process_set_state()` now validates and publishes under
  `process_irq_save()/process_irq_restore()`, matching
  `process_object_is_signaled()` and process lifecycle serialization.
- `thread_set_state()` now validates run-queue membership and publishes under
  `thread_irq_save()/thread_irq_restore()`, matching
  `thread_object_is_signaled()` and scheduler/reaper serialization.
- Added source guards to the wait-coordinator lifecycle script so both setters
  must retain their matching IRQ critical sections.
- This is a prerequisite hardening slice only. It does not add PROCESS or
  THREAD waiter queues, signal-to-worker notifications, blocking HANDLE waits,
  Win32 wrappers, or SMP synchronization. The process and thread registries
  remain UP-only.

Exact-head Build/Boot and Security Architecture checks are required for this
change; no validation is claimed in this section until those runs complete.


## 2026-12-14 — Generic PROCESS/THREAD/EVENT guest wait dispatch

A source cross-check found that `object_waitable_wait_many()` was declared
but had no implementation, while syscall 20/21 still required
`PROS_OBJECT_EVENT`. This left the PROCESS/THREAD owner-operation tables
disconnected from the guest HANDLE wait ABI even though SYNCHRONIZE access
accepted those object types.

The new generic dispatcher maps the three supported object types to their
existing typed owner tables, publishes one registration link per object,
and appends the existing deadline link only for finite waits. It preserves
single-owner lock ordering by locking one owner at a time. The immediate
WaitAll path performs all readiness checks before consuming any auto-reset
EVENT; the blocking WaitAll path continues to use the existing EVENT
reservation and post-detach handoff protocol.

CPL3 boot fixtures now exercise the current PROCESS and THREAD handles plus
mixed PROCESS/EVENT and THREAD/EVENT WaitAll timeout rollback. This is an
implementation and regression addition, not yet a validation claim until
exact-head CI completes.

The Win32 API wrapper/TEB LastError boundary remains deliberately separate:
the repository has no Windows user-mode PE runtime or TEB. Kernel wait
syscalls return the documented WAIT result constants; a future user-mode
runtime must own thread-local LastError semantics. The implementation remains
UP-only pending a separate SMP synchronization design.
