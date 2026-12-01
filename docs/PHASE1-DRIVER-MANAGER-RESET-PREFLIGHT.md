# Driver Manager Reset Preflight

## Scope

This change closes the Phase 1 driver-lifecycle audit item F2-D: manager initialization previously behaved like an unconditional reset and cleared published driver/device registry slots.

## Contract

- `pros_driver_manager_init()` is an initialization operation, not a registry reset API.
- The first initialization remains permitted.
- Re-initialization is rejected with `PROS_DRIVER_EBUSY` while any driver or device slot is published.
- Callback-time initialization remains rejected by the existing callback-depth guard.
- Callers must retire entries through the driver/device lifecycle APIs before a later initialization can proceed.

## Regression coverage

The driver self-test now attempts manager initialization after publishing a driver and device. It requires `PROS_DRIVER_EBUSY`, verifies the device lookup still returns the same object, and verifies the driver remains registered.

## Remaining limitations

This preflight does not solve borrowed descriptor/device metadata lifetime, raw unpinned `pros_device_get()` pointers, or failed-probe rollback. Those remain separate Phase 1 ownership tasks. The registry still assumes the current single-CPU execution model; SMP synchronization/locking is not introduced here.
