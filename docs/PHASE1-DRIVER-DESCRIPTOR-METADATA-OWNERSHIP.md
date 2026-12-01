# Phase 1 — Driver Descriptor Metadata Ownership

## Scope

This change closes the borrowed-metadata portion of the driver-registry ownership
finding. It does not claim callback-module lifetime or SMP safety is solved.

## Registry-owned data

On successful `pros_driver_register()`, the registry now copies:

- Driver name and version into bounded slot-owned buffers.
- The complete declared `pros_driver_id` array.
- The callback table (`struct pros_driver_ops`) by value.
- Every declared dependency name into bounded slot-owned buffers.
- Scalar descriptor fields into a registry-owned descriptor.

The registry's matching and dependency-resolution paths use that copied descriptor.
The original descriptor address is retained only as an opaque unregister token;
it is not dereferenced after registration. Callers must pass the same address to
`pros_driver_unregister()`.

`pros_driver_find()` returns a pointer to the registry-owned descriptor. That
pointer remains valid until successful unregister and must not be retained after
that point.

## Callback code and module lifetime remain external

Copying the callback table copies function-pointer values, not executable code.
The module or static code containing probe, remove, suspend, resume, and
probe_abort must remain resident while the driver is registered and while
callbacks can execute. The current registry does not provide module references,
executable-image pins, unload barriers, or callback-owner handles.

A future module-lifetime change must acquire a provider/module reference before
publishing a driver, keep it through all bound devices and in-flight callbacks,
and release it only after unregister has made the driver unreachable and all
callback execution has drained.

## Validation

The driver self-test mutates the caller's original name, version, and ID storage
after registration and verifies that lookup still returns the original copied
values and callback entry. It then unregisters using the original descriptor
address.

The change does not make the driver registry SMP-safe. Registry mutation and
reference operations still rely on the existing single-CPU execution model.
Device descriptor/name and opaque bus_data/driver_data ownership are separate
remaining work items.
