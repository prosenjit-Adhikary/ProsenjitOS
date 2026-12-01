# Phase 1 Process / Object / IPC Lifetime and Driver-Service Ownership Audit

Date: 2026-12-01

Audit baseline: stacked PR #642 -> #666 -> #671. This is a source-contract audit only; it does not change kernel behavior.

## Scope and constraints

- Audit process, thread, object/handle, IPC waiter/channel, driver/device, and service callback/context lifetime.
- Do not create or modify a filesystem/VFS implementation.
- Do not merge or modify `main`.
- Keep the existing PR stack unmerged.
- Treat single-CPU interrupt exclusion as a current implementation constraint, not as SMP-safe synchronization.

## Repository / PR baseline

| PR | Base | Head | State | Changed files |
|---|---|---|---|---:|
| #642 Transactional Wait/Reap | main | `a6df5f13d26d30a2f21587ad893b75f8089179ac` | Open, Ready for Review, unmerged | 80 |
| #666 Driver Trust | #642 head | `e20cc242944d00fbc3ec0b588098efe6f2be923f` | Open, Draft, unmerged | see PR |
| #671 Service Lifecycle Rollback | #666 head | `b9567066be02de7dfef5410a6cca820f94dc911e` | Open, Draft, unmerged | 2 |

PR #642 is substantially broader than its title: it changes 80 files (23,268 additions / 1,325 deletions), including boot, process/thread/IPC/object, ProsenjitFS, and VFS files. This is not evidence of a duplicate filesystem implementation, but it is a significant review-scope warning. Review the full patch and keep unrelated filesystem/VFS work out of the next lifetime-contract change.

The latest workflow runs associated with the exact inspected heads of #642, #666, and #671 report completed success for both Build/Boot and Security Architecture workflows. This does not replace an independent code review or prove the lifetime contracts below.

## Findings

### F1 — IPC waiter does not visibly pin channel-object lifetime (high)

Evidence:
- `kernel/ipc.c: ipc_channel_wait()` calls `thread_block(channel)` and appends the thread pointer to `channel->waiters[]`; it does not call `object_retain(&channel->object)`.
- `ipc_channel_cancel_waiter()` removes the waiter entry but does not itself release a channel reference. The normal receive detach path clears `thread->wait_channel`, also without an object release.
- `kernel/object.c: object_release_impl()` changes the object type to `PROS_OBJECT_NONE` when its reference count reaches zero.

Risk:
A final handle/object release can invalidate the channel header while a waiter is still linked unless another owner guarantees the channel remains alive. The waiter list currently authenticates thread identity and back-pointers, but that is not the same as holding a lifetime reference to the channel.

Required contract:
Either each linked waiter owns a channel reference, released exactly once on every detach/cancel/wake-completion path, or channel destruction must be explicitly blocked until all waiters and receive reservations are gone. Define who owns the initial reference and who performs final destruction.

Required regressions:
- Close the final handle while one or more receivers are blocked.
- Cancel/terminate a waiter and verify reference count and waiter list return to baseline.
- Exercise wake -> retry -> detach, cancellation, failed receive, and process termination for exactly-once release.
- Verify a channel cannot be reinitialized/reused while a stale waiter or reservation exists.

### F2 — Driver and device registries retain caller-owned descriptor pointers (high)

Evidence:
- `kernel/driver.c: pros_driver_register()` stores `drivers[i].driver = driver`; it does not copy the descriptor, ID array, ops table, dependency strings, or their backing storage.
- `pros_device_register()` stores `devices[i].device = device`; the registered device also carries caller-provided `name`, `bus_data`, and driver-private pointers.
- `pros_driver_unregister()` checks whether a registered device is currently bound to that driver, but there is no visible reference count or active-callback pin.
- `pros_device_unregister()` rejects a currently bound device, but there is no visible active-operation counter or registry lock around callback execution and unregister.

Risk:
The registry relies on undocumented external storage lifetime and serialized mutation. A driver descriptor, ops table, ID array, dependency string, device descriptor, or context can become stale while the manager still holds its address. Concurrent unregister/bind/remove is not protected by an explicit ownership protocol.

Required contract:
Choose and document one model:
1. manager-owned immutable descriptor copies plus an explicit owner for callback code/context; or
2. caller-owned descriptors with a mandatory lifetime pin/reference and unregister preflight that proves no bound device, callback, or active operation remains.

Add an explicit BINDING/UNREGISTERING exclusion rule and a documented synchronization boundary before SMP or concurrent service-manager use.

Required regressions:
- Reject unregister while a device is bound or a callback is active.
- Prove unregister waits for or rejects in-flight probe/remove/suspend/resume operations.
- Verify descriptor/ID/ops/dependency storage cannot be invalidated before successful unregister.
- Verify device/name/bus_data/driver_data ownership across removal and failed probe rollback.

### F3 — Service callback/context lifetime is documented but not owned or releasable (high)

Evidence:
- `kernel/service_manager.c: service_register()` copies the definition structure by value, then copies only service/dependency names. The callback pointers and `context` remain caller-owned.
- `kernel/include/service_manager.h` explicitly requires callbacks/context to remain valid while registered.
- There is no `service_unregister()` API in the current service-manager interface. `service_manager_init()` clears registrations once no service is active, but a stopped service remains registered until that reset.
- The manager is explicitly single-owner and non-reentrant; concurrent operations and callback re-entry are unsupported.

Risk:
The contract places indefinite lifetime responsibility on the caller, but offers no per-service unregister operation to release that ownership. A stopped service can later be restarted, so its callback/context must remain valid after stop.

Required contract:
Add a defined unregister/release lifecycle (or an explicit permanent-static-lifetime rule for all registrations). Unregister must reject active services, active dependants, and callbacks in flight; only successful unregister releases the callback/context owner. Define who owns driver service context and how driver unload is ordered against service stop/unregister.

Required regressions:
- Stop a service, attempt unregister while a dependant is active, then retry after dependants stop.
- Reject unregister during start/stop callback execution.
- Prove no callback can run after successful unregister.
- Verify rollback failure keeps the failed service and all required dependencies pinned.

### F4 — Object/handle lifetime remains single-CPU serialized, not SMP-safe (medium / architectural gate)

Evidence:
- `kernel/object.c` wraps retain/release and handle-table operations in local interrupt exclusion.
- The implementation comments explicitly state that this is a single-CPU transaction and not an SMP lifetime lock.
- Handle validation and object reference ownership are separate operations; a successful validation is not a general-purpose long-lived object pin.

Required contract:
Keep all current call paths within the single-CPU contract. Before SMP, introduce a real lock/atomic reference protocol and a get/put-style API that combines handle lookup with a retained object reference. Never treat a successful handle check as permission to keep using an unpinned pointer after leaving the critical section.

Required regressions:
- Concurrent lookup/close/duplicate/close-all stress once SMP support is introduced.
- Stale-generation handle tests at slot retirement boundaries.
- Verify final object release cannot race with a successful lookup that has not yet acquired a reference.

## What is already present

- Process registry identity checks and bounded ancestry validation.
- Transactional process/thread teardown preflight and run-queue removal before link clearing.
- IPC waiter registry/back-pointer validation, bounded waiter arrays, reservation tokens, and receive reserve/commit/cancel.
- Driver dependency checks and refusal to unregister a driver while a registered device remains bound.
- Service dependency ordering, reverse-order rollback, active-state tracking, and explicit single-owner/non-reentrant documentation.

These are useful controls, but they do not close the independent ownership gaps above.

## Next implementation order

1. Define the common lifetime vocabulary: owner, borrower/reference, active operation, unregistering, final release.
2. Close F1 first: IPC waiter/channel reference ownership and destruction gate.
3. Close F2: driver/device descriptor ownership and in-flight callback pinning.
4. Close F3: service unregister and callback/context ownership, then bind driver-service shutdown ordering.
5. Keep F4 as an explicit SMP gate; do not claim SMP safety from local interrupt masking.
6. Add focused regressions for each contract before implementation is marked complete.

## Non-goals

- No filesystem or VFS implementation work.
- No duplicate filesystem implementation.
- No merge of #642, #666, or #671.
- No direct changes to `main`.
