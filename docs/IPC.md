# ProsenjitOS IPC foundation

The current IPC layer provides a kernel-owned message/channel object with a
bounded, non-blocking ring buffer.

## Channel object

The IPC channel is a first-class kernel object of type PROS_OBJECT_IPC.
Each channel has eight message slots, and each message is limited to 64 bytes.

- ipc_channel_send() enqueues one message.
- ipc_channel_receive() dequeues the oldest message.
- PROSENJIT_IPC_EFULL reports a full queue.
- PROSENJIT_IPC_EEMPTY reports an empty queue.
- A receive with an undersized buffer does not consume the queued message.

## Capability model

An IPC channel can already use the existing capability-handle system.

- READ authorizes receiving.
- WRITE authorizes sending.
- DUPLICATE allows attenuated capability duplication.
- TRANSFER allows the existing copy/move capability-transfer primitives.

The current kernel API is exposed to CPL3 through capability-mediated send/receive syscalls. The syscall layer validates user ranges before copying data and checks READ/WRITE authority through the security intent pipeline. Blocking receive, scheduler handoff/wakeup, concurrency locking, fault-recoverable user-copy, and per-CPU fault state are implemented. User-space channel creation/lifecycle ownership remains outside this milestone.

## Next IPC milestones

1. Add user-space IPC channel creation and lifecycle ownership.
2. Add broader multi-process endpoint-transfer integration tests and production lifecycle handling.
3. Continue hardening SMP/process-lifecycle interactions around IPC.


## Blocking foundation

The kernel now has a bounded receiver wait queue. A receiver can associate its
thread with a channel and enter `PROS_THREAD_BLOCKED`; a later send wakes one
waiting receiver and returns it to the scheduler run queue. The CPL3 receive syscall now uses an internal block sentinel, switches to a runnable
thread through the interrupt-frame scheduler path, and retries the receive syscall
when a receiver is woken. Until an idle thread exists, receive refuses to block if
there is no runnable successor.


## Concurrency protection

Channel queue indices, message count, and receiver wait-list mutations are protected
by a small atomic lock. The current send and explicit wake paths call `thread_wake()`
while holding the channel lock; this means scheduler/run-queue mutation occurs inside
the channel critical section. Lock ordering and the saved interrupt-frame publication
protocol are not proven safe for SMP. Treat this as a single-CPU foundation, not as
an SMP-safe IPC implementation.
User-buffer copying is performed outside the channel lock. The CPL3 receive path
uses a reservation transaction so the queue head is not consumed until both
payload and output-length copyouts succeed.


## Validated user-copy layer

IPC syscall payloads now pass through shared `copy_from_user` and `copy_to_user`
helpers. Each helper validates the complete user range and required permissions before
performing the copy, and IPC queue locks are not held during user-memory access.
This reduces duplicated raw user-pointer dereferences. Range validation is not a
substitute for fault recovery: a concurrent unmap or page fault after validation is
handled by the exact RIP/CR2 fixup contract described in the following section.


## Fault-recoverable user copy

The shared user-copy layer uses a byte-copy assembly backend with a page-fault
fixup address. Recovery is accepted only when the active flag is exactly one, the
fixup RIP is nonzero, and both the saved RIP and CR2 match the currently armed
user-memory access instruction and expected user address; unrelated kernel faults
continue through the fatal exception path. The exception handler clears
all published recovery state before redirecting the saved RIP to the copy's error path.

Boot-time regression coverage exercises an unmapped source for `copy_from_user`, an
unmapped destination for `copy_to_user`, and a cross-page copy-out where the first two
bytes are verified as transferred before the next-page fault. It also verifies the exact
CR2, preservation of the original IST3 exception frame except for its RIP fixup, and
complete state cleanup after fault and successful copy-out. Copies are bytewise and are
**not atomic**: if a later byte faults, an earlier prefix may already have been transferred. Callers that need transactional semantics
must stage or reserve their higher-level operation and commit only after all copyouts
succeed (as the IPC receive reservation path does).

The fault-state record is global in the current single-CPU implementation. It is not
per-CPU despite the initialization function's historical name; it must become genuinely
per-CPU and switch with execution context before SMP support.


CI verification target: build workflow must execute both ISO and native BIOS QEMU boot tests for this milestone.

## Scheduler eligibility and no-successor handling

A queued thread whose owner becomes blocked or quarantined is retired from the
runnable queue as `PROS_THREAD_BLOCKED`, not misclassified as dead. The interrupt
scheduler also checks the currently interrupted thread before returning its saved
frame: it must not resume a thread whose process is no longer scheduler-eligible.
Because a dedicated idle thread is not implemented yet, this exceptional no-successor
case parks in an interruptible halt loop with `current_thread` detached; a later
interrupt can dispatch a newly runnable thread without overwriting the blocked
thread's saved interrupt frame. This is a single-CPU fallback, not a substitute for
a proper idle thread and synchronized wakeup semantics.


## Waiter ownership integrity (current hardening)

Every public queue/waiter operation validates the complete bounded waiter set
while holding the channel lock. Active entries must identify registered threads
in the BLOCKED state whose `wait_channel` points back to this exact channel;
duplicate entries, invalid/unregistered pointers, and non-NULL unused suffix
slots fail closed. Send, receive, wait, cancellation preflight, cancellation,
wake-one, and the synchronized count query all apply this integrity gate.

The boot-time IPC integrity self-test injects an over-capacity waiter count,
an invalid active waiter pointer, a duplicate/invalid suffix entry, and an
invalid message length. It verifies operations reject corrupt state and that
the invalid receive does not consume the queued slot or publish an output
length. The required Build/boot and Security workflows passed on commit
`d4db18de64d73b76e1007098bc914d35e4228bac`; the ISO and Native BIOS QEMU
paths both reached their expected terminal fail-stop regression marker.

## Current channel lifetime boundary

The current production test channel is kernel-owned static storage. Its initial
object reference is the kernel owner's lifetime reference; granted process
handles add references through the object/handle layer. The boot-only IPC
wait/cancel fixtures are static or stack-scoped test objects and are not
general-purpose dynamically allocated channels. There is not yet a user-space
channel creation/destruction API or a channel allocator/destructor that can
free channel storage when the last handle closes.

Consequently, the current implementation must not be described as having
general dynamic-channel lifetime management. Any future dynamic channel
creation milestone must add an explicit storage owner, waiter-held lifetime
references or an equivalent teardown exclusion protocol, and tests proving
last-handle close cannot free a channel while a thread remains registered as
its waiter. The existing channel lock and object refcount alone do not establish
that lifetime guarantee. All current synchronization claims remain scoped to
the single-CPU foundation; they are not an SMP guarantee.

## Channel pointer and queue-structure validation

Before an IPC operation acquires the channel lock or reads channel metadata, the
kernel verifies that the complete channel structure is mapped in
supervisor-writable memory. This protects teardown preflight from blindly
locking a corrupted `thread.wait_channel` pointer. The channel object header
must also retain the IPC type, zero reserved field, and a live object reference.

Under the channel lock, the queue validator checks ring geometry:
`tail == (head + count) % PROSENJIT_IPC_CAPACITY`. Slots outside the active
ring must have zero message length. The receive path separately checks the
active head message length against the fixed message limit immediately before
copying, and rejects corruption without consuming the queued slot or publishing
the output length.

Boot-time integrity tests cover invalid/non-canonical channel pointers,
invalid object headers, inconsistent ring indices, dirty inactive slots,
malformed waiter ownership, and oversized active message lengths. These checks
remain part of the current single-CPU foundation; they do not establish
SMP-safe channel lifetime or locking.


## Transactional receive copy-out

The CPL3 receive syscall now uses `ipc_channel_receive_reserve()`, copies the
staged payload and length to user memory with the fault-recoverable user-copy
helpers, and calls `ipc_channel_receive_commit()` only after both copyouts
succeed. If either copyout fails, `ipc_channel_receive_cancel()` releases the
reservation without consuming the message. A channel permits one outstanding
head reservation; other receives cannot consume that slot while it is reserved.
Waiter wakeup is deferred until the reservation is committed or cancelled, so
queued messages are not stranded behind a failed copy-out. Reservation tokens
are monotonic and stale/duplicate completion attempts are rejected.

The IPC integrity self-test covers reservation visibility, duplicate reservation
rejection, cancellation preserving the queued message, stale commit rejection,
and successful commit. This remains within the existing single-CPU synchronization
scope and does not provide dynamic channel lifetime management or SMP safety.


## Quarantine-aware waiter wakeup

A queued message must not be stranded because the first waiter belongs to a
quarantined process. The sender and explicit wake-one path scan the bounded
waiter array and remove only the first waiter whose thread wake succeeds;
ineligible waiters remain linked, and later eligible waiters can still run.

When a process is restored from a security quarantine, the unquarantine
transaction validates its blocked IPC waiter links and saved user frames.
For each channel it limits targeted wakeups to the number of queued,
unreserved messages that do not already have a READY/RUNNING waiter awaiting
its receive retry. A successful wake retains that thread's channel marker in
the bounded waiter array until the resumed receive attempt consumes, reserves,
or declines the message. This marker prevents a second unquarantine from
assigning the same queued message to another receiver. The receive path clears
the marker when the retry completes; it does not consume or reserve the
message merely by waking the thread.

The quarantine regression uses two processes waiting on one channel, with the
other process's waiter at the head. It queues the first message while both waiters are quarantined, reserves the
head message, then queues a second message while that reservation is outstanding
before restoring the later waiter's process. The waiter must remain BLOCKED while the receive reservation is held.
Cancelling that reservation leaves both messages queued and retries wake-one:
the quarantined head is skipped and the now-eligible later waiter is woken.
Restoring the head waiter's process then wakes that waiter for the second
available message. Both CPL3 interrupt frames must contain the expected
completed syscall result and retry RIP, and the waiter markers remain linked
until receive retry completes. The regression verifies that neither reserve,
unquarantine, nor wake consumes a message; the count remains two.

Before the successful restore, the same regression corrupts the channel ring
geometry and verifies that unquarantine rejects without changing the process's
quarantine flag/saved state, either waiter, the saved CPL3 frame, reservation
token, waiter order, or queued-message count. It then restores the ring metadata
and repeats the valid transaction. The test is executed by the kernel quarantine
self-test during boot and is selected by the timer/IPC source-invariant test
when kernel/intent.c changes. All locking claims remain limited to the current single-CPU,
interrupt-excluded implementation; this is not an SMP guarantee.
 

### Exact-head runtime verification — 2026-11-29

The quarantine-aware waiter regression and its USER-frame fixtures are runtime-verified on source head `b16cb7a1917e48f5df20527f8c4379463d21caa8`.

- Build/Boot run [46280563600](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46280563600): **PASS**.
- Security Architecture run [46280563596](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46280563596): **PASS**.
- ISO QEMU and native BIOS QEMU both passed. The boot-time IPC tests verified quarantined-head skipping, queued-message recovery after unquarantine, reservation/cancellation ordering, waiter-marker lifetime, and no message consumption on wake.
- The security quarantine IPC fixture now gives each USER-frame waiter a user-space entry address, satisfying the same registry/frame provenance contract enforced by the runtime.

This remains a single-CPU, interrupt-excluded implementation; it does not claim SMP safety.
