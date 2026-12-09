# Native Process Blocking-Wait Queue — Design Gate

Status: design only; no generic wait-queue implementation is claimed.

This document records the source-level dependency found while extending the nonblocking
`PROSENJIT_SYS_PROCESS_WAIT` ABI, selectively integrated from PR #773 into PR #758. The current implementation intentionally
returns `EAGAIN` for a live child. Do not change that behavior to block until every
invariant below is implemented and tested.

## Current source boundary

- `thread_block(void *wait_channel)` only marks the current thread BLOCKED and stores an
  untyped pointer. It does not register the thread in a typed wait object or switch context.
- `thread_wake()` publishes the saved syscall continuation before run-queue enqueue, but
  does not own queue removal or waiter lifetime.
- `thread_schedule_interrupt()` contains an IPC-specific post-frame-publication retry:
  it casts `wait_channel` to `struct pros_ipc_channel *` and calls
  `ipc_channel_wake_one()`. A process wait cannot safely place a process pointer in this
  field without changing that dispatch contract.
- IPC owns a separate bounded waiter list, channel lock, waiter pin and cancellation path.
  The current IPC work in PRs #715/#717 and lifetime hardening #704/#673 must be reconciled
  before changing its internals. Do not copy the IPC implementation into process.c.
- The supported scheduler is single-CPU. Local IRQ exclusion is not an SMP lock.
- CPL3 timer preemption is disabled. A blocked syscall can still yield through the existing
  interrupt/syscall scheduler path, but this does not imply arbitrary user preemption.

## Required generic wait-object contract

A future scheduler wait abstraction must provide a typed wait-object registration with:

1. A stable wait-object identity and explicit owner/reference lifetime.
2. A bounded or otherwise allocation-safe FIFO waiter collection.
3. A single-CPU IRQ-safe guard for the condition check, waiter registration,
   BLOCKED-state publication and wake transition. The API must preserve the caller's
   previous interrupt-enable state.
4. An atomic condition-check/register protocol so child exit cannot occur between the
   parent's observation of a live child and publication of its waiter.
5. A post-interrupt-frame-publication retry path for early wakeups. A wake arriving before
   the syscall frame is captured must remain pending; it must not rewind a stale frame.
6. Exactly-once wake and queue detachment. Duplicate wake, stale waiter, malformed
   backlink and run-queue enqueue failure must leave a recoverable, truthful state.
7. Cancellation integrated with thread/process termination preflight. No waiter link or
   owner reference may survive stack/thread reclamation.
8. A typed dispatch in the scheduler; never cast an untyped `wait_channel` to an IPC
   channel or process pointer based on assumptions.
9. An explicit policy for no runnable successor and for wakeup when the waiter has already
   been quarantined or its process has exited.
10. A documented future SMP contract before any multi-CPU use; UP IRQ masking alone is
    insufficient.

## Native process-wait protocol after generic support exists

- The caller may wait only for a direct child; PID ownership is checked under the same
  lifecycle guard used to observe the child state and register the waiter.
- If the child is already ZOMBIE, copy the exit status to validated user memory before
  beginning destructive reap. Preserve the current PR #758 guarantee that failed copy-out
  leaves the zombie retryable.
- If the child is live, register the current thread against that child's exit condition,
  publish the blocked syscall identity, then block atomically with the condition check.
- Child exit must publish the exit code and ZOMBIE state before selecting/waking waiters.
  Wakeup is a notification to retry the wait syscall, not permission to reap without
  rechecking parent-child ownership and the child state.
- Multiple waiters must have deterministic semantics. Recommended initial policy: exactly
  one registered waiter per child; reject a second waiter with a defined error until
  multi-waiter semantics are designed.
- If the waiter is cancelled or the parent exits, remove its registration before the
  thread stack can be reclaimed. Child exit and parent cancellation must not both consume
  the same waiter.
- The process object must remain registered and alive while any wait registration refers
  to it. Reap must refuse while waiters remain or must detach them through a defined
  cancellation path.
- Reaping remains a separate transaction: status copy-out, thread/handle/address-space
  preflight, resource teardown and registry removal must preserve retryability.

## Implementation order

1. Reconcile and land the current IPC waiter lifecycle dependencies (#704/#715/#717 and
   related lifetime fixes) without importing divergent historical branches.
2. Design and implement a typed generic scheduler wait-object API with unit/self-tests for
   lost wakeups, early wake, duplicate wake, cancellation, enqueue failure and owner lifetime.
3. Migrate IPC to the typed API only in a separately reviewed change, preserving reservation
   and waiter-pin semantics.
4. Add process-exit wait registration/wakeup on the same generic API; keep syscall ID 16
   nonblocking until real CPL3/QEMU tests demonstrate blocking and wake/retry behavior.
5. Add tests for direct-child authorization, live-child blocking, child-exit wake, parent
   termination cancellation, duplicate wait, invalid status pointer, retryable reap and
   multiple waiters according to the chosen policy.
6. Re-run warnings-as-errors, Security Architecture, ISO QEMU and native BIOS QEMU as
   required by the changed paths. Test the exact PR head; never infer a pass from a parent
   commit or an unrelated IPC test.

## Explicit non-goals

This design does not add process termination, signals, parent reparenting, SMP scheduling,
CPL3 timer preemption, or a userspace process manager. It does not alter the stable syscall
ID 16 or claim that blocking wait is implemented.

## Dependency audit checkpoint — 2026-12-09

The open IPC work was re-fetched before planning the generic wait-object implementation.
The currently advertised branch ancestry is:

| PR | Head branch / SHA | Base branch / SHA | Role |
|---|---|---|---|
| #703 | `audit/thread-termination-ipc-waiter-lifetime-20261202` / `8f8d189b175dcce9d79f35068b14d2ce009d4de7` | `fix/address-space-destroy-preflight-20261202` / `a21271978691db30a86ce4a3e67bac3bfb60e53f` | Thread-termination waiter-lifetime audit |
| #704 | `fix/ipc-waiter-channel-pinning-20261202` / `72ef1147dee0c79c304a119b0ea66bcd467fc631` | #703 head / `79d014bcc2ad0ae4f097d3e8846a286c8a0b3588` | Channel owner pin and cancellation validation |
| #715 | `feat/ipc-reservation-waiter-lifetime-20261202` / `b0e0cce101d50f4ab4eb4632160ead5fe6320e89` | #704 head / `72ef1147dee0c79c304a119b0ea66bcd467fc631` | Reservation-safe receive/waiter lifecycle |
| #717 | `test/cpl3-blocked-ipc-iretq-current-stack-20261202` / `ecec57a1e91d8c51a534453af6e749ce1a1e08c0` | #715 head / `b0e0cce101d50f4ab4eb4632160ead5fe6320e89` | CPL3 blocked IPC wake/IRETQ integration regression |

PR #673 (`fix/ipc-waiter-channel-lifetime-20261201`, head
`2bb37559e192abbe5cf70abe378a414644de5a0e`) is a separate open lifetime branch based
on `audit/phase1-lifetime-ownership-20261201`; it is not an ancestor of #703–#717.
Do not combine its changes by copying files or assuming its branch is integrated.
Compare its final source semantics against the #704/#715 chain before any eventual
integration, and retain only one authoritative implementation of channel pinning.

All four #703–#717 PRs and #673 were still Open/Draft at this checkpoint. Their branch
ancestry is not evidence that they are merged into #749 or #773. PR #773 remains based
on #749, not on the IPC chain. Consequently, this design document is an audit of
prerequisites, not a claim that those prerequisites are present in the process-wait
branch.

**Next safe gate:** reconcile #673 against #704, then validate the complete #703 → #704
→ #715 → #717 chain at its exact current head. Only after the IPC lifetime/reservation
contract is authoritative and integrated should a new generic scheduler wait-object
branch be created. Do not stack generic wait work on an unverified or divergent IPC
base, and do not change syscall ID 16 from nonblocking in the meantime.


## Native launch-stack integration audit — 2026-12-09

A separate audit of the active VFS-backed native-launch work found this exact dependency
chain, all still Open/Draft at the checkpoint:

| PR | Head SHA | Base SHA | Scope |
|---|---|---|---|
| #749 | `869170c4d6619ca5b67db434fd69bd2bbb95fafa` | `7bb921612a22a831d659875987a459d54be884aa` (main) | Native ELF spawn, transactional reap and executable admission foundation |
| #750 | `dd50676202aed56bd42d31567d7342da837e8e03` | #749 head | VFS read+execute open authorization |
| #751 | `c68bad9dd790a46bfcaf32a1dc05befebf8947e2` | #750 head | Exact-SHA-256 local executable trust authority |
| #752 | `42b7dc6582a90166b33ef1df97b51f9f5e08bd2e` | #751 head | Provider trust capability and digest-bound VFS admission |
| #753 | `0cc2768ab530d52489925a894a21ddee06507b58` | #752 head | Persistent mount lifetime references |
| #756 | `dd8e3a48a7d606c4a32d47a454584de9d21e934b` | #753 head | Process root-mount retain/inherit/release (rebased replacement for #754) |
| #757 | `3639777b6f323eb5b21ac1a9e970a03ebdd3aca9` | #756 head | Stable provider snapshot, authoritative size and metadata (rebased replacement for #755) |
| #758 | `b3d95e41b7237fd373d326493cf183e744428059` | #757 head | Transactional VFS path-spawn and CPL3 lifecycle integration |

PRs #754 and #755 are closed as superseded by #756 and #757 respectively; do not revive
the stale branches. Exact-head Build/Boot and Security Architecture runs were successful
for #749–#753 and #756–#758. For #758 head `b3d95e41...`, Build/Boot run
`47351035393` passed kernel build, ISO QEMU and native BIOS QEMU; Security Architecture
run `47351035400` passed. Hosted QEMU is not physical-hardware certification.

PR #758 is a descendant of #749 with 76 commits beyond the #749 head. PR #773 is a
separate 10-commit sibling from the same #749 base. The compare result is **diverged**
with merge base `869170c4d6619ca5b67db434fd69bd2bbb95fafa`; the branches overlap in
`docs/NATIVE-SPAWN-CONTRACT.md`, `kernel/include/process.h`, and `kernel/process.c`.
Therefore do not merge #773 directly alongside #758 or assume its process-wait changes
are already present in the VFS path-spawn branch. Integrate #749 → #750 → #751 → #752
→ #753 → #756 → #757 → #758 first. Then port only #773's syscall ID 16,
`process_wait_user()`, and tests onto the integrated head, reconcile its process-wait
changes with owned process-slot teardown, and rerun exact-head CI. Keep #773 Draft and
nonblocking until that work is complete.

This launch-stack ordering is independent of the IPC wait-object prerequisite chain
above. It does not authorize generic blocking wait: #703 → #704 → #715 → #717 and the
separate #673 lifetime branch still require their own source reconciliation and
integration before scheduler wait internals can be changed.


## PR #673 semantic reconciliation — source-level checkpoint 2026-12-09

The #673 vs #704/#717 comparison is not a simple duplicate/superseded relationship. The
current #717 IPC source and #673 share byte-identical implementations for the complete
`ipc_channel_receive_reserve()` body (including the busy-reservation waiter detach) and
`ipc_channel_cancel_waiter()`. Both also enforce channel refcount greater than linked
waiter count, waiter backlinks, and release a waiter-owned channel pin after detach.
Those IPC behaviors are already present in the #715/#717 line; do not cherry-pick the
#673 IPC file or duplicate those fixes.

However, #673 contains additional lifecycle code not present in the inspected #717
`kernel/thread.c` snapshot:

- #673 adds `thread_invalid_frame_cleanup()`, which preflights and cancels a linked IPC
  waiter before marking a thread DEAD; if cancellation cannot be proven safe, it
  quarantines the thread as BLOCKED with the waiter link/pin intact. #673 calls this from
  invalid interrupt-frame handling and includes malformed-link, recoverable-link and
  stale-backlink self-tests. The inspected #717 source has no corresponding helper or
  call sites. This is a candidate safety gap to resolve before treating #717 as the
  authoritative final thread-lifetime contract.
- #673 strengthens `process_exit()` with process-registry validation and explicit
  rejection of unregistered/orphan process objects before lifecycle mutation. The
  inspected #717 version has the waiter preflight/IF-off transaction but does not show
  this registry gate. Reconcile it against the current process registry invariants and
  the newer native-spawn/process ownership stack; do not transplant the whole function.
- #673 adds direct self-test fixture pins for synthetic waiter links in security,
  process and thread tests. These are test-fixture accounting updates; they must be
  checked against the corresponding fixtures in the #717 head rather than copied
  blindly.

The commit graph remains divergent (#673 and #717 have a common merge base but hundreds
of unrelated commits). Source inspection confirms both already carry the same core
reservation-detach behavior, while the two lifecycle items above remain candidates for
selective port/review. Next safe gate: extract the #673 invalid-frame cleanup invariants
and process-registry preflight into a small isolated follow-up based on the integrated
#717 head, after verifying whether the newer source has an equivalent path under a
renamed helper. Add focused regressions for malformed waiter quarantine and rejection
of unregistered process exit. Do not merge #673 wholesale or change generic scheduler
wait internals yet.


## Unified process syscall allocation and docs-only integration — 2026-12-09

- The Phase-2 file-descriptor ABI occupies syscall IDs 9–15. The nonblocking direct-child PROCESS_WAIT syscall is therefore ID 16; native PROCESS_SPAWN, SPAWN_CLEANUP_RETRY and direct-child TERMINATE are IDs 17, 18 and 19 respectively.
- PR #758 now carries PROCESS_WAIT=16 and passed exact-head Build/Boot run 48373606602 plus Security Architecture run 48373606574 at `156eb5e9a8a35e5383d11e4fef17ddd58afe4d5f`.
- PR #776 adds spawn ID 17 and cleanup retry ID 18; PR #777 adds direct-child force-terminate ID 19. Neither adds blocking wait semantics.
- This document remains a design gate only. The implementation portions of the former PR #773 branch are already integrated into #758; the design document is retained as a docs-only follow-up and must not reintroduce duplicate process code.
