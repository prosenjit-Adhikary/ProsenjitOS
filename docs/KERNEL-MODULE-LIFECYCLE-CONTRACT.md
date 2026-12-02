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
