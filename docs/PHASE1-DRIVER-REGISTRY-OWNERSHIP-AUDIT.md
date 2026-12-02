# Phase 1 Driver Registry Ownership Audit

Date: 2026-12-01

Audit baseline: Phase 1 lifetime stack through PR #673 (IPC waiter channel pin). This is a source-contract audit; it does not change kernel behavior.

## Scope and constraints

- Audit driver descriptor, device descriptor, callback, callback-context, and registry-slot lifetime.
- Do not implement or duplicate filesystem/VFS work.
- Do not start application integration.
- Do not merge this branch or modify `main`.
- Treat the current driver manager as single-CPU / non-reentrant unless a stronger synchronization contract is explicitly implemented.

## Baseline and current production usage

- PR #673 adds a waiter-owned IPC channel reference and a separate receive-reservation reference. Its exact-head Build/boot and Security Architecture workflows pass. PR #673 remains Draft/Open/Unmerged.
- The production boot path enumerates PCI devices and calls `pros_driver_register_pci_device()`; it does not currently register a production driver descriptor or bind a production driver.
- PCI bridge descriptors are stored in the manager's static `pci_bridge_devices[]` array. Their `bus_data` points into the static `pci_inventory[]` array in `kernel/kernel.c`, and the current name is a static string literal. These particular objects have boot-lifetime backing storage.
- The in-tree driver-manager, display, and device-broker self-tests use a mix of static and stack descriptors. The stack-backed test descriptors are unregistered before the test returns. This does not establish a safe general-purpose dynamic registration contract.

## Findings

### F2-A — Driver registry borrows the entire descriptor graph without pinning or copying (Medium)

Evidence:
- `pros_driver_register()` stores the caller's `struct pros_driver *` directly in `drivers[i].driver`.
- The stored descriptor itself contains further borrowed pointers: `name`, `version`, `ids`, `ops`, and each dependency string.
- Later lookup and bind paths dereference these fields: `driver_find_name()`, `driver_dependency_walk()`, `pros_driver_find()`, and `pros_driver_bind()`.
- No descriptor graph copy, code/module pin, owner reference, or lifetime token is acquired at registration.

Risk:
A caller can return from a registration scope, mutate an ID/dependency array, or release the backing module while the registry still retains the descriptor or one of its nested pointers. A successful registration currently means “borrow this pointer indefinitely until unregister”, but that contract is neither enforced nor sufficient for future unloadable drivers.

Required contract:
Choose one explicit model before dynamic driver loading:
1. Copy immutable metadata (including bounded strings, IDs, and dependency names) into manager-owned slots; separately pin the callback code/module and callback context until unregister completes; or
2. Require caller-owned immutable descriptor storage and a registration owner pin, with unregister refusing to release it while any device, dependency, or callback references it.

Do not assume copying function pointers makes callback code lifetime safe.

### F2-B — Device registry retains caller-owned mutable descriptors and nested context pointers (Medium)

Evidence:
- `pros_device_register()` stores the caller's `struct pros_driver_device *` directly in `devices[i].device`.
- The descriptor contains a caller-provided `name`, `bus_data`, and driver-populated `driver_data`; the registry does not copy or pin those backing objects.
- `pros_driver_register_pci_device()` also stores the supplied `name` and `bus_data` in its static bridge descriptor.
- `pros_device_get()` returns a raw borrowed pointer with no get/put or operation pin.
- Display and device-broker paths retain/use pointers returned by `pros_device_get()`; display additionally dereferences the backend and its callback context from `driver_data`.

Risk:
The current PCI boot caller happens to use static-lifetime inventory and a string literal, and the current self-tests clean up before stack storage expires. The public API permits shorter-lived or mutable caller storage, and consumers receive unpinned pointers. A future hotplug/device owner could invalidate the descriptor, name, bus context, or backend context while the manager or a consumer still uses it.

Required contract:
Use manager-owned device records with explicitly owned/copyable metadata, or require a documented caller lifetime pin. Define ownership and release for `bus_data` and `driver_data`; they are opaque pointers and must not be silently treated as manager-owned. Replace raw long-lived `pros_device_get()` use with a scoped lookup/operation pin before concurrent unbind/removal is enabled.

### F2-C — Probe callback has no in-flight ownership barrier; BINDING is not protected from unregister (High for re-entrant callback use)

Evidence:
- `pros_driver_bind()` sets `device->state = PROS_DEVICE_BINDING` and calls `driver->ops->probe(device)`.
- The driver pointer is assigned to `device->driver` only after probe succeeds.
- `pros_device_unregister()` rejects only when `device->driver` is non-NULL; it does not reject `PROS_DEVICE_BINDING`.
- `pros_driver_unregister()` rejects only when a registered device's `device->driver == driver`; during probe that field is still NULL.
- There is no in-flight callback count, driver UNREGISTERING state, device operation pin, or registry lock around the callback boundary.

Risk:
A probe callback that re-enters the manager can unregister its own device while it is in BINDING, or unregister its driver while the probe function is executing. Even on one CPU, callback re-entry can invalidate registry membership and the descriptor/code currently being used. This is not merely a future SMP race.

Required contract:
Publish an explicit operation pin before invoking any callback. While probe is active, reject device unregister, driver unregister, duplicate bind, and manager reset. Keep the driver/module and device/context owners pinned until callback return and probe commit/rollback finish. Make BINDING an enforced lifecycle state, not only a descriptive enum value.

### F2-D — Manager reset silently discards live registry ownership (Medium)

Evidence:
- `pros_driver_manager_init()` unconditionally clears every driver and device slot, resets IDs, and marks static PCI bridge descriptors REMOVED.
- It does not require an empty registry, invoke remove callbacks, revoke grants through a full lifecycle transaction, or reject reset while a callback/operation is active.

Risk:
If called after registration or binding, manager reset can orphan bound-device resources and discard the only registry references while callers still hold descriptor pointers. Current boot/self-test ordering may avoid this in the observed path, but the public init API does not enforce one-shot initialization.

Required contract:
Make initialization one-shot and reject repeated calls after publication, or provide a manager shutdown/reset transaction that first rejects new operations, drains callbacks, unbinds devices, revokes grants, unregisters records, and only then clears slots.

### F2-E — Remove callback is partially protected by current bound-pointer checks, but callback ownership is implicit (Medium)

Evidence:
- `pros_driver_unbind()` calls `driver->ops->remove(device)` while `device->driver` still points to the driver. The current unregister functions therefore reject normal removal of that same bound driver/device during the callback.
- On successful remove, the broker grants are dropped and the device's driver and driver_data fields are cleared.
- The driver ABI also declares suspend/resume callbacks, but the current audited tree has no invocation path for them.

Risk:
The current bound-pointer check is a useful guard for the ordinary remove path, but it is incidental rather than a general in-flight callback contract. Future suspend/resume or other callbacks could bypass it. A failed probe also returns without a defined driver-specific rollback callback; the manager clears `driver_data` but cannot prove that partially acquired resources were released.

Required contract:
Use the same explicit callback pin for probe/remove/suspend/resume and any future asynchronous completion. Define failed-probe rollback semantics (e.g. a dedicated abort callback or a strict probe contract that self-rolls back before returning failure). Do not claim suspend/resume lifetime safety until those paths exist and are tested.


### F2-F — Registered dependants do not pin dependency drivers (Medium)

Evidence:
- Dependencies are stored as names in `struct pros_driver.dependencies[]` and resolved by `driver_find_name()` during `driver_dependency_walk()`.
- `pros_driver_unregister()` checks bound devices only; it does not scan registered drivers for dependency names that resolve to the target descriptor.
- A driver can therefore be unregistered while another registered driver still declares it as a dependency, provided no device is currently bound to the target.

Risk:
The dependent driver remains registered with a dependency that no longer resolves. Future bind attempts fail late, and a future unloadable dependency could release callback code/resources while dependants still assume its availability.

Required contract:
Track dependency edges by stable driver identity (not only mutable names), and reject unregister while any registered or active dependant retains the target. Unregister dependants in reverse dependency order.

### F2-G — Driver names are not unique although dependency resolution uses names (Low / correctness)

Evidence:
- `pros_driver_register()` rejects duplicate descriptor pointers but does not reject a second descriptor with the same `name`.
- `driver_find_name()` returns the first matching registered name, so dependency resolution becomes registration-order-dependent when names collide.

Risk:
Two distinct registered descriptors can claim the same dependency identity. A dependent driver may bind against a different descriptor than intended, and unregistering one duplicate can change which descriptor later dependency walks resolve.

Required contract:
Reject duplicate normalized driver names at registration, or replace string-based dependency identity with an immutable unique driver ID and generation.

## Existing controls

- Driver dependency graph validation detects missing dependencies and cycles during bind.
- Driver unregister refuses while a device is successfully bound to that descriptor.
- Device unregister refuses while a device is successfully bound.
- Successful unbind invokes remove before clearing the driver pointer and drops device grants.
- PCI boot inventory and bridge descriptors currently have static storage duration.
- The current implementation is not documented or implemented as SMP-safe; no SMP safety is inferred from the present single-CPU flow.

These controls do not close the borrowed descriptor graph, raw device lookup, probe re-entry, or manager-reset gaps above.

## Required regression matrix before F2 implementation is considered complete

1. Register a driver whose descriptor/IDs/ops/dependency strings are backed by temporary storage; prove registration either copies/pins all required data or rejects the lifetime model.
2. Register a device with temporary name/bus/context storage; prove ownership is explicit and cannot be invalidated while registered.
3. In a probe callback, attempt device unregister, driver unregister, duplicate bind, and manager reset; each must fail safely without changing the active callback's descriptor or registry slot.
4. Make probe fail after simulated partial acquisition; verify rollback runs exactly once and no driver_data/context remains published.
5. In a remove callback, attempt recursive unbind/unregister and verify deterministic rejection.
6. Verify device lookup pins the device and backend/context for the complete operation before concurrent unbind/removal is enabled.
7. Attempt manager init twice with live registrations and with a bound device; require rejection or a complete ordered shutdown.
8. Add callback-in-flight tests for suspend/resume when those callbacks become callable.

## Recommended implementation order

1. Add manager lifecycle state and one-shot init/reset preflight.
2. Add driver/device operation pins and an explicit callback-in-flight count; enforce BINDING/UNREGISTERING states.
3. Decide metadata ownership (manager-owned immutable copies versus caller-owned pinned descriptors) and apply it consistently to nested pointers.
4. Add scoped device lookup/put for display, device broker, and future consumers.
5. Define probe failure rollback and callback/module/context ownership.
6. Add regressions from the matrix, then rerun Build/boot and Security Architecture workflows on the exact PR head.

## Non-goals

- No filesystem/VFS changes.
- No app integration.
- No merge of PR #642, #666, #671, #672, or #673.
- No direct changes to `main`.
