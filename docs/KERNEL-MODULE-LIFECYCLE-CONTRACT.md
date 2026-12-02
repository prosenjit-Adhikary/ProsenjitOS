# Kernel Module Lifecycle Contract (Design Only)

## Status and scope

This document defines the ownership and unload contract required before ProsenjitOS
introduces a native kernel-module loader. It is a design milestone only.

It does not add a module loader, ELF relocator, symbol resolver, module reference
API, dynamic allocation policy, driver pin API, or runtime unload implementation.
Do not treat any API described here as implemented.

The current `pros_elf_validate()` accepts `ET_EXEC` images for user processes.
It does not accept `ET_REL` kernel modules. The current driver registry copies
descriptor metadata and callback-table values, but it does not own or pin the
executable code behind callback function pointers.

## Existing boundaries that must be preserved

- Driver descriptor strings, hardware-ID entries, dependency strings, and callback
  table values are copied into registry-owned slots by the driver metadata series.
- Device descriptors and optional names are copied into registry-owned slots.
- `pros_device_get_ref()` / `pros_device_put()` protect a device registry slot
  against unregister while a reader holds a balanced pin. They do not pin driver
  executable code or opaque contexts.
- `bus_data` remains owned by the bus provider. It must remain valid for device
  registration and every callback that may access it.
- `driver_data` remains owned by the bound driver. The registry may clear the
  pointer during teardown but must not free an arbitrary object it does not own.
- `probe_abort` and `remove` are executable callbacks and therefore require the
  same code-residency guarantee as `probe`, `suspend`, and `resume`.
- Existing driver-registry synchronization is single-CPU oriented. This contract
  does not imply SMP-safe references, locks, or callback draining.

## Module object and state machine

A future module manager should own a stable module object whose storage remains
valid until final reclamation. Its state transitions are:

1. `NEW`: allocated identity; not visible to lookup or driver registration.
2. `LOADING`: image validation, section allocation, relocation, dependency
   resolution, permission finalization, and initialization are in progress.
3. `LIVE`: initialization succeeded and the module may publish approved exports
   or register drivers.
4. `DRAINING`: unload has been requested; new references, new driver bindings,
   and new external entry into the module are rejected.
5. `UNLOADED`: all owned resources and references are released; identity is no
   longer discoverable.
6. `FAILED`: load or initialization failed and rollback completed; no published
   object may retain a pointer into the failed image.

Only these transitions are valid:

- `NEW -> LOADING -> LIVE`
- `NEW -> FAILED`
- `LOADING -> FAILED`
- `LIVE -> DRAINING -> UNLOADED`

A failed unload attempt must leave the module in a safe, well-defined state.
The implementation must not free image memory while any code or data reference
can still reach it. A retryable drain failure may remain `DRAINING`; if the
implementation supports cancellation, it must define a race-free transition
back to `LIVE` before exposing that behavior.

## Reference classes

The future module reference model must distinguish at least:

- **Loader reference**: temporary ownership during load and rollback.
- **Registry/driver reference**: held while a driver descriptor or callback table
  is published by the registry.
- **Bound-device reference**: held from successful bind until remove/unbind
  callbacks have completed and the device no longer points at the driver.
- **In-flight callback reference**: held from immediately before entering module
  code until control has returned to the kernel.
- **Dependency reference**: held by a module while it imports symbols from, or
  otherwise depends on, another module.
- **External API reference**: held by any approved subsystem that retains a module
  export or module-owned object beyond the current call.

Reference acquisition must fail once the module enters `DRAINING`. Every
successful acquisition must have exactly one release. Counter overflow,
underflow, stale handles, double release, and use-after-unload must be rejected
or detected without wrapping counters.

A device-slot pin is not a substitute for any of these module references.

## Driver registration and callback rules

- A module-backed driver must acquire its module/owner reference before its
  descriptor becomes visible in the driver registry.
- Registration must be rolled back if the module reference cannot be acquired.
- The registry must retain the owner reference until unregister has made the
  driver unreachable, all bound devices have completed `remove`, and all
  in-flight callbacks have returned.
- Driver lookup and bind must reject drivers whose owner module is not `LIVE`.
- `probe`, `probe_abort`, `remove`, `suspend`, and `resume` must each execute
  under an in-flight callback reference.
- A failed `probe` must execute `probe_abort` while the module is still resident.
- `driver_data` cleanup belongs to the driver. The module/driver contract must
  specify when that object is destroyed; the registry only clears the published
  pointer after the callback contract permits it.
- No callback may be invoked after the module's executable image is reclaimed.

## Opaque context ownership

The module manager must not infer ownership from a `void *`.

- The bus provider owns `bus_data`. A future device/bus contract must either
  retain an explicit provider reference for the complete device lifetime or
  require a documented static/boot lifetime. Callback entry must not race with
  provider teardown.
- The bound driver owns `driver_data`. It must remain valid for all callbacks
  that can access it, including rollback and remove. The registry must never
  free it generically.
- If a context is shared asynchronously, its owner must provide a separate
  reference/drain contract. Module references alone do not make arbitrary
  context memory safe.

## Unload protocol

A safe unload sequence must be ordered as follows:

1. Validate that the module is `LIVE` and transition it to `DRAINING` so new
   imports, registrations, binds, and external references are rejected.
2. Stop new device matches/binds for every driver owned by the module.
3. Unbind all devices owned by those drivers. Run each `remove` callback while
   both the module code and its driver-owned context remain valid.
4. Unregister the drivers only after all their devices are unbound and no new
   callback can begin.
5. Drain every in-flight callback and any explicitly supported asynchronous work
   that can enter module code.
6. Confirm there are no dependent modules, outstanding external references,
   bound-device references, registry references, or callback references.
7. Release dependency references and module-owned resources, revoke exports, and
   reclaim executable/data pages only after the final reference reaches zero.
8. Mark the module `UNLOADED` and remove its identity from the module registry.

If any prerequisite fails, unload must return a deterministic busy/error result
and retain all memory required by remaining references. Forced unload is not
permitted in the initial implementation.

## ELF module-loader prerequisites

The module loader is a separate subsystem from the existing user executable
loader. Before loading native modules it must implement and test:

- A bounded ELF64 `ET_REL` parser for x86-64 with checked offsets, counts,
  alignment, section types, string tables, symbol tables, and relocation tables.
- A deliberately limited, documented set of supported x86-64 relocation types;
  all other relocation types must fail closed.
- A kernel export namespace with explicit symbol visibility, version/ABI policy,
  provenance, and duplicate-name rejection.
- Dependency graph validation, cycle rejection, load ordering, and dependency
  reference accounting.
- Section placement and checked allocation arithmetic.
- W^X final permissions: writable relocation phase followed by final read-only
  or executable permissions; no writable-executable module pages.
- A rollback ledger so partial allocation, relocation, dependency acquisition,
  initialization, and driver registration can be undone exactly once.
- Module admission policy, integrity/signature decision, and deterministic
  rejection diagnostics before executable code runs.

The loader must not reuse the current `ET_EXEC` user-image path by relaxing its
validation. User process loading and kernel module loading have different address,
permission, symbol, and trust requirements.

## Required tests before enabling runtime modules

1. Malformed ELF headers, section bounds, string/symbol tables, relocation
   offsets, integer overflow, and unsupported relocation types.
2. Undefined, duplicate, version-mismatched, and dependency-cycle symbols.
3. Relocation correctness against known fixture objects and final symbol values.
4. W^X permission verification before and after relocation.
5. Load rollback after each allocation/relocation/initialization failure point.
6. Driver registration failure after owner-reference acquisition.
7. Bind/unbind and failed-probe rollback while the module remains pinned.
8. Unload rejection while a device, dependency, external reference, or callback
   is outstanding.
9. Successful unload only after all callbacks and asynchronous work are drained.
10. Double release, reference overflow/underflow, re-entrant unload, and repeated
    load/unload cycles.
11. Build/Boot and Security Architecture checks on the exact final commit.

## Explicit non-goals for the first implementation

- No arbitrary forced unload.
- No general-purpose hot-patching or live code replacement.
- No promise of SMP safety until registry/module synchronization is implemented
  with an IRQ-safe, race-free design.
- No asynchronous driver work unless a worker-queue cancellation and drain
  contract exists.
- No Windows kernel driver loading or third-party binary compatibility claim.
- No change to existing filesystem, USB, ACPI, or application scope.

## Exit criteria

This design is ready to become an implementation only after the kernel team has
identified the exact memory allocator/page-permission APIs, interrupt-safe
synchronization primitives, driver bind/unbind admission points, callback drain
mechanism, and build/test integration points. Each must be linked to an existing
implementation or a separately scoped prerequisite; no placeholder API should
be introduced merely to satisfy this document.


## Repository API audit (2026-12-02)

This section records concrete source findings from the current #685 stack. It
narrows the prerequisites above; it does not claim the missing facilities exist.

### Memory allocation and virtual-address ownership

- The physical allocator already exposes typed page allocation:
  `physical_page_alloc()` and `physical_page_alloc_table()`, with matching
  typed frees and bounded batch/mixed teardown helpers. The managed physical
  range is currently capped at 1 GiB by `PROSENJIT_PHYS_LIMIT`.
- PMM mutation is serialized on the supported single-CPU model by private
  `pmm_irq_save()/pmm_irq_restore()` helpers. These are not a reusable kernel
  lock API and explicitly are not SMP synchronization.
- The kernel heap exposes `kmalloc()/kfree()`; its chain and growth paths use
  private IRQ exclusion and are documented as uniprocessor-only. It is not a
  module virtual-address allocator and does not provide executable-page
  ownership or per-module section placement.
- Existing high-half mappings include dedicated thread-stack and MMIO regions.
  No general kernel virtual-address range allocator/reservation API was found
  in the inspected headers and build source list. A module loader must not
  choose arbitrary high-half addresses or collide with these fixed windows.

### Page permissions and W^X

- `paging_map_page()` accepts writable, user, and NX leaf flags; kernel mappings
  can therefore be created non-executable with NX or executable without NX.
- The production header does not expose a general mapping-permission transition
  API. The only visible level-flag mutation helper is explicitly
  `paging_test_modify_level_flags()`, intended for self-tests.
- Therefore a safe module relocation pipeline still needs a production,
  ownership-checked permission-finalization API that can transition pages from
  writable/non-executable relocation state to final RX or R/NX state, reject
  W+X, invalidate TLB entries, and verify effective permissions.
- A module-specific rollback ledger must track both physical pages and every
  reserved virtual range; current page unmap/free helpers validate expected
  mappings but do not reserve/release a general module VA range.

### Synchronization and callback drain

- PMM and heap protect their own internal state with separate private
  IRQ-save helpers. Thread/run-queue code also has a private IRQ-save helper.
  There is no common public IRQ-save/restore or IRQ-safe lock abstraction in
  the inspected public headers.
- Thread source explicitly describes the stack-slot allocator as single-CPU
  until scheduler/run-queue locking is implemented. Existing IRQ exclusion
  preserves uniprocessor invariants but must not be advertised as SMP safety.
- The driver registry uses a synchronous callback-depth guard to block certain
  re-entrant unregister/reset operations. It is not an in-flight callback
  reference count, asynchronous work drain, module pin, or cross-CPU barrier.
- Bind executes `probe` and optional `probe_abort` synchronously; unbind checks
  device-slot references and executes `remove` synchronously. These paths are
  useful integration points, but callback code residency is still an external
  requirement until module-owner references exist.
- The current build script explicitly compiles a fixed list of kernel source
  files and links a monolithic kernel image. A module subsystem will require
  deliberate build/test integration rather than assuming modules are already
  discovered or linked automatically.

### Updated implementation blockers

Before any runtime module-loader branch is started, the following must be
implemented or explicitly scoped as prerequisites:

1. A general kernel virtual-address reservation allocator for module sections,
   with collision checks against existing fixed kernel windows.
2. An ownership-checked production page-permission transition API with W^X
   enforcement and TLB invalidation.
3. A reusable synchronization contract appropriate to the supported CPU model.
   If the first implementation remains single-CPU, state and test that limit;
   do not label IRQ exclusion as SMP locking.
4. A module/driver callback admission and drain protocol. The current callback
   depth guard cannot stand in for callback references.
5. A module memory rollback ledger covering VA reservations, physical pages,
   page-table pages, relocations, dependencies, and initialization side effects.

The existing typed PMM page allocator, kernel heap, checked page-table
translation/unmap helpers, and synchronous driver bind/unbind paths should be
reused where their documented contracts fit. Do not create duplicate page
allocators, heap allocators, or device descriptor/reference mechanisms.


### Confirmed high-half address windows

The inspected source defines these existing mappings/consumers:

| Region | Address / ownership | Consequence |
|---|---|---|
| Kernel heap | `PROSENJIT_HEAP_BASE = 0xFFFF800000100000` | Module VA reservation must not overlap heap growth. |
| Thread-stack arena | `0xFFFF800800000000`, fixed 64-slot guarded arena | Must remain reserved for thread stacks and guard pages. |
| MMIO window | `0xFFFFC00000000000` through `0xFFFFD00000000000` | Existing PCI BAR mappings consume this allocator-managed window. |
| USB DMA buffers | Current virtual pointer equals allocated physical address | Physical/identity-mapped ownership; not a module VA arena. |
| Kernel image and boot mappings | Linker/boot-owned mappings | Must be discovered from linker/boot layout and reserved before module placement. |

The module VA allocator must reserve the full ranges, not merely currently mapped
pages: heap growth and the MMIO allocator advance within their windows over time.
It must also reject non-canonical addresses, overflow, overlap, and aliasing with
the kernel image, page-table pages, and existing mappings.

The PMM's current 1-GiB managed physical limit is a separate constraint from the
paging code's wider physical-address validation. Module section allocation must
obey the allocator's actual managed range and must not infer that all CPU-
addressable RAM is currently allocatable.


## Candidate module virtual-address arena (audit-derived, not yet allocated)

### Current root layout verified

- `paging_init()` creates the kernel root and identity map at PML4[0].
- It explicitly creates the supervisor hierarchy at PML4[256], PDPT[32]
  for the thread-stack arena. The heap also lives under PML4[256].
- `address_space_create()` copies kernel PML4 entries 256 through 511 into
  each process root. These entries are shared supervisor mappings, not
  private user mappings.
- The MMIO allocator owns the fixed range
  `0xFFFFC00000000000..0xFFFFD00000000000`, whose PML4 index is 384.
- User mappings are restricted below `0x0000800000000000`; user PML4
  indices are therefore disjoint from the high-half module arena.

### Provisional candidate

The currently inspected initialization code only pre-creates PML4[0] and
PML4[256]; MMIO later creates mappings in PML4[384]. This suggests PML4
indices 257..383 as a possible module-only reservation window, subject to
runtime collision checks and a boot-time assertion that every candidate root
entry is absent. This is a candidate, not an approved fixed ABI: future kernel
subsystems may claim entries, and the allocator must fail closed if any entry
or leaf is already owned.

Do not allocate from PML4[256] (heap/thread-stack/test VA), PML4[384] (MMIO),
or any range outside the candidate without a fresh full-root ownership audit.
A module VA reservation must be page-aligned, overflow-safe, canonical,
supervisor-only, non-overlapping, and tracked independently from PTE presence.
It must support release only when the exact reservation token and owner match.

### Required allocator tests before use by a loader

1. Empty-arena initialization rejects any unexpected pre-existing root entry.
2. First-fit or deterministic allocation returns aligned, non-overlapping spans.
3. Zero size, non-page size, arithmetic overflow, non-canonical bounds, and
   end-of-arena exhaustion are rejected without mutating allocator state.
4. A collision with any pre-existing mapping or reserved interval is rejected.
5. Adjacent reservations are allowed; partial and full overlaps are rejected.
6. A stale, forged, wrong-owner, or double-release token cannot free a range.
7. Failed multi-section reservation rolls back all earlier reservations.
8. Reuse after valid release succeeds without reusing a still-live reservation.
9. Process address spaces observe only supervisor mappings and cannot alter
   module mappings through user page APIs.
10. Invariants are checked after every injected allocation/map failure.

The arena allocator must not map pages itself in its first layer. Keep address
reservation separate from PMM allocation, page-table mapping, and permission
finalization so each ownership transition can be independently validated and
rolled back. The exact arena bounds remain provisional until the boot-time
root audit and tests are implemented.


## Boot-time PML4 ownership follow-up (2026-12-02)

A second source pass confirms that the candidate window must remain provisional;
the first root-layout summary is not sufficient to approve an allocator range.

- `paging_init()` creates PML4[0] for the 1-GiB identity map and explicitly
  creates PML4[256] / PDPT[32] for the supervisor thread-stack hierarchy.
  The kernel image is linked at 1 MiB and remains identity-mapped in this
  address-space design.
- `paging_selftest()` deliberately maps `0xFFFFE08000000000`, which is in
  PML4[448], then unmaps it. Its hierarchy-allocation failure test also uses
  `0xFFFFE00000000000` (PML4[448]) and requires that root slot to be empty
  before injecting failures. This is a test-owned transient slot, not evidence
  that all other high-half slots are globally reserved.
- `paging_map_page()` accepts canonical kernel virtual addresses; it does not
  consult a global virtual-range reservation registry or reject addresses in
  a future module arena. Therefore an empty-root check at allocator startup is
  necessary but not sufficient: every later kernel mapping producer must
  either use the same ownership registry or be restricted away from the arena.
- `address_space_create()` copies PML4[256..511] from the kernel root into
  every process root. Kernel/module mappings in this region are consequently
  shared supervisor mappings. The user-page mapping API's low-half restriction
  prevents ordinary user mappings from claiming this high-half region, but it
  does not protect the region from kernel mapping APIs.
- The existing MMIO allocator remains bounded to PML4[384]. Heap and thread
  stacks remain in PML4[256]. PML4[448] is exercised by paging self-tests.
  These facts do not yet prove that every PML4 slot in 257..383 is unused by
  every subsystem or every mapping call site.

### Required gate before selecting or implementing an arena

1. Inventory all production and self-test callers of `paging_map_page()`,
   `paging_map_mmio_region()`, and any direct page-table-root mutation on the
   exact target base; classify each VA range as fixed, transient-test, or
   dynamically owned.
2. Add an explicit global reservation/ownership interface before permitting
   module reservations. A boot-time PML4 scan alone cannot prevent a later
   unrestricted kernel mapper from colliding with a live reservation.
3. Make self-test VA reservations explicit and ensure tests release them before
   production allocator initialization, or give tests a disjoint test-only arena.
4. Verify the bootloader handoff and every page-table root transition on the
   supported boot paths; do not infer the runtime root solely from the linker
   layout or the initial bootstrap PML4.
5. Keep module VA reservation separate from page mapping and physical allocation.
   Fail closed if any mapping producer cannot participate in the ownership
   contract.

Until these gates pass, PML4[257..383] remains a research candidate only. No
runtime allocator implementation should be based on the current partial audit.


## Kernel VA mapping call-site inventory (2026-12-02)

The target base `fix/device-descriptor-ownership-20261201` was checked directly.
The relevant mapping producers and current fixed/test ranges are:

| Producer / owner | Current VA range or policy | Ownership observation |
|---|---|---|
| `paging_init()` identity mapper | Low 1-GiB identity map, PML4[0] | Boot-owned; maps linker text/rodata/BSS and bootstrap/IST/panic stacks |
| `paging_init()` smoke test | `PROSENJIT_KERNEL_TEST_VA = 0xFFFF800000000000`, PML4[256]/PDPT[0] | Temporary mapping is removed before `paging_init()` returns |
| Thread descriptor test | `0xFFFF800000001000`, PML4[256]/PDPT[0] | Fixed test-only page; must remain distinct from production heap allocations |
| Kernel heap | `0xFFFF800000100000`, bounded by `PROSENJIT_HEAP_MAX` | Heap growth maps pages through generic `paging_map_page()` |
| Thread stacks | `0xFFFF800800000000`, PML4[256]/PDPT[32], 64 fixed slots | Slot bitmap owns virtual slots; pages map through generic `paging_map_page()` |
| PCI BAR MMIO | `0xFFFFC00000000000..0xFFFFD00000000000`, PML4[384] | Dedicated monotonic MMIO VA cursor; PCI owns map/unmap lifecycle |
| Paging self-test | `0xFFFFE08000000000` and `0xFFFFE00000000000`, PML4[448] | Temporary map/unmap and injected hierarchy-failure tests |
| Paging alias self-test | First currently empty PML4 slot, selected dynamically | Temporarily duplicates a page-table root entry, then clears the alias |

The kernel mapping API accepts any canonical, page-aligned VA and rejects an
already-present leaf, but it has no range reservation table and does not
restrict callers to subsystem-owned windows. Thus an absent PML4 slot can be
claimed later by any caller. The current production call-site inventory found
heap growth, thread-stack allocation, and PCI MMIO as the main independent
mapping producers; the paging implementation itself owns boot and self-test
mappings. This is a source inventory, not a proof against future or external
callers.

### Consequences for the proposed module arena

- PML4[256], [384], and [448] are demonstrably occupied or test-owned and must
  remain excluded.
- The current tests execute before heap and address-space initialization. The
  module arena must not be initialized until the paging self-test has completed
  and its temporary root alias is confirmed cleared.
- The dynamic alias test scans all 512 PML4 entries rather than using a
  dedicated test-only slot. A future module-arena boot assertion would make
  that test order-sensitive unless the test explicitly excludes reserved
  module slots or is moved before arena initialization.
- The heap and thread-stack allocators currently enforce their own fixed
  windows, but generic `paging_map_page()` does not consult either allocator's
  ownership records. A module VA ownership registry must become the shared
  admission point for every dynamic kernel mapping producer; simply checking
  for empty PML4 entries at boot cannot enforce this.
- `address_space_create()` shares kernel PML4[256..511] supervisor entries
  into every process. User mapping admission is limited to the low user range,
  so ordinary user mapping cannot claim the proposed high-half arena. Kernel
  mapping APIs remain the collision risk.

### Implementation decision

Do not implement the module allocator as a private bitmap layered over the
current unrestricted mapper. First introduce a shared kernel VA range
reservation contract with explicit owners for heap, thread stacks, MMIO,
temporary tests, and future module sections. Existing fixed windows need
registration or compile-time exclusion, and mapping must require a valid owner
reservation (or remain restricted to a narrowly documented boot/test path).
The registry must be initialized before any runtime mapping producer and
must preserve the current single-CPU synchronization limitation until SMP
locking is implemented.


## Additional transient mapping and allocator exclusion audit (2026-12-02)

A further exact-base pass identified one more mapping producer in
`kernel/kernel.c`: `usercopy_fault_frame_selftest()` maps
`PROSENJIT_KERNEL_TEST_VA` (the same PML4[256]/PDPT[0] test VA used by
`paging_init()`) to exercise a cross-page copy-out fault. It is a later,
separate test phase: `paging_init()` removes its smoke-test mapping before
returning, and the usercopy test uses the address only after paging is active.
This mapping must be represented as a scoped test reservation or remain behind
an explicitly permitted test-only mapping path; it is not a production heap
reservation.

The allocator exclusion contracts are also distinct:

- `heap_grow()` takes the heap's local IRQ-save exclusion for its complete
  page-map/rollback transaction; `kmalloc()` also serializes heap metadata.
- `thread_initialize()` documents that its caller holds the single-CPU
  lifecycle exclusion from validation through publication. Stack-slot
  allocation relies on that caller-held exclusion; stack release takes its
  own IRQ-save exclusion.
- PCI MMIO mapping advances a monotonic `mmio_next_virtual` cursor only after
  all pages map successfully. `paging_unmap_mmio_region()` removes leaves but
  does not rewind the cursor, so current MMIO VA reuse is intentionally absent.
  A shared registry must preserve that non-reuse behavior unless a separately
  validated release contract is introduced.

These findings reinforce that a registry cannot be integrated only at the
module allocator: the heap, thread lifecycle, PCI MMIO, and test-only mapping
paths have different exclusion and rollback contracts. The mapping admission
API must preserve each caller's transaction boundary and reject an owner token
that does not cover the complete page range.

### Exact-head CI for this documentation update

The documentation head `d709200ed0094b8bd2081ea70496c5a2076f6be2` was
associated with completed runs:

- Build/boot workflow run `46811538800`: workflow conclusion SUCCESS.
  Architecture/documentation contract validation passed. Kernel build,
  QEMU boot, and other runtime steps were SKIPPED by the changed-path policy;
  this is not a kernel build/boot pass.
- Security architecture workflow run `46811538917`: conclusion SUCCESS;
  security architecture contract validation passed.

No runtime VA registry, allocator, kernel build, QEMU boot, or physical-hardware
validation is claimed by these documentation checks.


## Complete exact-base mapping-call inventory and initialization gate (2026-12-02)

The complete recursive source tree for
`fix/device-descriptor-ownership-20261201` was enumerated (149 C/header/
assembly source files); all kernel C implementation files were scanned for
`paging_map_page()`, `paging_map_mmio_region()`, CR3 writes, and direct
`kernel_pml4[]` assignments. Relevant call sites are classified below.
This is a source-tree audit, not a guarantee about external modules or future
code.

### Production mapping producers

| Producer | Mapping API | Reservation contract required |
|---|---|---|
| `kernel/heap.c:254` — `heap_grow()` | `paging_map_page()` | Reserve the complete bounded heap window, not just the current frontier; keep heap IRQ exclusion around map/rollback. |
| `kernel/thread.c:65` — `thread_kernel_stack_allocate()` | `paging_map_page()` | Reserve the full fixed stack arena including unmapped guard pages; keep slot bitmap and lifecycle exclusion in agreement with registry ownership. |
| `kernel/pci.c:607` — PCI BAR mapping | `paging_map_mmio_region()` | Preserve the dedicated MMIO window, monotonic cursor, all-pages rollback, and no-reuse-after-unmap behavior. |

No other production caller of these two mapping APIs was found in the audited
kernel C source set.

### Test-only and boot-time mappings

- `kernel/paging.c:paging_init()` builds the identity map and performs a
  temporary `PROSENJIT_KERNEL_TEST_VA` smoke mapping before removing it.
  This is boot-owned and occurs before any proposed runtime registry.
- `kernel/kernel.c:1598` uses the same test VA for
  `usercopy_fault_frame_selftest()`; it is a transient test mapping and runs
  before `paging_selftest()` and heap initialization.
- `kernel/paging.c:paging_selftest()` maps fixed test VAs in PML4[448],
  injects page-table allocation failures, and exercises temporary root aliases.
  Its alias test searches for the first empty PML4 slot dynamically.
- `kernel/thread.c` uses direct map/unmap/remap sequences in descriptor,
  stack-ownership and alias-corruption self-tests (including lines 546, 561,
  2991, 3386–3425 in the audited base). These are not new production mapping
  owners; they need explicit scoped test reservations or a narrowly gated
  test-only mapping API.
- `kernel/kernel.c` also constructs and restores deliberate cross-thread
  stack-page aliases in its lifecycle/reap self-test (lines 2667–2764).
  These operations intentionally violate normal physical-page uniqueness to
  test rejection, so they must use a test-only capability that cannot be
  obtained by production drivers or a module.
- Other occurrences in `kernel/paging.c` are paging self-test fixtures,
  including hierarchy corruption/alias injection and transaction rollback.
  Direct writes to `kernel_pml4[]` are confined to paging initialization,
  paging-owned hierarchy teardown, and these deliberate self-test aliases in
  the audited source. `address_space.c` creates/switches process roots and
  shares supervisor kernel-root entries; it does not add a separate arbitrary
  high-half mapping allocator.

### Initialization order and consequence

The exact `kernel_main()` order is:

1. Initialize PMM and run physical-memory self-tests.
2. Run `paging_init()`.
3. Initialize per-CPU usercopy fault state.
4. Run `usercopy_fault_frame_selftest()` (temporary test VA mapping).
5. Run `paging_selftest()` (PML4[448] and dynamic root-alias fixtures).
6. Run `heap_init()` and the first `kmalloc()`; heap growth may map pages.
7. Later initialize threads and use the fixed stack-slot allocator; PCI BAR
   mapping uses the MMIO-specific path when devices are enabled.

This gives a viable integration boundary only if the first registry is a
static, allocation-free object and is initialized after `paging_selftest()`
has fully cleaned up, but before `heap_init()` can map its first page. The
earlier usercopy test remains a boot/test-only pre-registry mapping. The
registry must pre-register the full heap, thread-stack, and MMIO windows as
exclusive fixed-owner ranges before the first production mapping. Thread and
PCI producers then need owner-scoped mapping admission; test code after registry
initialization needs scoped test reservations.

The paging self-test's dynamic “first empty PML4 slot” alias fixture must either
run before the registry reserves its arena or explicitly skip all reserved
root slots. It must not accidentally select the future module arena.

### API design constraints before implementation

1. Do not make `paging_map_page()` silently infer ownership from the VA. Require
   an opaque reservation handle (or provide a private, separately named
   boot/test entry point) and validate that the entire mapped page is covered.
2. Reservation records must include owner identity, exact half-open interval,
   generation/non-reusable token identity, and state. Reject forged, stale,
   wrong-owner, partial-coverage, duplicate, and double-release operations.
3. Reserve fixed windows once at registry initialization. Heap and stack
   allocators retain their existing internal suballocation/slot bitmaps; the
   registry owns the outer VA interval and must not duplicate those allocators.
4. Preserve guard pages as reserved-but-unmapped space. A page mapper must not
   treat “PTE absent” as “VA free.”
5. Keep MMIO's current monotonic no-reuse rule. Unmapping device PTEs must not
   release the outer MMIO reservation or make its cursor reusable.
6. Test-only alias/corruption operations require a compile-time/test-mode
   capability and must never be reachable through a production module owner.
7. The registry's first implementation may document a single-CPU contract, but
   must use one consistent exclusion discipline across reservation and mapping
   admission. Per-subsystem IRQ exclusion alone does not serialize owners
   against one another if calls can interleave through different paths.

No runtime source was changed in this audit. The shared registry remains a
prerequisite; implementing it without the test-only admission path and complete
fixed-window registration would leave known bypasses.


## Concrete fixed-window ownership contract (2026-12-02)

The fixed-window sizes were checked against the exact target-base headers and
mapping producers. They are recorded here so a future registry implementation
does not reserve a guessed or partial interval.

| Owner | Exact half-open VA interval | Size / internal policy |
|---|---|---|
| Kernel heap | `[0xFFFF800000100000, 0xFFFF800001100000)` | 16 MiB; heap frontier grows monotonically inside this complete bounded window |
| Thread-stack arena | `[0xFFFF800800000000, 0xFFFF800800180000)` | 64 slots × 6 pages × 4 KiB = 1.5 MiB; each slot has one unmapped guard page, four mapped stack pages, and one unmapped guard page |
| PCI MMIO | `[0xFFFFC00000000000, 0xFFFFD00000000000)` | 1 TiB virtual window; monotonic cursor; current unmap does not return address space to the allocator |

The thread-stack interval is computed from the current constants
`PROS_THREAD_STACK_SLOT_COUNT = 64`,
`PROS_THREAD_STACK_SLOT_PAGES = 6`, and
`PROSENJIT_PAGE_SIZE = 4096`. Do not register only the four mapped pages:
both guard pages in every slot are owned reservations.

### Required ownership API split

The current public `paging_map_page(va, pa, flags)` has no owner argument and
accepts any canonical VA. The future change must not merely add a range table
while leaving that unrestricted production entry point available.

The implementation should expose two distinct paths:

1. **Owner-scoped production path** — the caller supplies an opaque,
   non-forgeable reservation handle; the paging layer validates that the full
   mapped page interval is covered by that live handle and that the requested
   mapping permissions are allowed for its owner. Heap, thread-stack, MMIO,
   and module-section owners receive separate handles.
2. **Privileged boot/self-test path** — narrowly scoped to early boot and
   test-only fixtures. It must not be exported as a capability available to
   production drivers or future modules. Existing deliberate alias/corruption
   tests must continue to be possible without weakening production admission.

Reservation lifetime and PTE lifetime are separate: unmapping a leaf does not
release its VA reservation. Heap and thread owners retain their existing
suballocators; the registry owns only each complete outer window. MMIO retains
its monotonic no-reuse policy. Module-section handles may be released only
after all section mappings are removed and the module lifecycle has reached a
state where no code or data reference can still use them.

### Initialization and build integration gate

- Initialize the allocation-free registry after `paging_selftest()` has
  returned successfully and before `heap_init()` can trigger its first map.
- At initialization, verify all three fixed intervals are canonical,
  page-aligned, mutually non-overlapping, and compatible with the live root;
  fail closed on any unexpected pre-existing mapping or root ownership.
- The earlier usercopy/paging boot fixtures remain on the privileged
  pre-registry path. Any test that maps after registry initialization must
  obtain a scoped test reservation; the dynamic root-alias test must not select
  a registry-owned PML4 slot.
- Keep registry storage static and allocation-free so it does not depend on
  the heap it is protecting.
- The build is an explicit object list in `scripts/build.sh`; a new registry
  translation unit must be added to both compilation and final link lists,
  and its self-tests must be wired into the boot/test sequence. Merely adding
  a header or source file does not integrate it.

This is a design contract, not an implementation claim. The current tree still
has no owner-token mapping API, no shared reservation registry, and no runtime
module VA allocator. The implementation must be tested with collision,
forged/stale-token, partial-coverage, guard-page, rollback, and injected
mapping-failure cases before any module loader can depend on it.


## Unmap-side ownership and rollback admission audit (2026-12-02)

The mapping API audit must cover teardown as well as admission. The current
public header exposes all of the following without an owner/reservation token:

- `paging_unmap_page(va)`
- `paging_unmap_mmio_region(va, length)`
- `paging_unmap_pages_expected(vas, expected_pas, count)`
- `paging_unmap_pages_expected_and_free_preflight(...)`
- `paging_unmap_pages_expected_and_free(...)`

The expected-PA variants authenticate leaf contents and PMM ownership, but
they do not authenticate the VA reservation owner. Consequently, adding
owner checks only to `paging_map_page()` would leave a caller able to remove
another subsystem's mapping or bypass a module's VA lifetime barrier.
A module reservation must not be released just because an arbitrary unmap
succeeded.

### Required paired API contract

- Every production map and unmap transaction must carry the same opaque
  reservation capability (or an internal owner-specific capability derived
  from it). Batch unmap/free must validate that every VA lies fully within
  that reservation before mutating any PTE or PMM state.
- Preflight and commit must use the same owner capability and must revalidate
  reservation generation/state at commit. The current UP/IRQ-exclusion
  transaction model may remain explicitly single-CPU for this first phase;
  do not advertise SMP safety.
- Generic unmap must not clear a present mapping in a fixed heap, stack,
  MMIO, or module window when the caller lacks its owner capability.
- MMIO rollback after partial map failure must use the in-progress MMIO
  reservation capability; successful BAR unmap removes PTEs but does not
  release the monotonic virtual interval.
- Heap growth rollback must use the heap-window capability. Thread-stack
  allocation rollback and final stack teardown must use the thread-stack
  capability, including only the four mapped pages while retaining the
  two guard pages as reserved-but-unmapped.
- Module image teardown must first pass lifecycle/refcount/callback-drain
  preflight, then unmap all sections through its module reservation, then
  release the reservation. The paging layer must not infer that module unload
  is safe from the fact that PTEs are absent.

### Current call-site implications

The existing heap growth path performs a multi-page map and uses
`paging_unmap_pages_expected_and_free()` for rollback. Thread-stack allocation
uses the same transactional helper for partial rollback; stack lifecycle
teardown also uses the expected-map batch APIs. PCI maps a whole BAR through
`paging_map_mmio_region()`, and its failure and normal teardown paths call
`paging_unmap_mmio_region()`. These are the first owner-token migration
targets. Test fixtures that deliberately create aliases or corrupted mappings
must use a privileged test capability and must never receive a production
owner handle.

This closes an important design gap: owner-scoped mapping alone is not a
complete VA ownership system. Mapping, unmapping, rollback, reservation
release, and module lifecycle teardown all need one consistent ownership
proof.


## Cross-PR paging integration: firmware-RAM range reuse (2026-12-02)

A separate open draft, PR #698 (`fix/paging: recycle released firmware RAM virtual mappings`),
already changes `kernel/paging.c` to track up to 128 live firmware-RAM
mappings and first-fit reuse released intervals. It also adds paging-change CI
classification and a mapping-script regression case. Its base is PR #697's
high-memory firmware mapping branch, not this lifecycle-contract branch.

This work is useful and must not be reimplemented. However, it is a
purpose-specific firmware-RAM mapping table, not the proposed generic kernel
VA ownership registry:

- It tracks exact returned VA plus original requested length and rounded span.
- It rejects mismatched VA/length on firmware-RAM unmap and permits reuse after
  a valid release.
- It still calls the generic `paging_unmap_page()` internally and does not
  pass an owner capability through the shared mapping/unmapping transaction.
- Its own live-range table does not reserve or arbitrate heap, thread-stack,
  MMIO, or future module-section intervals.
- Its mapping table is not a substitute for module reservation generation,
  section-level permissions, or unload/reference barriers.

### Required integration order

1. Preserve PR #698's firmware-RAM exact-handle/reuse behavior; do not replace
   it with a second firmware-specific allocator.
2. When the shared owner-scoped paging interface is implemented, migrate the
   firmware-RAM path to a firmware-RAM owner capability (or a rigorously
   equivalent private capability) and make rollback/unmap use that capability.
3. Keep firmware-RAM, PCI MMIO, heap, thread-stack, and module reservations
   distinct by owner and policy even if they share one reservation registry.
4. Resolve the branch dependency explicitly: #698 is based on #697, while this
   design PR is based on the driver descriptor branch. Reconcile the paging.c
   changes before any implementation PR is opened; do not copy either branch's
   implementation into the other without a three-way diff.
5. Retain #698's CI classification so paging changes trigger the appropriate
   kernel build and BIOS/ISO boot coverage.

As checked during this audit, #698 is Draft/Open/Unmerged, based on
`feat/acpi-high-memory-firmware-map`, with head
`97591cb9efa1b346ca9d9d4918be71c96d849c4c`. Its three changed files are
`kernel/paging.c`, `scripts/classify_ci_changes.sh`, and
`scripts/test_ci_change_mapping.sh`. This is a cross-PR dependency note, not
a claim that either branch has been merged or runtime-verified.


## Three-way source-baseline audit: #685 vs #697 vs #698 (2026-12-02)

A direct source comparison shows that the firmware mapping series cannot be
integrated by simply merging or copying its current `paging.c` over the
driver-ownership baseline.

### Observed source/API differences

- PR #685 head (`fix/device-descriptor-ownership-20261201`) has a 70-KiB-class
  `kernel/paging.c` and a substantially expanded `kernel/include/paging.h`.
  Its paging interface includes `paging_unmap_pages_expected()`,
  `paging_unmap_pages_expected_and_free_preflight()`, and
  `paging_unmap_pages_expected_and_free()`, plus test failure-injection and
  checked-query interfaces.
- PR #697 head (`feat/acpi-high-memory-firmware-map-20261201`) has a different,
  older paging source/header baseline. It introduces the firmware-RAM window,
  a firmware-specific mapping mode in `paging_map_page_internal()`, and
  `paging_map_firmware_ram_region()` / `paging_unmap_firmware_ram_region()`.
  Its header does not contain the expanded expected-PA batch teardown APIs
  present on #685's head.
- PR #698 is a five-commit child of #697. Its only paging-source change replaces
  the monotonic firmware virtual cursor with a 128-record live-extent table
  and first-fit reuse. It retains the older paging API surface and still calls
  the unscoped `paging_unmap_page()` for rollback and release.
- PR #685 itself changes driver metadata ownership files, not `paging.c`.
  Therefore its head is a useful newer paging/API integration baseline, but
  #697/#698 do not currently inherit its complete paging teardown interface.

### Integration decision

Do not merge #697/#698's current `kernel/paging.c` wholesale onto #685, and do
not copy the #685 paging file backwards into the firmware branch. The source
and public-header baselines differ materially; a naive merge risks dropping
the checked batch teardown/preflight interfaces and their call-site contract.

The safe port plan is:

1. Establish the chosen integration base that contains the current driver,
   process, address-space and paging teardown work. Verify ancestry and exact
   base/head SHAs before changing branch targets.
2. Port only the firmware-specific semantic changes from #697: validated
   physical-range admission, read-only/NX/WB mapping policy, the dedicated
   firmware VA window, and the ACPI map/unmap caller integration. Preserve all
   newer paging APIs and their implementations.
3. Port #698's bounded live-extent/first-fit behavior as an algorithmic
   requirement, not as a verbatim source replacement. A firmware mapping
   record must carry an unforgeable firmware owner capability and generation;
   exact VA/length matching alone is not sufficient ownership proof.
4. Route firmware map rollback and unmap through the same owner-scoped
   map/unmap transaction used by the shared VA registry. Do not call generic
   `paging_unmap_page()` from firmware mapping teardown.
5. Extend the #698 CI path-classification and regression tests onto the chosen
   integration base. The paging change must trigger kernel build and both
   relevant boot paths; a path-classifier unit test alone is not runtime proof.
6. Only after the port is reviewed should the PR dependency chain be retargeted
   or rebased. Keep #697 and #698 Draft/Open until the resulting diff, build,
   boot, and regression evidence are available.

This audit is based on the live PR refs and file contents checked on
2026-12-02. It identifies a source/API integration hazard; it does not claim a
successful merge, rebase, build, or boot.



## Concrete paging call-site audit and firmware branch ancestry (2026-12-02)

A follow-up audit read the live #685-head versions of `kernel/paging.c`,
`kernel/include/paging.h`, `kernel/heap.c`, `kernel/thread.c`, and
`kernel/pci.c`. It confirms that the owner-token migration must be treated
as a cross-subsystem API change, not a local paging helper edit.

### Production ownership domains found

- **Heap:** `heap_grow()` maps each newly allocated page with
  `paging_map_page()`. On map failure it uses
  `paging_unmap_pages_expected_and_free()` to return the never-mapped page;
  after partial growth it batches the mapped VA/PA set through the same
  unmap/free helper. Both paths need the heap reservation capability, including
  the zero-mapped-pages PMM-only case without accidentally authorizing an
  arbitrary VA.
- **Thread stacks:** `thread_kernel_stack_allocate()` maps four pages inside
  a six-page slot and uses expected-unmap/free for partial rollback.
  `thread_kernel_stack_release()` uses expected-unmap/free for final teardown.
  The stack-registry corruption self-test temporarily unmaps/remaps a stack
  page, and other stack tests create deliberate aliases. These test paths need
  a restricted test capability; production stack paths need the stack-slot
  or stack-arena capability. The two guard pages remain reserved and unmapped.
- **PCI MMIO:** `pci_map_mmio_bar()` obtains a BAR mapping from
  `paging_map_mmio_region()`; failure to enable memory decode and normal
  `pci_unmap_mmio_bar()` both call `paging_unmap_mmio_region()`. The MMIO
  mapping API must internally retain and consume an MMIO owner capability.
- **Paging self-tests:** `paging_selftest()` directly exercises generic map,
  single-page unmap, expected-PA batch unmap/free, MMIO map/unmap, and
  intentional alias/failure cases. These must be migrated deliberately to
  privileged test-only entry points rather than left as a public production
  bypass.
- **Thread/page-table tests:** the stack descriptor and mapping-integrity
  tests include temporary unmap/remap operations. A blanket ban on generic
  unmap without first migrating these tests would break legitimate fixtures;
  conversely, leaving the generic interface public would defeat owner checks.

### API migration constraints

The public #685 header currently exposes unscoped
`paging_map_page(va, pa, flags)`, `paging_unmap_page(va)`,
`paging_unmap_mmio_region(va, length)`, expected-PA batch unmap, and
expected-unmap/free preflight/commit. Expected physical addresses prove leaf
identity, not VA ownership. The migration therefore needs distinct internal
capabilities for heap, stack, PCI MMIO, firmware RAM, module image, and
test-only fixtures. Every batch must validate all VA intervals against the
same live capability before changing any PTE or PMM state; preflight/commit
must revalidate its generation. A PMM-only free batch must not be treated as
an unmap authorization.

### Firmware branch ancestry recheck

The GitHub compare endpoint reports #685 head
`ab624d63bce951a105192c985485bb452304bfd7` versus #697 head
`d1690ff130588435ddbb4b89c9c721488f7434e8` as **diverged**: 143 commits
ahead and 1,297 behind, with merge base
`495291ecf1f2eda34d507e1c8ed09af641e9bb86`. #698 is five commits ahead of
#697 and retains that older paging API lineage. This is a large ancestry gap,
not a small clean follow-on. Do not retarget or rebase these branches blindly;
first select the authoritative integration base and port the ACPI/firmware
semantics while preserving #685's newer teardown APIs and migrating all
owner-scoped callers together.

This call-site audit is source inspection only. No runtime code was changed,
no build or boot was run, and no PR was merged by this update.



## Owner-capability migration matrix (2026-12-02)

The #685 call-site inspection now identifies the concrete first migration
surface. The following is the required API ownership map; it is not yet a
source-code API or implementation.

| Caller / operation | Required authority | Migration rule |
|---|---|---|
| `heap_grow()` page map | Fixed heap-window authority | Replace unrestricted map with heap-scoped map; validate VA lies in the live heap interval. |
| Heap map-failure PMM-only free | Heap transaction authority, zero mapped VAs | Keep the empty-VA case explicit; it authorizes freeing only the exact allocated PMM page set, not arbitrary unmap. |
| Heap partial-growth rollback and poison cleanup | Heap-window authority | Same authority must cover every VA->PA leaf and every allocated page in one atomic batch. |
| `thread_kernel_stack_allocate()` map and rollback | Thread-stack arena authority plus allocated slot interval | Validate only the four usable pages; preserve both guard pages as reserved/unmapped. |
| `thread_kernel_stack_release()` and preflight | Thread-stack arena authority plus exact slot/generation | Preflight and commit must use the same slot identity and revalidate generation. |
| PCI BAR map, enable-failure rollback, normal unmap | Internal MMIO extent authority | Keep the handle inside paging's MMIO extent record; do not expose a raw VA/length pair as proof. |
| Firmware ACPI map, rollback and unmap | Firmware-RAM extent authority | Port #697/#698 semantics onto the common registry; preserve exact extent reuse and RO/NX/WB policy. |
| Future module image sections | Module reservation handle | Map/unmap section pages only through the loader-owned reservation; release only after lifecycle drain. |
| Paging/thread self-tests and corruption fixtures | Privileged test-only authority | Keep explicit, build/test-gated APIs; never hand this authority to heap, PCI, firmware, or module production callers. |

### API shape decision

Do not solve this by adding a public `owner` enum parameter to the existing
generic functions. An enum is forgeable by every caller and would turn the
ownership check into a caller assertion. Also do not treat an opaque pointer
or a caller-supplied numeric token as sufficient by itself if ordinary code
can manufacture or retrieve another subsystem's token.

For fixed kernel subsystems, prefer narrow owner-specific entry points
(e.g. heap page map/transaction, stack-slot map/transaction, and MMIO extent
map/release) whose private authority is held by the owning subsystem or
paging registry. For dynamically allocated module and firmware extents, use
an opaque handle issued by the registry, bound to owner class, exact interval,
generation, and state; only the creator/owner retains it. Do not export
registry internals or an API that lets arbitrary callers request another
owner's class.

The old unrestricted production interfaces
`paging_map_page()`, `paging_unmap_page()`, and ownerless expected-PA
unmap/free helpers must become private implementation details or
test/boot-only functions. Keep the following transaction properties:

1. Validate the complete set of VA ranges, expected leaf PAs, PMM ownership,
   and handle generation before the first PTE mutation.
2. A mapped-page unmap and PMM free batch is all-or-nothing. A zero-mapped
   PMM-only free is a separate explicit operation with no VA authority.
3. Preflight is advisory only; commit repeats the complete validation under
   the same exclusion discipline and checks the same generation.
4. Failed multi-page map must roll back only mappings admitted under the
   same in-progress authority; it must never call a generic unmap escape hatch.
5. Reservation release is separate from PTE removal. Heap and stack fixed
   windows remain reserved for their lifetime; MMIO retains its monotonic
   no-reuse rule unless the chosen extent policy explicitly supports safe
   release; module/firmware extents may be reused only after valid owner
   release.
6. Test-only alias/corruption operations are not a fallback for production
   callers and must not be compiled into an unrestricted production API.

### Important test migration exception

The current thread tests deliberately unmap/remap a live stack page, create
a cross-stack alias, and temporarily map a descriptor probe in the stack
arena. These are intentional corruption fixtures, not normal stack lifetime
operations. They cannot be silently granted the ordinary stack authority.
They must use a privileged test-only capability that can target a specifically
declared fixture interval and must restore/quarantine the fixture on every
failure path. The paging self-test has similar alias and rollback fixtures.
This test capability must be unavailable to module, heap, PCI and firmware
code.

### Implementation sequencing gate

Do not change the public paging signatures piecemeal. First add the registry
and private capability model behind the existing implementation, migrate the
heap, stack, MMIO, and test callers in one reviewed change set, then remove or
restrict legacy entry points. Firmware mapping must be ported only after this
shared contract is in place. Module VA allocation remains later in the chain:
the allocator must not be used until the owner-scoped map/unmap transaction,
reservation release, and lifecycle unload barriers are implemented and tested.

This matrix is derived from the live #685 source callsites. It is an API
migration plan only; no runtime code, build scripts, or test behavior changed
in this commit.



## Registry initialization, VA ownership map, and implementation gate (2026-12-02)

### Corrected address-space ownership map

Recomputing the x86-64 PML4 indices from the actual virtual addresses gives:

| Region | Half-open interval | PML4 index | Owner |
|---|---|---:|---|
| Heap | `0xFFFF800000100000 .. 0xFFFF800001100000` | 256 | Heap |
| Thread stacks | `0xFFFF800800000000 .. 0xFFFF800800180000` | 256 | Thread stack allocator |
| PCI MMIO | `0xFFFFC00000000000 .. 0xFFFFD00000000000` | 384 | MMIO allocator |
| Firmware RAM (PR #697) | `0xFFFFD00000000000 .. 0xFFFFE00000000000` | 416 | Firmware mapper |
| Paging self-test fixtures | Existing test VAs, including `0xFFFFE00000000000`-class dynamic aliases where selected | Test-selected | Test-only |

The heap and thread-stack windows both occupy PML4[256], but distinct PDPT subranges (heap PDPT[0], thread stacks PDPT[32]). PML4[256], [384], [416], and [448] are excluded from module VA allocation. PML4[257..383] are only candidates, not approved free space: the registry must inspect the live kernel root and reject any non-empty entry or collision before it can admit a range. The implementation may use PML4[257] only after that runtime admission check; other high-half entries remain unavailable until a complete owner/root audit proves otherwise.

The firmware interval at PML4[416] is introduced by the separate #697 branch and is not present in the #685 integration baseline. Its interval must be reserved in the common registry only when firmware mapping is actually ported to that baseline. Do not reserve it speculatively in #685 if doing so would conflict with an existing root owner.

### Boot-time initialization boundary

The #685 `kernel_main()` sequence is verified as:

1. `paging_init()`
2. `percpu_init()`
3. `usercopy_fault_frame_selftest()`
4. `paging_selftest()` (cleans up its test mappings and temporary root alias)
5. `heap_init()`
6. First `kmalloc()`, which can trigger heap page mapping.

The fixed-window registry must be initialized **after step 4 returns successfully and before step 5**. It must use static storage only: no `kmalloc()`, no PMM allocation, and no page-table mapping during registry initialization. If any reserved interval has an unexpected existing root entry/leaf, initialization fails closed before the heap or later subsystem can allocate from it. The paging self-test's dynamic root-alias scan must continue to run before registry initialization; if test order ever changes, it must explicitly exclude registered ranges.

### Registry record and capability invariants

The first implementation should use a bounded static record array with a compile-time capacity and explicit exhaustion failure. No heap-backed registry and no silent record eviction. Each live record tracks:

- owner class (fixed internal owner class, not caller-selected authority);
- exact half-open VA interval and page count;
- monotonically advancing generation (zero is invalid; wrap must fail closed);
- lifecycle state (reserved, mapping, live, draining, released);
- private owner identity / handle association;
- whether the interval is fixed-lifetime or dynamically releasable.

For dynamic capabilities, validate that a supplied handle points to an aligned record inside the registry array before dereferencing it, then validate live state, owner association, generation, and exact range. Never trust a raw VA, length, owner enum, or caller-supplied generation as a capability by itself. Fixed heap/stack/MMIO operations should use narrow owner-specific entry points and private subsystem authority, not a public API that accepts an arbitrary owner class.

A reservation is an interval claim independent of PTE presence. Guard pages remain reserved while unmapped. Mapping APIs require complete page coverage by one live reservation; a batch cannot straddle records or combine owners. Release requires the exact handle/generation and no remaining mappings or in-flight transaction. Fixed heap and stack outer reservations are never released during normal operation. MMIO must preserve its existing monotonic VA policy unless a separately reviewed extent-reuse contract is adopted.

### Mapping transaction contract

Every map/unmap/free operation follows this order under one paging/registry exclusion discipline:

1. Validate handle/owner/generation and overflow-safe canonical page-aligned range.
2. Validate every VA belongs to the same reservation and every expected VA->PA leaf is exact.
3. Validate the full PMM allocated-page set, including uniqueness and absence of duplicates.
4. Validate all required page-table structures and any allocation needed for the transaction.
5. Only after the entire preflight succeeds, mutate PTEs and PMM ownership.
6. On an injected/real commit failure, restore the exact prior PTE and PMM state or quarantine the reservation; never expose a partially released range.
7. Revalidate the reservation generation at commit. A preflight result is not a durable authorization.
8. Release dynamic VA only after the registry proves there are no mappings, transactions, references, or lifecycle pins remaining.

The initial implementation may retain the documented single-CPU contract, but all reservation and paging mutations must share one IRQ-save exclusion mechanism. Independent heap IRQ exclusion and paging IRQ exclusion do not serialize cross-owner operations. Do not claim SMP safety until a common lock/atomic protocol and shootdown semantics exist.

### Required build and test integration

The current `scripts/build.sh` compiles each kernel translation unit explicitly and separately lists every object in the final `ld` command. Any new registry translation unit must be added to **both** lists; adding it to only one creates either an uncompiled source or an unresolved link. The boot sequence must call registry initialization at the exact boundary above and fail boot if it rejects the layout.

Required tests before removing the legacy generic APIs:

- Registry init succeeds only with the expected empty VA windows and rejects injected root/leaf conflicts.
- Fixed heap/stack/MMIO intervals are non-overlapping, canonical, aligned, and exact.
- Module candidate PML4[258..383] admission checks the complete root entry and refuses all excluded/occupied slots.
- Reserve/map/unmap/release requires valid owner + generation; forged, stale, wrong-owner, partial-range, duplicate, and double-release attempts fail without mutation.
- Batch preflight validates all VA/PA and PMM entries before any PTE is cleared; commit rechecks generation and the complete set.
- Heap map failure with zero mapped VAs can free only its exact PMM page set; heap partial-growth rollback cannot unmap a non-heap VA.
- Thread-stack rollback/release handles four mapped pages while preserving two guard pages; slot generation prevents stale teardown.
- PCI MMIO enable-failure rollback and normal unmap are limited to the exact live BAR extent; a wrong length or duplicate unmap is rejected.
- Firmware map rollback/unmap uses firmware authority and preserves PR #698's extent reuse semantics only after its algorithm is ported and tested.
- Test-only corruption/alias operations cannot be called through production owner APIs and cannot leak test authority.
- Allocation, map, PMM commit, and rollback failure injection leaves either the exact original state or a quarantined, non-reusable reservation.
- Existing paging, heap, thread, address-space, PCI and ACPI regression suites pass; then full kernel build and QEMU boot prove integration.

### Completion status and safety decision

This section completes the source-derived **design and migration contract**, not the runtime implementation. The implementation is deliberately not started as a partial API conversion: the current public generic mapping/unmapping functions have many self-test callers, and the heap, thread-stack, and PCI callers must move together to avoid an unrestricted bypass or broken rollback. The PR #697/#698 firmware implementation is also on a divergent, older paging baseline. A runtime PR is ready to begin only when it can include the common registry, owner-specific caller migration, test-only API split, build integration, and the full regression evidence above as one coherent change set.

No runtime source, build script, or tests were modified by this documentation update.


### Exact implementation-readiness audit (2026-12-02, refreshed)

The current #685 source baseline was re-read after the documentation CI completed:

- `kernel/paging.c` is 70,086 bytes and still exports the unscoped map/unmap and expected-PA batch teardown entry points. Its public teardown path has no owner-capability parameter. The self-test itself calls these generic interfaces extensively, including alias and failure-injection fixtures.
- `kernel/heap.c` has its own `heap_irq_save()/heap_irq_restore()` around heap growth and rollback. It maps through `paging_map_page()`; a failed first mapping uses the zero-VA PMM-only free case, while partial growth uses expected VA/PA batch teardown.
- `kernel/thread.c` has a separate `thread_irq_save()/thread_irq_restore()` discipline. Stack allocation/release uses expected-PA teardown; self-tests deliberately unmap/remap live stack pages, create cross-stack aliases, and probe stack-arena mappings. These are privileged fixtures, not ordinary stack-owner operations.
- `kernel/paging.c` does not currently provide a common owner-registry lock or a shared exclusion primitive that serializes heap, thread and paging admission. Merely wrapping each subsystem's current IRQ-save region does not establish cross-subsystem serialization.
- `scripts/build.sh` explicitly compiles `paging.c`, `heap.c`, and `thread.c` separately and explicitly enumerates their objects in the final linker command. A new registry translation unit must be inserted in both places.

**CI interpretation for this documentation commit:** the exact-head Security Architecture job passed, including its architecture-contract validator. The Build and Boot workflow also concluded successfully, but its path classifier correctly skipped kernel build, ISO QEMU and native BIOS QEMU steps because this commit changed only `docs/KERNEL-MODULE-LIFECYCLE-CONTRACT.md`. Therefore this run is not evidence of a fresh kernel build or boot for the registry design.

**Implementation gate remains unchanged:** do not add a standalone registry file that no caller uses, and do not convert only the map API while leaving generic unmap/free bypasses. The next runtime patch must establish one shared paging/VA exclusion primitive, introduce private fixed-owner authorities plus generation-checked dynamic handles, migrate heap + stack + MMIO + privileged self-tests, and only then make legacy generic operations private/test-only. Firmware #697/#698 remains a separate older paging lineage and must be ported semantically after the common owner transaction exists.


## Shared paging exclusion prerequisite (2026-12-02, source recheck)

The #685 implementation baseline was rechecked before choosing a registry lock:

- `kernel/paging.c` contains several private inline `pushfq; popq; cli` critical sections, but exposes no shared paging/VA-registry exclusion primitive.
- `kernel/heap.c` owns private `heap_irq_save()/heap_irq_restore()`; `kernel/thread.c` owns separate `thread_irq_save()/thread_irq_restore()`. Both use local interrupt-flag save/restore, not a common lock object or shared lock API.
- The current source does contain private IRQ-save atomic-lock patterns in `kernel/ipc.c` (`ipc_lock`) and `kernel/pci.c` (`pci_config_lock`). They protect their own channel/configuration resources; neither exports a general lock primitive suitable for the paging registry. The `spinlock` text search alone was therefore too narrow to establish absence of all lock implementations.
- Consequently, the existing heap and thread guards cannot be described as one shared registry lock. A paging registry must not assume that entering either subsystem's private helper serializes all mapping owners.
- For the current explicitly single-CPU kernel, a narrowly scoped common IRQ-save exclusion primitive may serialize registry admission and PTE/PMM commit against interrupt re-entry, provided nested save/restore preserves the caller's IF state and every relevant transaction uses it. This is only a uniprocessor exclusion mechanism; it must not be advertised as SMP-safe.
- Before implementation, inspect the actual architecture interrupt/CPU header and boot initialization order, then place the common primitive in a dependency-neutral kernel header/source that can be used by paging, heap, and thread without circular includes. Do not duplicate another private `cli` helper and call it a shared lock.
- If/when SMP is introduced, replace or extend this mechanism with a real cross-CPU lock and defined interrupt/preemption ordering before enabling concurrent mapping operations.

Implementation gate: the common exclusion primitive, registry state transitions, owner capability validation, PTE updates, and PMM ownership commit must share one documented critical-section contract. Preflight remains advisory; commit repeats validation while holding that same exclusion. Legacy unscoped production unmap/free entry points remain a blocker until all production callers are migrated.


### Lock-pattern cross-check correction

A follow-up source search found two additional, relevant patterns that must be distinguished from a shared registry lock:

- `ipc_lock()` in `kernel/ipc.c` disables local interrupts, acquires its channel's atomic flag, and restores the caller's interrupt-enable state on unlock.
- `pci_config_lock()` in `kernel/pci.c` uses the same IRQ-save + atomic test-and-set pattern for the PCI configuration address/data register pair.
- These are useful implementation references for acquire/release ordering and nested interrupt-state preservation. They are private to IPC and PCI and do not serialize paging, heap, thread-stack, firmware, and module VA ownership as one registry.
- The correct conclusion is therefore **no reusable shared paging/VA registry lock API was found**, not that the kernel has no atomic IRQ-safe locks at all. A common primitive should be extracted/designed deliberately, with explicit single-CPU/SMP semantics, rather than reusing or reaching into either subsystem's private lock.


## Boot-time placement and UP guard integration audit (2026-12-02)

The live #685 boot path was re-read around paging and heap initialization:

1. Physical memory initialization and PMM self-tests complete first.
2. `paging_init()` establishes the kernel root and its temporary smoke mapping, then removes that mapping before returning.
3. `percpu_init()` initializes the explicitly single-CPU usercopy fault state.
4. `usercopy_fault_frame_selftest()` completes.
5. `paging_selftest()` completes its page-table, mapping, alias and transaction fixtures.
6. `heap_init()` runs next; the first `kmalloc()` may grow/map the heap.

Therefore, if the registry is initialized from the boot path, the only currently justified placement is **after successful `paging_selftest()` and before `heap_init()`**. Initialization must be static/allocation-free: no `kmalloc()`, PMM allocation, or page mapping while the registry is validating its initial reserved windows. A failure must stop boot before heap users can issue mappings.

Architecture/header inventory on this baseline:
- `kernel/include` has no dedicated `cpu.h`, `interrupts.h`, or `irq.h` abstraction; interrupt/CPU setup is currently concentrated in `kernel/kernel.c`, `kernel/idt.asm`, and local inline assembly in C translation units.
- The build script compiles each C translation unit explicitly and separately enumerates the final linker object list. Any new `irq_guard.c` or `va_registry.c` must be added to both lists, and to relevant CI path classification/tests.
- Existing `heap_irq_save/restore` and `thread_irq_save/restore` are balanced local nesting pairs. Paging also has direct IRQ-save/restore critical sections. A shared single-CPU guard must support nested entry across these call layers (for example heap -> paging -> PMM), preserve the original IF state only at the outermost exit, and fail closed on depth overflow/underflow.
- A plain non-recursive spinlock is not a safe drop-in: heap and thread operations call paging while already inside their own IRQ-disabled critical sections, so a shared lock acquired again by paging would self-deadlock on the current CPU.
- A nested IRQ-depth guard is only local-CPU interrupt exclusion. It is not a cross-CPU mutex and must remain explicitly UP-only until SMP lock and interrupt/preemption ordering are designed and tested.

Implementation order is now constrained:
1. Add and unit/self-test the nested UP IRQ guard; migrate heap, thread and paging critical sections to the same guard without changing public mapping behavior yet.
2. Add the static VA reservation registry and initialize it between paging self-test and heap initialization.
3. Add owner-specific heap/stack/MMIO operations and generation-checked dynamic reservations.
4. Migrate every production map/unmap/free caller and privileged paging self-test fixture. Keep generic legacy mutation private/test-only only after call-site coverage proves there is no production bypass.
5. Extend build/CI mapping and boot regressions. Do not start firmware #697/#698 port or module VA allocation before the shared transaction contract is live and tested.
