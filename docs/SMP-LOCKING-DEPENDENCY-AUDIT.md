# SMP Locking Dependency Audit

**Status:** Source audit only. No SMP lock primitive or multicore execution is claimed.
**Audited branch:** `feat/smp-ticket-lock-foundation-20261214`
**Audited HEAD:** `9baa85ca623c2ef56231d5ce6387dd08eae9b2cc`
**Related PR:** [#790](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/790)

## Verified baseline

- The branch's CPU topology registry validates topology invariants, but topology validation is not a scheduler or memory synchronization mechanism.
- `kernel/ipc.c` has a channel-local atomic test-and-set lock. It saves RFLAGS, executes local `cli`, spins with `pause`, releases the lock, and restores IF only when IF was set on entry.
- `kernel/pci.c` has a separate PCI configuration lock with the same local IRQ-save/disable and atomic test-and-set pattern. Multi-register PCI transactions use raw config accessors while holding this lock.
- These two locks are separate implementations; no common ticket-lock or IRQ-save lock API was found in the audited paths.
- FatFs provider serialization is a fail-fast atomic busy gate, not a general scheduler-aware mutex.
- `kernel/thread.c` explicitly describes its stack-slot allocator as single-CPU until scheduler/run-queue locking exists. The run queue, current-thread pointer, thread registry, thread state transitions, and stack-slot bitmap have no shared SMP guard in the inspected implementation.
- `kernel/memory.c` updates page allocation bitmaps, user-page bitmap, free-page count, and failed-allocation count without a shared SMP guard.
- `kernel/paging.c` mutates the shared kernel page-table hierarchy without a shared SMP guard. Its leaf invalidation uses local `invlpg`; no TLB-shootdown implementation was located in the audited source search.
- Interrupt entry stubs execute `cli`, which disables maskable interrupts only on the executing CPU. It does not serialize another CPU.
- `kernel/paging.c::alloc_table()` calls the physical allocator. Kernel page-table rollback/free paths can call the PMM while mutating page tables, so any future lock design must define a consistent VMM-to-PMM nesting order and avoid reverse acquisition.
- Thread stack creation composes PMM allocation and kernel page mapping; stack release composes unmap and PMM free. These operations currently rely on the single-CPU execution model.

## IPC/scheduler interaction — corrected interpretation

`ipc_channel_wait()` disables local interrupts before taking the channel lock, calls `thread_block()`, publishes the waiter, then releases the lock. `thread_block()` only changes the current thread's state; it does not context-switch. Therefore the previously suggested local-timer-preempts-a-blocked-waiter-while-it-owns-the-channel-lock scenario is not supported by this inspected single-CPU path.

The separate SMP concern remains real: `ipc_channel_send()` and `ipc_channel_wake_one()` call `thread_wake()` while holding the channel lock. `thread_wake()` mutates thread state and the global run queue, which currently has no scheduler-wide SMP guard. The channel lock protects channel fields, not the scheduler's global structures. This must be redesigned as one coordinated wait/wake protocol before APs can execute scheduler code.

## Required implementation order

1. Define an architecture IRQ-save/restore contract, including exact preservation of IF and nested caller state. Keep NMI handlers out of ordinary spinlock paths.
2. Define a scheduler guard and atomic waiter-registration/BLOCKED transition/wakeup/cancellation protocol. No scheduler lock may be held across a context switch.
3. Establish lock ordering for IPC channel state, scheduler state, thread registry, stack-slot allocator, PMM, VMM, PCI configuration, and provider gates. Audit every call path before converting any lock.
4. Make PMM bitmap/counter updates SMP-safe, including allocation/free/user-page bookkeeping and rollback.
5. Make kernel page-table mutation SMP-safe and design cross-CPU TLB invalidation before enabling remote address-space use or reclaiming mappings.
6. Make thread registry, run queue, current-thread ownership, thread state transitions, and stack-slot allocation SMP-safe.
7. Only after all prior gates pass may AP scheduler participation be enabled. AP online publication must follow installation of that CPU's private descriptor/stack/local state.

## Non-goals and safety gates

- Do not introduce a global lock around allocation, page-table operations, or scheduler context switching.
- Do not assume local `cli` is an SMP lock.
- Do not call blocking operations while holding a spinlock.
- Do not acquire a scheduler lock from NMI context.
- Do not free/unmap memory for remote CPUs until TLB invalidation and acknowledgement semantics exist.
- Do not mark APs online or start AP scheduling while PMM, VMM, and scheduler invariants remain single-CPU.

## Validation boundary

The exact audited HEAD has Build/Boot and Security Architecture workflows passing (runs [49253160184](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/49253160184) and [49253160144](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/49253160144)). These are repository CI results, not proof of SMP correctness. No new code or runtime behavior is introduced by this audit document.
