# Process Lifecycle and Isolation Contract

## Scope

This document records the current process lifecycle invariants used by ProsenjitOS. It is intentionally independent of filesystem implementation work so the process subsystem can evolve without coupling to NTFS or VFS metadata changes.

## Lifecycle

A process progresses through these states:

- **NEW** — initialized but not yet runnable.
- **READY** — registered and eligible for scheduling.
- **ZOMBIE** — exited; exit status is retained until the parent reaps it.
- **DEAD** — resources have been released and the process is removed from the PID registry.

The current process manager does not permit a DEAD process to transition back to another state.

## Parent/child rules

- A child records both `parent_pid` and a direct `parent` pointer.
- A parent supplied to `process_create()` must be active.
- `process_wait()` accepts only a direct child of the supplied parent.
- A non-zombie child cannot be reaped.
- Reaping releases the child's handle table and address space before unregistering it.
- A second wait after successful reaping fails because the child is no longer present in the live PID registry.

## Resource lifetime

Process address spaces are switched with the process context. A process cannot be reaped while one of its threads is still current, and process exit first terminates all non-dead threads and removes them from runnable queues. The kernel CR3 is restored when the current process exits.

Process destruction is deliberately two-stage:

1. `process_exit()` changes a live process to ZOMBIE and preserves its exit code.
2. `process_wait()` first removes dead thread records and frees their owned kernel stacks, then releases handles/address space, marks the process DEAD, and unregisters it. Active/current or queued thread stacks cannot be reaped.

This keeps exit status observable while preventing the PID registry from exposing a reaped process.

## Capability and syscall policy

Each process owns an independent handle table, capability policy, and syscall policy. Handle operations require an active process. A limited-security process starts without administrative capability, while a super-security process receives the full capability policy.

Syscall-policy changes are restricted to the super-security control path, and policies are validated against the supported syscall mask before installation.

## Isolation boundary

The process object owns an address-space object and a handle table. Resource release therefore forms an explicit isolation boundary: address-space teardown and handle closure occur before the process can be unregistered.

This contract is a design invariant, not a claim that the complete user-mode/ELF startup subsystem is finished. ELF loading, init/service management, and user-space utilities remain separate roadmap milestones.

## Regression expectations

Any future process-manager change should preserve:

- unique live PIDs;
- direct-parent-only wait semantics;
- zombie exit-status retention;
- exactly-once resource reclamation;
- rejection of double reap/unregister;
- no capability grant beyond the process capability policy;
- no syscall policy bits outside the supported mask;
- address-space teardown before process unregister;
- no owned physical page may be mapped twice in one address space;
- user mappings are restricted to the dedicated PML4[1] user region;
- a parent cannot exit while a direct child remains live or zombie;
- process objects are unregistered only after their final object reference is released.



## Bounded process-registry ownership contract (design gate)

### Audit findings and scope

The process registry is currently an intrusive singly linked list rooted at
`process_list`; each node's `next` field is a raw process pointer. PID lookup,
duplicate-PID checks, parent/child scans, membership checks, and unregister
walk this list. A traversal bound or Floyd cycle detection alone is insufficient:
the next pointer itself may be corrupt, and dereferencing it before proving
ownership can fault or access attacker-controlled memory.

The native spawn implementation also has a bounded kernel-owned process/thread
slot pool. That pool is a useful existing ownership mechanism, but it is not
currently the registry's complete identity authority. The process registry
must not infer that every linked node belongs to that pool.

This contract covers registry membership, identity, traversal, publication,
unregistration, and process-storage lifetime. It does not redesign thread/IPC
waiter registries or claim SMP safety.

### Non-negotiable invariants

1. **Bounded capacity:** define one compile-time registry capacity and reject
   admission before modifying any process or registry state when full. The
   capacity must be justified against the measured process-object size and
   kernel static-memory budget; do not silently reuse the spawn-pool size as a
   registry limit without proving the two populations are identical.
2. **Trusted identity metadata:** keep registry metadata in kernel-owned,
   fixed-size storage. Each occupied entry records the process storage identity,
   PID, monotonically changing generation, lifecycle state, and an index-based
   linkage/ordering field. Metadata is authoritative; a process object's
   `next` field is not.
3. **No pre-validation dereference:** APIs receiving a process pointer first
   compare its value against the bounded set of trusted registered/reserved
   identities while holding the registry's current UP interrupt exclusion.
   Do not read `process->pid`, `process->state`, `process->next`, object
   fields, or parent fields until the pointer has been matched to an owned slot
   whose storage lifetime is guaranteed by the contract.
4. **Storage lifetime is part of ownership:** sidecar metadata alone cannot make
   arbitrary caller-owned or already-freed memory safe. Registration must be
   restricted to storage whose lifetime the kernel controls (the existing
   bounded owned pool, after a verified migration of all creation paths, or an
   equivalent fixed kernel-owned process pool). If compatibility requires
   caller-provided storage, the caller must transfer an explicit lifetime
   guarantee and the API must not accept untrusted/stale pointers; this
   alternative needs a separate proof and is not assumed safe by this design.
5. **Index-based traversal:** registry links are slot indices with an explicit
   invalid sentinel, not dereferenced raw pointers. Every traversal executes at
   most `capacity` steps, validates each index before reading a slot, rejects
   repeated indices, and checks visited count against the trusted occupied
   count. A detected inconsistency fails closed and must not attempt repair by
   following a suspect pointer.
6. **Generation semantics:** increment a slot generation on each new lifetime;
   reserve zero as invalid and fail closed rather than silently wrapping. Any
   future external process identity is a (slot, generation) token, never a raw
   kernel pointer. PID uniqueness is checked against trusted occupied metadata.
7. **Atomic publication:** reserve a free slot, initialize the process and all
   required resources, then publish the slot as REGISTERED as the final
   visibility point under the existing UP exclusion. Failed construction rolls
   back the reservation exactly once. No partially initialized process is
   discoverable or schedulable.
8. **Two-phase removal:** transition REGISTERED -> REAPING only after all
   resource, reference-count, child, thread, current-process, and address-space
   preflights pass. Keep the trusted slot occupied while teardown can still
   fail. Release the slot and advance its generation only after teardown and
   object release have succeeded. Retryable failure retains a valid owned
   REAPING record; it must never expose a freed process as registered.
9. **No hidden authority in diagnostics:** count, list order, and diagnostic
   snapshots are derived from trusted metadata. A debug counter or cycle check
   is not a substitute for slot ownership or lifetime control.
10. **Concurrency boundary:** the current interrupt-disable mechanism is UP
    exclusion only. All APIs and comments must state that SMP remains disabled
    until a real cross-CPU lock/atomic lifetime protocol is implemented and
    tested. Do not label this design SMP-safe.

### Required lifecycle model

`FREE -> RESERVED -> REGISTERED -> REAPING -> FREE`

- FREE entries contain no process pointer and no live identity.
- RESERVED entries are kernel-owned construction reservations and are invisible
  to PID lookup, parent scans, and scheduling.
- REGISTERED entries are the only entries visible to ordinary registry
  queries.
- REAPING entries remain owned and unavailable for reuse while cleanup is
  pending; ordinary lookup must not return them as active processes.
- A failed rollback or unregister retains a quarantined, retryable state rather
  than clearing metadata prematurely.

The authoritative registry should use slot indices for enumeration. The
process object's intrusive `next` pointer must be removed from registry
authority; callers that currently walk `process_list` must be migrated to
bounded metadata iteration. Parent relationships should be represented by
validated slot/generation identity (or resolved through the registry) so a
child cannot retain a dangling parent pointer after parent storage is released.

### API behavior requirements

- `process_register`: accept only a kernel-owned RESERVED process slot;
  reject null, foreign, duplicate, invalid-state, duplicate-PID, and full
  registry without dereferencing an unowned pointer.
- `process_lookup`: inspect only trusted slot metadata; return a process
  pointer only for a matching REGISTERED entry after its storage lifetime is
  established.
- `process_unregister`: resolve membership by pointer-value comparison;
  validate the generation/state and all teardown preconditions; never begin
  by following `process->next`.
- `process_pointer_registered`: become a bounded metadata lookup and never
  traverse process-owned pointers.
- PID and parent/child queries: use trusted slot fields and bounded iteration;
  REAPING entries remain accounted for when enforcing parent lifetime.
- manager initialization: refuse reset while any slot is RESERVED, REGISTERED,
  or REAPING; initialize metadata only from a fully quiescent state.

### Required regression matrix

The host/self-test fixture must exercise each case with a fresh registry state
and assert both the return value and unchanged ownership/resource counters on
rejection:

1. Empty registry lookup and empty iteration.
2. Exact capacity admission, one-over-capacity rejection, and recovery after
   a fully completed unregister.
3. Null, foreign, misaligned, and stale process-pointer values; rejection
   must not dereference them.
4. Duplicate pointer, duplicate PID, and same address with a new generation.
5. Corrupt/out-of-range slot index, self-loop, multi-entry cycle, repeated
   index, and trusted-count mismatch.
6. Corrupt legacy `next` pointer; registry operations must not read it.
7. Invalid slot state and invalid generation, including generation exhaustion.
8. Failure at reservation, initialization, publication, preflight, thread reap,
   resource teardown, and final object release; verify retry/rollback behavior.
9. Double register, double unregister, and unregister of a non-member.
10. Parent with live child, zombie child, and REAPING child; parent storage must
    not be released early.
11. PID reuse only after the previous generation has fully left REAPING.
12. Manager reinitialization while occupied; it must fail without mutation.
13. Full registry plus failed construction; no leaked reservation or slot.
14. Lookup during RESERVED/REAPING transitions; no partially initialized or
    tearing-down process is returned.
15. Corruption injection must fail closed without out-of-bounds access,
    unbounded loops, partial unlink, or resource release.

### Migration and acceptance sequence

1. Inventory every registry reader/writer and every process storage allocator;
   identify stack/static/caller-owned objects and all users of `process->next`.
2. Measure `sizeof(struct pros_process)`, existing pool usage, and kernel
   static-memory budget. Select and document the exact capacity from that
   evidence before allocating a new pool.
3. Implement the fixed kernel-owned process storage and trusted metadata
   together; migrate every creation path before removing the intrusive list.
4. Convert all list scans to bounded index iteration and parent references to
   validated identities. Keep the current UP-only exclusion explicit.
5. Add deterministic corruption/failure injection tests before enabling the
   new registry in production paths.
6. Run host regression tests, warnings-as-errors build, Security Architecture,
   ISO QEMU, and native BIOS QEMU on the exact resulting commit. Report skipped
   BIOS/conditional tests as skipped, never as PASS.

### Cross-PR deduplication and dependency audit

- #673 and #718 are historical process lifecycle/reap work; reuse their
  established cleanup and ownership invariants rather than reimplementing
  teardown.
- #758 contains the VFS-backed transactional spawn integration and the
  bounded spawn-owned process/thread slots. The registry design must preserve
  its rollback and cleanup-token semantics and must not treat that small spawn
  pool as proof that every process is kernel-owned.
- #773 is the direct-child wait/reap ABI slice; it must consume the same
  registry identity and lifecycle rules, not add a second process table.
- #774 is the invalid-frame IPC waiter quarantine slice; its waiter lifecycle
  is separate and must not be duplicated or conflated with process registry
  ownership.
- Keep #773 and #774 unmerged pending their own exact-head checks/reviews.
  This registry contract does not authorize merging either PR.

**Status:** design contract only. No process registry source code or tests are
changed by this document. The implementation gate remains closed until the
storage-lifetime migration and capacity measurement are complete.


### Follow-up source inventory — 2026-12-09

The first implementation-facing source pass confirms the migration gate is real, not hypothetical:

- `kernel/process.c` owns all current intrusive registry operations. The linked-list authority is `process_list`; the source traversals are in PID lookup, duplicate-PID detection, registration/unregistration, child-presence checks, and pointer-membership checks. These must all move together; changing only lookup would leave unsafe raw-link traversals.
- The current general APIs still accept caller-supplied storage: `process_register(struct pros_process *)`, `process_create(..., struct pros_process *child, ...)`, and `process_spawn(..., struct pros_process *child, struct pros_thread *thread, ...)`. `process_spawn_owned()` is the only path in this source slice that selects a process descriptor from the fixed 16-entry owned pool.
- `kernel/kernel.c` contains the bootstrap `init_process` as an automatic object in the non-returning kernel entry path, multiple automatic lifecycle-test process objects, and static spawn regression fixtures. The tests also pass stack/static objects directly into `process_create()` and `process_spawn()`. The lexical lifetime of each fixture must be checked against every unregister/rollback edge before replacing or retaining that API.
- The existing 16-entry pool is shared by owned process/thread pairs and is not yet a measured registry capacity. It must not be silently enlarged or repurposed as a general process pool without checking simultaneous live fixtures, thread pairing, static-memory budget, and failure rollback.
- No source or test code was changed in this follow-up. A repository-wide caller inventory and measured `sizeof(struct pros_process)` / static-memory calculation remain required before implementation. This is deliberately not marked as a completed migration.


### x86-64 process descriptor sizing — 2026-12-09

A GCC x86-64 layout probe reproducing the current `process.h`, `object.h`, and `address_space.h` field declarations measured:

- `sizeof(struct pros_handle_entry) = 24` bytes.
- `sizeof(struct pros_handle_table) = 6,144` bytes (256 entries).
- `sizeof(struct pros_process) = 6,288` bytes.
- The existing 16-entry `process_owned_slots` array therefore consumes 100,608 bytes (98.25 KiB), excluding the paired thread pool, slot-state bytes, and any future registry metadata.

This is an ABI-layout probe using the current declarations, not yet a compile-time assertion against the repository header or a measurement of the complete linked `.bss`. Before choosing capacity, add a repository-header `_Static_assert`/size report and inspect the exact linked ELF section sizes; preserve margin for the kernel's other static owners. No capacity change is authorized by this measurement alone.


### Concrete call-site inventory — 2026-12-09

The source scan at the current #775 head narrows the migration scope:

- `kernel/kernel.c` contains 13 `process_create()` call expressions and 12 `process_spawn()` call expressions, plus the boot-time `process_register(&init_process)`. These include boot lifecycle checks and the spawn regression matrix; they are not all production process creation paths. Every fixture's storage duration and cleanup path must be classified before changing the API.
- `kernel/process.c` contains the API definitions and internal call paths, plus `process_selftest_run()` fixtures: automatic `parent`/`child` descriptors and a static spawn process/thread fixture. The production path `process_spawn_owned()` reserves one of the 16 kernel-owned pairs and delegates to `process_spawn()`.
- The bootstrap `init_process` in `kernel/kernel.c` is automatic storage in the non-returning kernel entry path. It is not freed while the kernel runs, but it is not a descriptor from the dedicated owned pool.
- The scan did not establish that every arbitrary pointer passed to registration is kernel-owned. It establishes that test and boot paths currently depend on caller-provided storage. Those call sites must either migrate to a kernel-owned descriptor allocator or be explicitly confined to a test-only registry harness whose lifetime is bounded and isolated.

**Implementation decision:** do not replace the public signatures or repurpose the existing 16 paired spawn slots in this change until the test fixture inventory, scheduler/thread ownership, and boot-process lifetime have a migration design. The safe registry data structure must own both descriptor storage and identity metadata; otherwise it cannot guarantee that a registered pointer remains dereferenceable.
