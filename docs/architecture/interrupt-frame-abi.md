# Interrupt-frame ABI and scheduler hand-off contract

**Status:** Source-backed implementation contract. This document describes the current main-branch C/assembly interface; it is not a claim that SMP scheduling or all multi-vCPU runtime gates are complete.

## Frame layouts

The common saved-register prefix contains 15 general-purpose registers in this memory order:

`RAX, RBX, RCX, RDX, RSI, RDI, RBP, R8, R9, R10, R11, R12, R13, R14, R15`

The CPU return tail depends on the privilege level:

| Entry kind | Tail after the 15 GPRs | Total |
|---|---|---:|
| CPL0 | RIP, CS, RFLAGS | 18 qwords |
| CPL3 | RIP, CS, RFLAGS, user RSP, user SS | 20 qwords |

`struct pros_interrupt_frame` reserves the maximum 20-qword shape. `PROS_INTERRUPT_FRAME_KERNEL` and `PROS_INTERRUPT_FRAME_USER` distinguish which tail is valid. Compile-time assertions in `kernel/include/thread.h` pin the RIP, user-RSP, and total-size offsets.

## Entry and return paths

- `isr128` saves the 15 GPRs, determines the origin privilege from the saved CS, switches to kernel GS for CPL3 entry, and calls `syscall_dispatch` with the GPR and CPU-frame pointers.
- The internal syscall block sentinel routes the entry through `thread_schedule_interrupt`; ordinary syscall returns restore the original saved registers.
- `isr32` adds synthetic vector/error qwords before the saved GPR frame, calls the timer dispatcher and preemption decision, acknowledges the PIC before scheduling, and passes a typed frame pointer to the scheduler.
- When no switch occurs, `isr32` discards exactly the synthetic vector/error pair before restoring registers and executing `iretq`. A switched frame uses the scheduler's saved-frame layout and does not contain those synthetic words.
- `timer_should_preempt` currently requests a scheduling decision on each tenth timer tick after the first tick. The assembly entry preserves that decision across the PIC EOI call.

## Frame ownership and validation

CPL3 frames are copied into `thread->user_interrupt_frame_storage`, because the transient syscall/interrupt entry stack is reusable. CPL0 frames remain on the owning kernel stack; a same-CPL IRET does not restore RSP from the IRET frame. Before selecting a saved frame, the scheduler validates its declared kind and selectors. The USER frame additionally requires the expected user CS/SS, a canonical user RSP, the reserved RFLAGS bit, and rejects selected privileged RFLAGS bits.

A thread's saved-frame pointer and `interrupt_frame_kind` must describe the same frame. A missing, stale, or mismatched frame is not a valid resume target.

## IPC blocking and wakeup

For CPL3 blocking receive, `syscall_dispatch` clears any stale saved-frame reference and publishes the blocked syscall identity before registering the channel waiter. The scheduler then copies the fresh CPL3 entry frame into thread-owned storage and rechecks the blocked waiter. A wake writes the syscall return sentinel into the stable saved frame, rewinds RIP by the two-byte `INT 0x80` instruction length, and queues the thread. The receive path retries after it resumes.

This handles the documented single-CPU publication window and the queue-already-nonempty retry case. It is not proof of an SMP-safe atomic block/wake protocol.

## Explicitly unverified or deferred

- SMP-safe serialization of channel waiters, scheduler/run-queue mutations, frame publication, and wakeup.
- CPU migration/affinity and per-CPU ownership of active kernel and IST stacks.
- Full multi-vCPU QEMU stress coverage for concurrent send, block, wake, and reschedule interleavings.
- Production idle-thread and scheduler-lifecycle behavior beyond the current tested fallback.

Do not disable working timer preemption merely to conceal an incomplete SMP contract. Keep SMP claims gated on the corresponding synchronization design and runtime tests.
