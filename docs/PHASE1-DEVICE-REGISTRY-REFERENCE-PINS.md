# Device Registry Reference Pins

## Contract

- `pros_device_get_ref(id)` returns the registered device pointer and increments that registry slot's reference count.
- Every successful acquire must be paired with exactly one `pros_device_put(id, pointer)`.
- A put with the wrong pointer, or without a matching outstanding reference, returns `PROS_DRIVER_EINVAL`.
- A missing device returns `PROS_DRIVER_ENODEV`; reference-count overflow fails closed.
- `pros_device_unregister(id)` returns `PROS_DRIVER_EBUSY` while any acquired references remain.
- `pros_driver_unbind(id)` also returns `PROS_DRIVER_EBUSY` while references remain, protecting `driver_data` and callback-backed resources during pinned use.
- The legacy `pros_device_get(id)` remains available for compatibility but is unpinned; new code must not retain its result.

## Implementation in this change

- Added per-device-slot reference counts.
- Added acquire/release API and exact slot/pointer validation.
- Device unregister refuses to retire a pinned slot; unbind refuses to tear down driver-owned resources while a pin is held.
- Driver self-test checks acquire, unregister rejection, successful release, and double-put rejection.
- Device broker grant/revoke/check paths now use balanced pins and no longer use the raw getter.
- Display bind/unbind/info/present paths now pin the device while inspecting or invoking its backend.

## Limits

The pin protects descriptor lifetime against unregister/reuse. It does not serialize field mutation, unbind, or broker operations against SMP concurrency; the current registry remains single-CPU and has no lock/atomic protocol. It also does not deep-copy the caller-owned device descriptor or its name/context. Those metadata ownership findings remain open. Driver descriptor/module lifetime and failed-probe rollback are also not addressed here.
