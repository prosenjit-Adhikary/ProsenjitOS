# Phase 1 Driver and Device Metadata Ownership Audit

## Scope

This audit covers the public registration descriptors in `kernel/include/driver.h`, the registry implementation in `kernel/driver.c`, and the device broker's use of registry lookups. It does not change filesystem/VFS code.

## Confirmed current ownership model

### Driver descriptors (F2-A)

`pros_driver_register()` stores the caller's `const struct pros_driver *` directly in a registry slot. It does not copy the descriptor or nested metadata. The following are therefore borrowed:

- `name` and `version` strings;
- `ids` array and its elements;
- `ops` table and callback code;
- dependency strings referenced by `dependencies[]`.

The registry reads these objects after registration during name lookup, dependency traversal, match selection, probe, and remove. A caller that frees, mutates, or unloads any of them before successful unregister can cause stale reads or callback execution through invalid code.

The existing registration checks validate string termination and array counts, but validation does not transfer ownership or pin storage. Duplicate-name and dependency-unregister guards also rely on the borrowed strings remaining valid.

### Device descriptors (F2-B)

`pros_device_register()` stores the caller's mutable `struct pros_driver_device *` directly. The registry assigns/updates `id`, `state`, `driver`, and `driver_data`, and reads the descriptor later during bind, unbind, lookup, broker checks, and unregister.

- The descriptor object and `name` storage are borrowed.
- `bus_data` is opaque bus-owned context; the registry does not free it.
- `driver_data` is opaque bound-driver-owned context; it is cleared by unbind but not freed by the registry.
- The caller must not mutate registry-managed fields while the device is registered.
- The descriptor and its referenced name/context must outlive successful unregister and any in-flight operation.

The PCI bridge path uses a static internal descriptor array, but that special static storage does not make the public registration API safe for temporary/dynamically allocated descriptors.

### Lookup lifetime (F2-C)

`pros_device_get()` returns a raw pointer with no reference acquisition. A caller can retain it while another path unregisters the device and invalidates the pointer. The device broker currently performs short synchronous reads through this API; that usage does not establish a general safe lifetime contract for future asynchronous consumers.

## Interim contract added to the public header

The header now explicitly documents the current borrowed-lifetime requirements for driver and device descriptors, nested metadata, opaque context, and callback code. This is documentation of current behavior, not a claim that dynamic unload or concurrent teardown is safe.

## Required implementation work (not closed by this audit)

1. Choose a driver metadata ownership model: deep-copy bounded strings and ID arrays into registry-owned storage, while separately pinning the callback table/code and opaque driver context/module.
2. Choose a device descriptor model: registry-owned internal descriptor or caller-owned stable object with an explicit registration token; define ownership of name and bus context.
3. Add `pros_device_get_ref()` / `pros_device_put()` (or equivalent handle API), track references in each slot, and reject unregister while references remain.
4. Migrate every raw lookup consumer, including the device broker, to balanced acquire/release paths.
5. Define driver-context teardown ordering so remove callbacks finish before module/code/context release.
6. Add negative tests for descriptor mutation, temporary strings/arrays, unregister with outstanding references, and callback/module lifetime.

## Safety boundary

This change does not deep-copy metadata, does not add refcounts, does not make the registry SMP-safe, and does not close F2-A/F2-B/F2-C. The audit findings remain open until implementation and exact-head Build/QEMU plus Security Architecture checks pass.
