# Phase 1 Driver and Device Metadata Ownership Audit

## Scope

This audit covers the public registration descriptors in `kernel/include/driver.h`, the registry implementation in `kernel/driver.c`, and the device broker's use of registry lookups. It does not change filesystem/VFS code.

## Verified implementation status at PR #685

### Driver descriptors (F2-A) — metadata copy implemented

PR #680 copies the registered driver descriptor, name/version strings, hardware-ID array, dependency strings, and callback table into registry-owned slots. The caller's descriptor address is retained only as an opaque unregister token and is not dereferenced after successful registration.

The callback function pointers still refer to externally owned executable code. The module/code owner must keep that code resident while the driver is registered and while any bound device or failed-probe rollback can invoke it. No module pin/unload manager is implemented.

### Device descriptors (F2-B) — descriptor and name copy implemented

PR #685 copies each `pros_driver_device` and its optional bounded name into registry-owned slot storage. The caller's descriptor is used only as registration input; the assigned device ID is written back, but registry state changes and driver callbacks operate on the registry-owned copy. Mutating the caller's descriptor or name after registration therefore cannot alter the registered identity or hardware ID.

Opaque context remains externally owned:
- `bus_data` is bus-owned and must outlive registration and all driver callbacks that use it.
- `driver_data` is owned by the currently bound driver; the registry clears the pointer during unbind but does not free the object.
- The registry does not deep-copy arbitrary pointed-to contexts.

The PCI bridge path uses a temporary static descriptor as registration input, then releases that descriptor slot after the registry copy succeeds or fails. The published device retains the separately owned PCI inventory context through `bus_data`.

### Lookup lifetime (F2-C) — pinned API implemented; legacy API remains

PR #678 added `pros_device_get_ref()` / `pros_device_put()` and makes unregister and unbind reject outstanding device references. The device broker and display consumers on this branch use balanced pins. The legacy `pros_device_get()` remains available as an explicitly unpinned compatibility lookup; callers must not retain its pointer across unregister-capable operations.

## Remaining implementation work

1. Add an explicit driver-module/code ownership contract that can pin executable callback code until unregister and all bound-device callbacks, including `probe_abort` and `remove`, have completed.
2. Define and enforce ownership/pinning for opaque `bus_data` and `driver_data` contexts. Descriptor copying does not make those pointed-to objects safe to release early.
3. Migrate or remove remaining legacy `pros_device_get()` consumers; retain it only where a strictly synchronous, non-retaining use is proven.
4. Audit driver unregister and device unbind ordering against callback/module lifetime and any future asynchronous callback work.
5. Preserve the current single-CPU assumptions explicitly; this series does not claim SMP-safe registry locking or atomic reference management.
6. Add targeted tests for context-owner teardown and module unload once a real module lifecycle API exists. Do not invent a fake module pin abstraction before the loader/runtime has a concrete ownership contract.

## Safety boundary

This change does not deep-copy metadata, does not add refcounts, does not make the registry SMP-safe, and does not close F2-A/F2-B/F2-C. The audit findings remain open until implementation and exact-head Build/QEMU plus Security Architecture checks pass.
