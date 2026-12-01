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

### F1 — IPC waiter does not independently pin channel-object lifetime (medium / API ownership contract)

Evidence:
- `kernel/ipc.c: ipc_channel_wait()` calls `thread_block(channel)` and appends the thread pointer to `channel->waiters[]`; it does not call `object_retain(&channel->object)`.
- `ipc_channel_cancel_waiter()` removes the waiter entry but does not itself release a channel reference. The normal receive detach path clears `thread->wait_channel`, also without an object release.
Additional path verification:
- `object_init_impl()` establishes an initial owner reference (`refcount = 1`); `handle_alloc_impl()` adds a separate reference for each installed handle.
- The current production boot channel, `user_test_channel`, is static storage in `kernel/kernel.c`. Its initial owner reference is not released, and the boot path grants handles to the init process and a child. Thus the audit has **not** demonstrated a present-day use-after-free in the currently instantiated channel.
- Process teardown validates every non-NULL waiter link in `thread_terminate_process_preflight_locked()`; `thread_terminate_process()` removes each registered waiter before clearing `wait_channel` and marking the thread DEAD; `process_exit()` publishes ZOMBIE only after that succeeds; `process_wait()` reaps only after the thread lifecycle gates pass.
- `object_release_impl()` changes the object type to `PROS_OBJECT_NONE` at refcount zero. If a caller releases the channel's initial owner reference while a waiter is still linked, channel validation then fails; process termination preflight can no longer detach that waiter. There is no channel-specific final-release/destroy API that gates release on `waiter_count` and receive reservations.

Risk:
This is an API-level lifetime-contract gap, not a confirmed UAF in the current static boot-channel path. A future stack/dynamic channel owner can release or reuse backing storage while waiter links still exist; even before storage reuse, releasing the final owner can strand a process in a state that fails termination preflight. The waiter list authenticates thread identity/back-pointers, but does not itself pin channel lifetime.

Required contract:
Either each linked waiter owns a channel reference, released exactly once on every detach/cancel/wake-completion path, or channel final release/reinitialization must be rejected until all waiters and receive reservations are gone. Define who owns the initial reference and who performs final destruction. Prefer a single channel finalization API over unguarded `object_release()` for IPC objects.

Required regressions:
- Attempt to release the initial owner reference while one or more receivers are blocked; require safe rejection or retained lifetime.
- Cancel/terminate a waiter and verify reference count and waiter list return to baseline.
- Exercise wake -> retry -> detach, cancellation, failed receive, and process termination for exactly-once release.
- Verify a channel cannot be reinitialized/reused while a stale waiter or reservation exists.

### F2 — Driver and device registries retain caller-owned descriptor pointers (medium / API ownership contract)

Evidence:
- `kernel/driver.c: pros_driver_register()` stores `drivers[i].driver = driver`; it does not copy the descriptor, ID array, ops table, dependency strings, or their backing storage.
- `pros_device_register()` stores `devices[i].device = device`; the registered device also carries caller-provided `name`, `bus_data`, and driver-private pointers.
- `pros_driver_unregister()` checks whether a registered device is currently bound to that driver, but there is no visible reference count or active-callback pin.
- `pros_device_unregister()` rejects a currently bound device, but there is no visible active-operation counter or registry lock around callback execution and unregister.

Additional path verification:
- The inspected current call sites do not show a production driver-bundle registration path: `kernel/driver_bundle.c` and `kernel/pci.c` do not call `pros_driver_register()` / `pros_device_register()` in this baseline.
- The in-tree driver-manager self-test uses local driver/device descriptors and unregisters them before returning. This is bounded test usage, not evidence of a current production dangling pointer.

Risk:
The registry API relies on caller storage lifetime and serialized mutation without enforcing either. A future registered driver descriptor, ops table, ID array, dependency string, device descriptor, or context can become stale while the manager still holds its address. Concurrent unregister/bind/remove is not protected by an explicit ownership protocol. No current production UAF was established by the inspected registration call sites.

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

### F3 — Service callback/context lifetime is documented but not owned or releasable (medium / API ownership contract)

Evidence:
- `kernel/service_manager.c: service_register()` copies the definition structure by value, then copies only service/dependency names. The callback pointers and `context` remain caller-owned.
- `kernel/include/service_manager.h` explicitly requires callbacks/context to remain valid while registered.
- There is no `service_unregister()` API in the current service-manager interface. `service_manager_init()` clears registrations once no service is active, but a stopped service remains registered until that reset.
- The manager is explicitly single-owner and non-reentrant; concurrent operations and callback re-entry are unsupported.

Additional path verification:
- The inspected startup path does not register a non-test service. The service-manager self-test uses scoped callback contexts and resets the manager after the test registrations have been stopped.
- Therefore this is a future service-registration/unload contract gap; the inspected current boot path does not establish a live dangling callback/context.

Risk:
The API places indefinite lifetime responsibility on the caller, but offers no per-service unregister operation to release that ownership. Any future dynamically registered service must keep its callback code and context valid after stop because the stopped service remains registered and can be restarted. No current production callback UAF was established.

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

These are useful controls, but they do not close the independent ownership gaps above. In particular, the process/thread teardown path already removes waiter links before a thread is marked DEAD; F1 is about the channel owner's lifetime, not an unhandled thread-descriptor teardown path.

## Next implementation order

1. Define the common lifetime vocabulary: owner, borrower/reference, active operation, unregistering, final release.
2. Define and test F1 before introducing dynamically allocated IPC channels; current boot channel storage is static.
3. Define F2 before enabling non-test driver registration or unload; add descriptor ownership and in-flight callback pinning.
4. Define F3 before registering unloadable services; add service unregister and callback/context ownership, then bind driver-service shutdown ordering.
5. Keep F4 as an explicit SMP gate; do not claim SMP safety from local interrupt masking.
6. Add focused regressions for each contract before implementation is marked complete.

## Non-goals

- No filesystem or VFS implementation work.
- No duplicate filesystem implementation.
- No merge of #642, #666, or #671.
- No direct changes to `main`.
