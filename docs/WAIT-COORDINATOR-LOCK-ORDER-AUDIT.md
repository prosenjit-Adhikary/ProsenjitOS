# Wait Coordinator Lock-Domain and SMP Readiness Audit

Audit date: 2026-12-11  
Branch: `phase2/waitability-finalization-20261211`  
Audited HEAD before this document: `ca70d98bb48626f97994a8ee670ccc60d3835ed6`

## Scope

This is a source audit of the synchronization domains touched by coordinated waits. It is not an SMP implementation and does not authorize enabling AP scheduling. The audit deliberately distinguishes a lock that protects its own object from global scheduler/process state that is only protected by local interrupt masking.

## Observed synchronization domains

| Domain | Source evidence | What it protects | What it does not prove |
|---|---|---|---|
| Thread/scheduler IRQ exclusion | `kernel/thread.c: thread_irq_save/restore` | Prevents local interrupt re-entry while manipulating scheduler/thread structures on the current CPU. | It is not a cross-CPU lock. |
| Scheduler and thread registry | `kernel/thread.c: runq_head, runq_tail, current_thread, thread_registry` | Global runnable queue, current-thread pointer, and registry. | No scheduler-wide atomic lock or per-CPU current-thread model is present in the audited source. |
| Process IRQ exclusion | `kernel/process.c: process_irq_save/restore` | Local interrupt exclusion plus a global `process_irq_depth` counter used by callback-context checks. | The depth counter is not a mutex and is not CPU-local; it cannot serialize two CPUs. |
| Process registry/current process | `kernel/process.c: process_list, current_process` | Process lookup, registration, lifecycle, and current-process state. | Local CLI does not serialize remote CPUs. |
| Object/handle owner lock | `kernel/object.c: object_irq_save/restore` | A global atomic spinlock around object references, handle tables, and owner queues managed in this file. | It does not protect scheduler run-queue or process-registry mutations performed outside this lock. |
| Wait coordinator | `kernel/include/wait_completion.h: pros_wait_coordinator_lock/unlock` | Short state/result/publication/drain-accounting transitions for one registration. | It does not own owner links, object references, or scheduler state. |
| Deferred worker queue | `kernel/include/wait_completion.h: pros_wait_deferred_queue` | Bounded token/reservation queue state and its reference-transfer protocol. | Queue serialization does not make the scheduler or process registry SMP-safe. |

## Lock-order constraints established by the implementation

1. **Never acquire an owner lock while holding the coordinator lock.** Drain takes a coordinator snapshot, drops that lock, then acquires one owner lock at a time. Do not change this into coordinator-to-owner nesting.
2. **Owner callbacks may claim the coordinator while holding their own owner lock.** This creates the permitted short direction owner-lock → coordinator-lock. Coordinator operations must not call back into an owner while that lock is held.
3. **Do not hold two owner locks simultaneously.** EVENT, IPC, PROCESS, THREAD, and timeout links are drained independently. Release/finalizer dispatch must happen after dropping the owner lock.
4. **Do not invoke scheduler publication from an owner-locked callback.** Owner notification claims and retains the waiter/token; deferred completion drains links before publishing READY. Keep legacy single-owner compatibility paths distinct where they still use their historical contract.
5. **Object finalizers must remain outside `object_handle_lock`.** `object.c` detaches finalizer events under the lock and dispatches them after unlock. Preserve that separation.
6. **Treat process/thread IRQ nesting as UP-only.** `process_irq_depth` is a single global scalar; `thread_irq_save` is only local CLI. Neither may be re-labelled as an SMP lock.

## Concrete SMP blockers

- `runq_head`, `runq_tail`, `current_thread`, and `thread_registry` are global. A second CPU could mutate/read them concurrently even with interrupts disabled on the first CPU.
- `process_list`, `current_process`, `next_pid`, process-owned descriptor pools, and the global process IRQ-depth counter are not protected by a cross-CPU process lock or per-CPU execution state.
- A global scheduler spinlock cannot safely be inserted only inside `thread_irq_save`: nested scheduler entry, IRQ nesting, owner-lock callbacks, and process teardown need one designed lock protocol and a complete call-graph order audit.
- A spinlock must not be held across a context switch, blocking wait, provider callback, finalizer, or any path that can wait for work requiring that same lock.
- AP startup/per-CPU initialization and CPU-local current-thread/IRQ-depth state are prerequisites, not optional validation details.

## Required implementation sequence before claiming SMP

1. Establish CPU identity and AP lifecycle; initialize per-CPU current-thread, interrupt nesting, and scheduler state before an AP can run kernel work.
2. Specify IRQ-save spinlock semantics, including recursion policy, lock rank/order, interrupt/preemption rules, and ownership assertions. Do not emulate recursion with a process-global counter.
3. Convert scheduler run queue, thread registry, current-thread access, and stack/context-switch handoff as one coherent change.
4. Convert process registry/current-process and owned-slot/ID allocation under an explicit lock order relative to scheduler and object locks.
5. Audit object, EVENT, IPC, PROCESS/THREAD wait-owner, timeout/deferred-worker, timer, teardown, and finalizer paths against that order. Add lock-rank assertions or equivalent diagnostics.
6. Add deterministic two-CPU tests for enqueue/dequeue, wake-vs-block, terminate-vs-wake, process unregister, owner detach, timeout-vs-signal, and queue saturation. Then run stress and exact-head CI/QEMU.

## Current safe boundary

The atomic coordinator and object-owner spinlock provide useful cross-CPU primitives for their own records. They do not establish whole-kernel SMP correctness. The current branch must remain explicitly UP-only until the complete sequence above is implemented and validated. Do not add a global lock around the existing IRQ helpers as a partial workaround.
