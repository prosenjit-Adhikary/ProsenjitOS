# Driver Probe Failure Rollback Contract

## Problem

A driver's `probe()` callback can acquire resources and publish a partial pointer through
`device->driver_data` before returning an error. The registry previously cleared
`driver_data` immediately after the error, without giving the driver a chance to
release those resources. This could leak allocations or leave hardware partially
initialized.

## Contract introduced by this change

- Driver ABI is advanced to version 2.
- `struct pros_driver_ops` gains an optional `probe_abort(device)` callback.
- When `probe()` returns anything other than `PROS_DRIVER_OK`, the registry invokes
  `probe_abort()` if supplied, before clearing `driver_data` and marking the device
  `PROS_DEVICE_FAILED`.
- The device remains in `PROS_DEVICE_BINDING` while rollback runs. Re-entrant
  unregister, recursive bind, and manager reset remain blocked.
- The callback executes under the existing single-CPU callback-depth guard.
- The callback is a cleanup notification and must not fail; it should release every
  resource acquired by the failed probe and clear any partially published
  `driver_data`.
- Drivers that acquire resources during probe must implement `probe_abort`. Drivers
  that acquire no resources may leave it null.
- The callback code and its owning module must remain resident while probe/rollback
  can execute.

## Compatibility and limits

The ABI version bump requires drivers to compile against the version-2 header.
The new callback is optional for source compatibility, but resource-owning drivers
must provide it. This change does not add module pinning, descriptor deep-copy,
SMP synchronization, or a general device-resource transaction framework.

## Tests

The driver self-test forces a probe failure after publishing partial driver data,
verifies that rollback executes exactly once, verifies re-entrant lifecycle
operations are rejected during rollback, checks that the failed device retains no
driver data, and then confirms a subsequent bind/unbind succeeds.
